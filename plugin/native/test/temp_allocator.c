/* The slab allocator: threads that free each other's blocks, reallocation, and a corrupted free block. */
#include "game.h"

#define HYBRID_VTABLE 0x142164378
#define HEAP_VTABLE 0x142164328
#define POOL_VTABLE 0x1421642d8
#define THREADS 8
#define EXCHANGE_SLOTS 4096

static int (*xp_alloc_install)(void *, void *, void *, void *, void *, void *);
static int (*xp_alloc_set_active)(int);
static int (*xp_alloc_uninstall)(void);
static void (*xp_alloc_get_stats)(AllocatorStats *);

static GameAllocator g_allocator;
static void *volatile g_exchange[EXCHANGE_SLOTS];
static volatile LONG g_stop;
static volatile LONG64 g_blocks;

/* Through the vtable, as the game calls it. */
static void *allocate(size_t size)
{
    return ((void *(*)(void *, size_t, size_t))g_allocator.vtable[2])(&g_allocator, size, 16);
}

static void *reallocate(void *block, size_t size)
{
    return ((void *(*)(void *, void *, size_t, size_t))g_allocator.vtable[3])(&g_allocator, block, size, 16);
}

static void release(void *block)
{
    ((void (*)(void *, void *))g_allocator.vtable[4])(&g_allocator, block);
}

/* A block's first 4 bytes hold its size, and all others that size's low byte. */
static void fill_block(uint8_t *block, uint32_t size)
{
    *(uint32_t *)block = size;
    memset(block + 4, (uint8_t)size, size - 4);
}

static void check_block(const uint8_t *block)
{
    uint32_t size = *(const uint32_t *)block;
    for (uint32_t i = 4; i < size; i += 97)
        check(block[i] == (uint8_t)size, "a block was overwritten");
}

static uint32_t random_size(void)
{
    return one_in(3) ? 1 + random_below(16000) : 48 * (1 + random_below(80));
}

static DWORD WINAPI exchange_blocks(void *seed)
{
    seed_random((uint32_t)(uintptr_t)seed);
    while (!g_stop) {
        uint32_t size = random_size();
        uint8_t *block = allocate(size);
        check(block && (uintptr_t)block % 16 == 0, "allocate");
        InterlockedIncrement64(&g_blocks);
        if (one_in(8)) {
            uint32_t old_size = size;
            memset(block, 0x5a, old_size);
            size = random_size();
            block = reallocate(block, size);
            check(block && block[min(old_size, size) - 1] == 0x5a, "reallocate lost data");
        }
        if (size < 16) { /* too small to carry its size */
            memset(block, 0, size);
            release(block);
            continue;
        }
        fill_block(block, size);
        block = InterlockedExchangePointer(&g_exchange[random_below(EXCHANGE_SLOTS)], block);
        if (block) {
            check_block(block);
            release(block);
        }
    }
    return 0;
}

static void install(void)
{
    g_allocator.vtable = GAME(HYBRID_VTABLE);
    g_allocator.heap_vtable = GAME(HEAP_VTABLE);
    g_allocator.pool_vtable = GAME(POOL_VTABLE);
    g_allocator.pool_backing = &g_allocator.heap_vtable;
    InitializeCriticalSection(&g_allocator.heap_lock);
    InitializeCriticalSection(&g_allocator.pool_lock);
    int result = xp_alloc_install(&g_allocator, GAME(HYBRID_VTABLE), GAME(HEAP_VTABLE), GAME(POOL_VTABLE),
                                  GAME(TEXT_START), GAME(TEXT_END));
    check(result == XP_OK, "install");
    check(xp_alloc_set_active(1) == XP_OK, "turn on");
}

static void test_threads(void)
{
    HANDLE threads[THREADS];
    for (int i = 0; i < THREADS; i++)
        threads[i] = CreateThread(NULL, 0, exchange_blocks, (void *)(uintptr_t)(i + 1), 0, NULL);
    Sleep(4000);
    g_stop = 1;
    WaitForMultipleObjects(THREADS, threads, TRUE, INFINITE);
    for (int i = 0; i < EXCHANGE_SLOTS; i++)
        if (g_exchange[i])
            release(g_exchange[i]);

    AllocatorStats stats;
    xp_alloc_get_stats(&stats);
    check(stats.live_blocks == 0 && stats.live_bytes == 0, "blocks left over");
    check(stats.corrupt == 0 && stats.fallback_allocs == 0, "corrupt links or fallbacks");
    printf("%lld blocks on %d threads, %.1f MiB of slabs\n", g_blocks, THREADS,
           (double)stats.committed_bytes / (1 << 20));
}

static void test_corrupt_link_is_dropped(void)
{
    uintptr_t *first = allocate(4096), *second = allocate(4096);
    release(second);
    release(first);
    uintptr_t slab = (uintptr_t)first & ~0xffffull;
    *first = slab + 0x8000000; /* in the arena, but not committed */

    check(allocate(4096) == first, "blocks are not reused last in, first out");
    void *next = allocate(4096);
    memset(next, 1, 4096);
    AllocatorStats stats;
    xp_alloc_get_stats(&stats);
    check(stats.corrupt == 1, "the corrupt link was not counted");
    puts("corrupt link dropped");

    check(xp_alloc_set_active(0) == XP_OK && xp_alloc_uninstall() == XP_OK, "uninstall");
    release(next); /* still works: the wrapper stays while slabs exist */
}

int main(int count, char **arguments)
{
    (void)count;
    set_up(arguments);
    LOAD(xp_alloc_install);
    LOAD(xp_alloc_set_active);
    LOAD(xp_alloc_uninstall);
    LOAD(xp_alloc_get_stats);
    install();
    test_threads();
    test_corrupt_link_is_dropped();
    ExitProcess(0);
}
