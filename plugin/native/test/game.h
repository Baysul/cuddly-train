/* Maps the real ffxiv_dx11.exe at its own address in this process, so that tests can call the game's functions.
 * All addresses are those of game 2026.11.25. */
#ifndef GAME_H
#define GAME_H

#include "../src/game_structs.h"

#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>

#define GAME(address) ((void *)(uintptr_t)(address))
#define IMAGE_START 0x140000000
#define IMAGE_END 0x143822000
#define TEXT_START 0x140001000
#define TEXT_END 0x142119d82

static void die(const char *message)
{
    fprintf(stderr, "FAILED: %s (last error %lu)\n", message, GetLastError());
    ExitProcess(98);
}

static void check(bool ok, const char *message)
{
    if (!ok)
        die(message);
}

/* ---- Random numbers and time ---- */

static __thread uint64_t t_random = 88172645463325252;

static uint32_t random_u32(void)
{
    t_random ^= t_random << 13;
    t_random ^= t_random >> 7;
    t_random ^= t_random << 17;
    return (uint32_t)(t_random >> 16);
}

static uint32_t random_below(uint32_t limit)
{
    return random_u32() % limit;
}

static bool one_in(uint32_t n)
{
    return random_below(n) == 0;
}

static void seed_random(uint32_t seed)
{
    t_random = 88172645463325252 + seed * 1000003ull;
    for (int i = 0; i < 9; i++)
        random_u32();
}

static double now_us(void)
{
    static LARGE_INTEGER frequency;
    if (!frequency.QuadPart)
        QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return (double)counter.QuadPart * 1e6 / (double)frequency.QuadPart;
}

/* ---- The game's image ---- */

static LONG CALLBACK report_fault(EXCEPTION_POINTERS *info)
{
    const EXCEPTION_RECORD *record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    fprintf(stderr, "FAULT at %p, accessing %p\n", record->ExceptionAddress, (void *)record->ExceptionInformation[1]);
    ExitProcess(97);
}

static void unresolved_import(void)
{
    die("the game called an import that is not resolved");
}

static uint8_t *read_file(const char *path)
{
    FILE *file = fopen(path, "rb");
    check(file, "open the game's exe");
    fseek(file, 0, SEEK_END);
    size_t size = (size_t)ftell(file);
    rewind(file);
    uint8_t *data = malloc(size);
    check(data && fread(data, 1, size, file) == size, "read the game's exe");
    fclose(file);
    return data;
}

/* Only kernel32 is resolved: the functions under test need nothing else. */
static void resolve_imports(uint8_t *image, const IMAGE_NT_HEADERS64 *headers)
{
    const IMAGE_IMPORT_DESCRIPTOR *import =
        (void *)(image + headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    for (; import->Name; import++) {
        bool is_kernel32 = _stricmp((char *)image + import->Name, "KERNEL32.dll") == 0;
        const uint64_t *name = (void *)(image + import->OriginalFirstThunk);
        void **target = (void **)(image + import->FirstThunk);
        for (; *name; name++, target++) {
            bool by_ordinal = *name >> 63;
            void *function = NULL;
            if (is_kernel32 && !by_ordinal)
                function = (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), (char *)image + *name + 2);
            *target = function ? function : (void *)unresolved_import;
        }
    }
}

static void map_game(const char *path)
{
    AddVectoredExceptionHandler(1, report_fault);
    uint8_t *file = read_file(path);
    const IMAGE_NT_HEADERS64 *headers = (void *)(file + ((IMAGE_DOS_HEADER *)file)->e_lfanew);
    uint8_t *image = VirtualAlloc(GAME(IMAGE_START), headers->OptionalHeader.SizeOfImage, MEM_RESERVE | MEM_COMMIT,
                                  PAGE_EXECUTE_READWRITE);
    check(image == GAME(IMAGE_START), "map the game at its image base");
    memcpy(image, file, headers->OptionalHeader.SizeOfHeaders);
    const IMAGE_SECTION_HEADER *section = IMAGE_FIRST_SECTION(headers);
    for (int i = 0; i < headers->FileHeader.NumberOfSections; i++, section++)
        memcpy(image + section->VirtualAddress, file + section->PointerToRawData,
               min(section->SizeOfRawData, section->Misc.VirtualSize));
    resolve_imports(image, headers);
    free(file);
}

/* ---- The DLL under test ---- */

static HMODULE g_dll;

static void *dll_function(const char *name)
{
    void *function = (void *)GetProcAddress(g_dll, name);
    if (!function)
        die(name);
    return function;
}

/* For a function pointer named like the export. */
#define LOAD(name) name = dll_function(#name)

/* Every test runs as: test.exe <game exe> <dll> [argument] */
static void set_up(char **arguments)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    map_game(arguments[1]);
    g_dll = LoadLibraryA(arguments[2]);
    check(g_dll, "load the DLL");
}

/* Flips one bit of the game's code while `install` runs, which must refuse it. */
#define CHECK_REFUSES_CHANGE(address, install)                                                                         \
    do {                                                                                                               \
        *(uint8_t *)GAME(address) ^= 1;                                                                                \
        check((install) == XP_ERR_BYTES, "changed code accepted: " #address);                                          \
        *(uint8_t *)GAME(address) ^= 1;                                                                                \
    } while (0)

#endif
