/* Recognising and patching the game's code. */
#ifndef PATCH_H
#define PATCH_H

#include "xivperf.h"

/* A game function: FNV-1a 64 of its bytes. The 4-byte displacements count as zero, because they change with every game
 * build. Their offsets are in ascending order, and a zero ends the list. */
typedef struct CodeCheck {
    uint64_t hash;
    uint16_t length;
    uint16_t displacements[20];
} CodeCheck;

bool code_matches(const uint8_t *code, const CodeCheck *expected);

/* The address that the 4-byte displacement at code + offset refers to. */
static inline uint8_t *target_of(uint8_t *code, uint32_t offset)
{
    int32_t displacement;
    memcpy(&displacement, code + offset, 4);
    return code + offset + 4 + displacement;
}

/* Replaces 8 aligned bytes atomically: game threads may be running or reading them. */
int swap_qword(uint8_t *at, uint64_t expected, uint64_t value);

/* Calls the original of a patched function: runs its first instructions, which the patch overwrote, then jumps to the
 * rest. */
void *make_trampoline(const uint8_t *instructions, size_t size, const uint8_t *rest);

/* One instruction of the game turned into a jump or call to a stub. The stub is never freed: a game thread may still
 * be in it after the detour is removed. */
typedef struct Detour {
    uint8_t *instruction;
    uint8_t *stub;
    uint64_t original, patched;
    bool installed;
} Detour;

enum { OPCODE_CALL = 0xe8, OPCODE_JUMP = 0xe9 };

/* Records the original bytes. Call it before checking the code: detour_install then fails if they changed since. */
int detour_begin(Detour *detour, uint8_t *instruction);

/* The stub runs `undo`, which reverses what the function did before `instruction`, then jumps to `replacement`. */
int detour_install(Detour *detour, uint8_t opcode, const uint8_t *undo, size_t undo_size, const void *replacement);
int detour_remove(Detour *detour);

#endif
