#include "patch.h"

#define PAGE_BYTES 4096
#define JUMP_REACH 0x7ff00000u

bool code_matches(const uint8_t *code, const CodeCheck *expected)
{
    const uint16_t *displacement = expected->displacements;
    uint64_t hash = 0xcbf29ce484222325;
    for (uint32_t i = 0; i < expected->length; i++) {
        if (*displacement && i == *displacement + 4u)
            displacement++;
        bool skipped = *displacement && i >= *displacement;
        hash = (hash ^ (skipped ? 0 : code[i])) * 0x100000001b3;
    }
    return hash == expected->hash;
}

int swap_qword(uint8_t *at, uint64_t expected, uint64_t value)
{
    DWORD protection;
    if (!VirtualProtect(at, 8, PAGE_EXECUTE_READWRITE, &protection))
        return XP_ERR_PROTECT;
    LONG64 found = InterlockedCompareExchange64((volatile LONG64 *)at, (LONG64)value, (LONG64)expected);
    VirtualProtect(at, 8, protection, &protection);
    FlushInstructionCache(GetCurrentProcess(), at, 8);
    return (uint64_t)found == expected ? XP_OK : XP_ERR_RACE;
}

static void *allocate_page_between(uintptr_t low, uintptr_t high)
{
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    uintptr_t alignment = system.dwAllocationGranularity;
    MEMORY_BASIC_INFORMATION region;
    for (uintptr_t at = low; at < high && VirtualQuery((void *)at, &region, sizeof(region));) {
        uintptr_t start = (at + alignment - 1) & ~(alignment - 1);
        at = (uintptr_t)region.BaseAddress + region.RegionSize;
        if (region.State != MEM_FREE || start + PAGE_BYTES > min(at, high))
            continue;
        void *page = VirtualAlloc((void *)start, PAGE_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (page)
            return page;
    }
    return NULL;
}

static void *allocate_page_near(const uint8_t *code)
{
    uintptr_t at = (uintptr_t)code;
    void *page = allocate_page_between(at, at + JUMP_REACH);
    return page ? page : allocate_page_between(at > JUMP_REACH ? at - JUMP_REACH : PAGE_BYTES, at);
}

static void write_jump(uint8_t *at, const void *target)
{
    static const uint8_t jump_to_next_qword[] = {0xff, 0x25, 0, 0, 0, 0};
    memcpy(at, jump_to_next_qword, 6);
    memcpy(at + 6, &target, 8);
}

static void finish_code(uint8_t *page)
{
    DWORD protection;
    VirtualProtect(page, PAGE_BYTES, PAGE_EXECUTE_READ, &protection);
    FlushInstructionCache(GetCurrentProcess(), page, PAGE_BYTES);
}

void *make_trampoline(const uint8_t *instructions, size_t size, const uint8_t *rest)
{
    uint8_t *page = VirtualAlloc(NULL, PAGE_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!page)
        return NULL;
    memcpy(page, instructions, size);
    write_jump(page + size, rest);
    finish_code(page);
    return page;
}

static uint8_t *aligned_word(uint8_t *at)
{
    return (uint8_t *)((uintptr_t)at & ~(uintptr_t)7);
}

int detour_begin(Detour *detour, uint8_t *instruction)
{
    if (detour->installed || (detour->stub && detour->instruction != instruction))
        return XP_ERR_STATE;
    if (aligned_word(instruction) != aligned_word(instruction + 4))
        return XP_ERR_ARGS;
    detour->instruction = instruction;
    memcpy(&detour->original, aligned_word(instruction), 8);
    return XP_OK;
}

int detour_install(Detour *detour, uint8_t opcode, const uint8_t *undo, size_t undo_size, const void *replacement)
{
    if (!detour->stub) {
        uint8_t *stub = allocate_page_near(detour->instruction);
        if (!stub)
            return XP_ERR_NEAR;
        memcpy(stub, undo, undo_size);
        write_jump(stub + undo_size, replacement);
        finish_code(stub);
        detour->stub = stub;
    }
    uint8_t *word = aligned_word(detour->instruction);
    int32_t distance = (int32_t)(detour->stub - (detour->instruction + 5));
    uint8_t bytes[8];
    memcpy(bytes, &detour->original, 8);
    bytes[detour->instruction - word] = opcode;
    memcpy(bytes + (detour->instruction - word) + 1, &distance, 4);
    memcpy(&detour->patched, bytes, 8);

    int result = swap_qword(word, detour->original, detour->patched);
    detour->installed = result == XP_OK;
    return result;
}

int detour_remove(Detour *detour)
{
    if (!detour->installed)
        return XP_ERR_STATE;
    int result = swap_qword(aligned_word(detour->instruction), detour->patched, detour->original);
    detour->installed = result != XP_OK;
    return result;
}
