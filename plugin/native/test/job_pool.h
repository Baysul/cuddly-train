/* Runs the game's own job pool in the test process: its workers, queue and scheduler. */
#ifndef JOB_POOL_H
#define JOB_POOL_H

#include "game.h"

#define EXECUTE_JOB_LIST 0x140061110
#define QUEUE 0x142907f38
#define INIT_QUEUE 0x14004b4e0
#define WORKER_RUN 0x14005fc60
#define SCHEDULE_LIST 0x140061310
#define JOB_LIST_CONSTRUCTOR 0x1400620d0
#define JOB_SYSTEM_INVOKE 0x1402f6f00
#define JOB_SYSTEM_THUNK 0x1402fcfd0

/* Of the worker's start: assigns a graphics context, names the thread, tears it down; then atexit. */
static const uint64_t k_functions_to_skip[] = {0x14020c630, 0x141da20d4};
static const uint64_t k_calls_to_skip[] = {0x14005fc70, 0x14005fca7};

#define ITEMS_PER_BLOCK 16
#define BLOCKS_PER_CHUNK 32
#define CHUNKS 16

typedef struct ItemBlock {
    uint32_t item_count;
    uint8_t items[0x10c];
} ItemBlock;

/* Client::Graphics::JobSystem */
typedef struct JobSystem {
    void *vtable;
    void *writers;
    uint32_t writer_count, next_writer;
    uint8_t *list;
    void *callback_object;
    void (*callback)(void *object, void *item);
    ItemBlock *chunks[CHUNKS];
    volatile uint32_t block_count, next_block, next_item;
} JobSystem;
_Static_assert(offsetof(JobSystem, block_count) == 0xb0, "");

static TaskManager g_manager;
static float g_delta_time = 0.01f;

static void return_zero(uint64_t function)
{
    static const uint8_t code[] = {0x31, 0xc0, 0xc3}; /* xor eax,eax; ret */
    memcpy(GAME(function), code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), GAME(function), sizeof(code));
}

static uint64_t call_target(uint64_t call)
{
    int32_t distance;
    memcpy(&distance, GAME(call + 1), sizeof(distance));
    return call + 5 + (uint64_t)(int64_t)distance;
}

static DWORD WINAPI run_worker(void *worker)
{
    ((void (*)(void *))WORKER_RUN)(worker);
    return 0;
}

static bool any_worker_pending(void)
{
    for (uint32_t i = 0; i < g_manager.pool.worker_count; i++)
        if (g_manager.pool.workers[i]->pending)
            return true;
    return false;
}

static void start_pool(uint32_t worker_count)
{
    for (size_t i = 0; i < ARRAYSIZE(k_calls_to_skip); i++)
        return_zero(call_target(k_calls_to_skip[i]));
    for (size_t i = 0; i < ARRAYSIZE(k_functions_to_skip); i++)
        return_zero(k_functions_to_skip[i]);
    ((void (*)(void))INIT_QUEUE)();

    Pool *pool = &g_manager.pool;
    g_manager.default_delta_time = &g_delta_time;
    pool->worker_count = worker_count;
    pool->workers = calloc(worker_count, sizeof(Worker *));
    pool->idle = CreateEventA(NULL, TRUE, TRUE, NULL);
    for (uint32_t i = 0; i < worker_count; i++) {
        Worker *worker = calloc(1, sizeof(Worker));
        worker->pool = pool;
        worker->index = (int32_t)i;
        worker->wake = CreateEventA(NULL, FALSE, FALSE, NULL);
        pool->workers[i] = worker;
    }
    for (uint32_t i = 0; i < worker_count; i++)
        CreateThread(NULL, 0, run_worker, pool->workers[i], 0, NULL);
    while (any_worker_pending())
        Sleep(1);
    Sleep(20);
}

static JobSystem *create_job_system(int worker_count, void (*callback)(void *, void *))
{
    JobSystem *system = calloc(1, 0x100);
    system->writer_count = (uint32_t)worker_count + 1;
    system->callback_object = system;
    system->callback = callback;
    for (int i = 0; i < CHUNKS; i++)
        system->chunks[i] = calloc(BLOCKS_PER_CHUNK, sizeof(ItemBlock));
    const void *invocation[] = {GAME(JOB_SYSTEM_INVOKE), system, GAME(JOB_SYSTEM_THUNK), NULL};
    system->list = calloc(1, 0xa8);
    ((void (*)(void *, const void *, void *, int))JOB_LIST_CONSTRUCTOR)(system->list, invocation, NULL, worker_count);
    return system;
}

/* Queues `item_count` items for the workers, without waiting. */
static void schedule_items(JobSystem *system, uint32_t item_count)
{
    uint32_t blocks = (item_count + ITEMS_PER_BLOCK - 1) / ITEMS_PER_BLOCK;
    for (uint32_t i = 0; i < blocks; i++) {
        ItemBlock *block = &system->chunks[i / BLOCKS_PER_CHUNK][i % BLOCKS_PER_CHUNK];
        block->item_count = min(item_count - i * ITEMS_PER_BLOCK, ITEMS_PER_BLOCK);
    }
    system->block_count = blocks;
    system->next_block = system->next_item = 0;
    ((void (*)(void *, void *))SCHEDULE_LIST)(&g_manager, system->list);
}

static void wait_for_items(JobSystem *system)
{
    void (*const *vtable)(void *) = *(void *const *)system->list;
    vtable[3](system->list);
}

#endif
