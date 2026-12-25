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

/* ---- Models ---- */

typedef struct PartialSkeleton {
    uint8_t unknown_000[0x148];
    HavokPose *pose;
    uint8_t unknown_150[0xe0];
} PartialSkeleton;

typedef struct Skeleton {
    uint8_t unknown_00[0x20];
    Transform transform;
    uint16_t partial_count;
    uint8_t unknown_52[0x16];
    const PartialSkeleton *partials;
} Skeleton;

/* Kernel::ShaderResourceBuffer */
typedef struct Buffer {
    uint8_t unknown_00[0x38];
    uint32_t size, flags;
    void *d3d_buffers[3]; /* indexed by *g_d3d_index */
    uint8_t unknown_58[0x30];
    float *staging;
    float *mapped;
} Buffer;
#define BUFFER_IS_DYNAMIC 0x11 /* written through `mapped`, others through `staging` */

typedef struct ModelPart {
    uint8_t unknown_00[0x50];
    Transform transform;
    const PartialSkeleton *partials;
    uint32_t partial_count;
    Buffer *buffers[2]; /* one per frame parity */
    uint8_t unknown_a0[0x10];
    uint16_t view, view_slot;
    const float *inverse_binds; /* 3x4 per bone */
    const uint16_t *bones;      /* partial skeleton << 12 | bone in it */
    uint32_t bone_count;
    uint8_t changed, previously_changed;
    const Skeleton *skeleton;
} ModelPart;

/* Render::Manager holds an array of these. */
typedef struct View {
    uint8_t unknown_00[0x28];
    struct {
        const uint8_t *camera; /* its matrix is at +0x10 */
        uint8_t unknown_08[0x10];
    } slots[15];
} View;
#define MANAGER_FRAME_PARITY 0x38384 /* byte offset; selects the ModelPart buffer */

_Static_assert(sizeof(PartialSkeleton) == 0x230 && sizeof(View) == 0x190, "");
_Static_assert(offsetof(Skeleton, partial_count) == 0x50 && offsetof(Skeleton, partials) == 0x68, "");
_Static_assert(offsetof(Buffer, staging) == 0x88 && offsetof(Buffer, mapped) == 0x90, "");
_Static_assert(offsetof(ModelPart, buffers) == 0x90 && offsetof(ModelPart, inverse_binds) == 0xb8, "");
_Static_assert(offsetof(ModelPart, changed) == 0xcc && offsetof(ModelPart, skeleton) == 0xd0, "");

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

/* ---- Job pool ---- */

typedef struct Task {
    void (*const *vtable)(struct Task *); /* [1] Execute */
} Task;

typedef struct Worker {
    uint8_t unknown_00[0x28];
    struct Pool *pool;
    int32_t index;
    uint8_t quit, skip;
    volatile LONG pending; /* not 0: awake, or about to look at the queue */
    HANDLE wake;
} Worker;

typedef struct Pool {
    void *vtable;
    Worker **workers;
    uint32_t worker_count;
    uint8_t unknown_14[0x2c];
    HANDLE idle;
} Pool;

typedef struct TaskManager {
    void *vtable;
    Pool pool;
    uint8_t unknown_50[0x18];
    const float *default_delta_time;
} TaskManager;

typedef struct QueueEntry {
    uint8_t unknown_00[0x38];
    /* Called under the queue lock when a worker takes the entry. Leaves the entry queued unless *left becomes 0. */
    Task *(*claim)(void *object, const uint64_t *function, void **argument, int *left);
    void *object;
    uint64_t function[2];
    uint8_t direct[0x20];
    float delta_time;
    void *context, *event;
    uint8_t use_context;
} QueueEntry;

#define QUEUE_ENTRIES 128
typedef struct Queue {
    volatile uint32_t write, read;
    CRITICAL_SECTION lock;
    QueueEntry entries[QUEUE_ENTRIES];
} Queue;

_Static_assert(offsetof(Worker, pending) == 0x38 && offsetof(Worker, wake) == 0x40, "");
_Static_assert(offsetof(Pool, worker_count) == 0x10 && offsetof(Pool, idle) == 0x40, "");
_Static_assert(offsetof(TaskManager, default_delta_time) == 0x68, "");
_Static_assert(offsetof(QueueEntry, direct) == 0x58 && offsetof(QueueEntry, delta_time) == 0x78, "");
_Static_assert(offsetof(QueueEntry, use_context) == 0x90 && sizeof(QueueEntry) == 0x98, "");
_Static_assert(offsetof(Queue, entries) == 0x30, "");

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
