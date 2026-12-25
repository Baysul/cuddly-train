/* The game's data structures, as far as the patches use them. Most come from FFXIVClientStructs. */
#ifndef GAME_STRUCTS_H
#define GAME_STRUCTS_H

#include "xivperf.h"

/* ---- Havok animation: hkQsTransformf, hkaSkeleton, hkaPose ---- */

typedef struct Transform {
    float position[4], rotation[4], scale[4];
} Transform;

typedef struct HavokSkeleton {
    uint8_t unknown_00[0x18];
    const int16_t *parents; /* one per bone; -1 for a root */
    int32_t parent_count;
    uint8_t unknown_24[0x0c];
    int32_t bone_count;
} HavokSkeleton;

enum { LOCAL_DIRTY = 1, MODEL_DIRTY = 2 };

typedef struct HavokPose {
    const HavokSkeleton *skeleton;
    Transform *local; /* one per bone, as are `model` and `flags` */
    int32_t local_count, unknown_14;
    Transform *model;
    int32_t model_count, unknown_24;
    uint32_t *flags; /* LOCAL_DIRTY, MODEL_DIRTY */
    int32_t flag_count, unknown_34;
    uint8_t model_in_sync, local_in_sync;
} HavokPose;

_Static_assert(offsetof(HavokSkeleton, parents) == 0x18 && offsetof(HavokSkeleton, bone_count) == 0x30, "");
_Static_assert(offsetof(HavokPose, model) == 0x18 && offsetof(HavokPose, flags) == 0x28, "");
_Static_assert(offsetof(HavokPose, local_in_sync) == 0x39 && sizeof(Transform) == 0x30, "");

/* hkaPose::calculateBoneModelSpace: brings a dirty bone's model transform up to date and returns it. */
typedef Transform *(*calculate_fn)(HavokPose *pose, int bone);

/* ---- Graphics resources ---- */

/* Kernel::Notifier, the base of every graphics resource. */
typedef struct Node {
    void **vtable;     /* [1] BeginFrame, [2] EndFrame */
    struct Node *next; /* newer; NULL at the head */
    struct Node *previous;
} Node;

/* ---- Render commands ---- */

#define BLOCK_COMMANDS 1024u

typedef struct Command {
    uint32_t key, unknown_04;
    uint64_t unknown_08;
} Command;

typedef union CommandBlock {
    Command commands[BLOCK_COMMANDS];
    struct {
        uint8_t unknown_0000[0x3ff0];
        const union CommandBlock *next;
    };
} CommandBlock;

typedef struct CommandList {
    const CommandBlock *first;
    uint8_t unknown_08[8];
    uint32_t unused_commands; /* at the end of the last block */
    uint32_t block_count;
} CommandList;

typedef struct Context {
    uint8_t unknown_00[0x18];
    CommandList lists[];
} Context;

_Static_assert(sizeof(CommandBlock) == 0x4000 && offsetof(CommandBlock, next) == 0x3ff0, "");
_Static_assert(offsetof(CommandList, block_count) == 0x14 && sizeof(CommandList) == 0x18, "");

/* ---- Client.Graphics.Temp.Allocator ---- */

/* AllocatorHybrid, which holds an AllocatorHeap and an AllocatorPool. */
typedef struct GameAllocator {
    void **vtable;
    void **heap_vtable;
    uint8_t unknown_10[0x58];
    CRITICAL_SECTION heap_lock;
    void **pool_vtable;
    uint8_t unknown_98[0x100];
    void *pool_backing;
    uint8_t unknown_1a0[0x48];
    CRITICAL_SECTION pool_lock;
    uint8_t unknown_210[8];
} GameAllocator;
_Static_assert(offsetof(GameAllocator, heap_lock) == 0x68 && offsetof(GameAllocator, pool_vtable) == 0x90, "");
_Static_assert(offsetof(GameAllocator, pool_backing) == 0x198 && offsetof(GameAllocator, pool_lock) == 0x1e8, "");
_Static_assert(sizeof(GameAllocator) == 0x218, "");

#endif
