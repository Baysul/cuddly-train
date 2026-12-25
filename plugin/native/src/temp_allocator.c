/* Client.Graphics.Temp.Allocator serves every thread under two global locks. This serves blocks of up to 16 KiB from
 * per-thread caches instead. docs/research/engine-patches.md, "TempAllocator fast slab cache". */
#include "game_structs.h"
#include "patch.h"

#include <intrin.h>

#define SLAB_SHIFT 16
#define SLAB_BYTES (1u << SLAB_SHIFT)
#define MAX_SLABS 4096u
#define ARENA_BYTES ((size_t)MAX_SLABS << SLAB_SHIFT)
#define MAX_BLOCK_BYTES 16384u
#define SPIN_COUNT 4000u

/* Multiples of 16, for alignment. A batch is what a thread takes from the shared store at once. */
static const struct {
    uint16_t bytes, batch;
} k_classes[] = {
    {16, 32},   {32, 32},   {48, 32},  {64, 32},   {80, 32},   {96, 32},   {112, 32},  {128, 32},
    {144, 32},  {192, 32},  {240, 32}, {288, 32},  {336, 32},  {384, 32},  {480, 32},  {576, 16},
    {672, 16},  {768, 16},  {896, 16}, {1024, 16}, {1200, 16}, {1344, 16}, {1536, 16}, {1728, 16},
    {1920, 16}, {2048, 16}, {2304, 8}, {2560, 8},  {2816, 8},  {3072, 8},  {3328, 8},  {3584, 8},
    {4096, 8},  {5120, 4},  {6144, 4}, {8192, 4},  {10240, 4}, {12288, 4}, {16384, 4},
};
#define CLASSES ((int)ARRAYSIZE(k_classes))

typedef struct Block {
    struct Block *next;
    struct Block *next_batch; /* in the first block of a batch in the shared store */
} Block;

typedef struct SharedClass {
    SRWLOCK lock;
    Block *batches;
    Block *loose; /* fewer than a batch, from threads that ended */
    uint32_t loose_count;
} SharedClass;

typedef struct Counters {
    int64_t allocs, frees, central_hits, central_misses, live_bytes;
} Counters;

typedef struct ThreadCache {
    Block *loaded[ARRAYSIZE(k_classes)];
    uint16_t loaded_count[ARRAYSIZE(k_classes)];
    Block *spare[ARRAYSIZE(k_classes)]; /* a full batch, or NULL */
    Counters counters;
    struct ThreadCache *previous, *next;
} ThreadCache;

#define THREAD_ENDED ((ThreadCache *)1)

enum {
    DESTRUCTOR,
    CLEANUP,
    ALLOCATE,
    REALLOCATE,
    FREE,
    GET_RESERVED,
    GET_USED,
    GET_PEAK,
    GET_ALLOC_COUNT,
    GET_SIZE,
    GET_POOL_RESERVED,
    GET_POOL_USED,
    VTABLE_SLOTS
};

/* Our vtable. The layout is fixed: a reloaded build recognises the vtable of the build before it. */
#define WRAPPER_MAGIC 0x5850414C4C4F4331 /* "XPALLOC1" */
#define MAX_CHAIN_DEPTH 8
typedef struct WrapperVtable {
    uint64_t magic;
    void **game_vtable;
    uint32_t depth;
    uint32_t reserved;
    void *slots[VTABLE_SLOTS];
} WrapperVtable;

static SRWLOCK g_api_lock = SRWLOCK_INIT;
static GameAllocator *g_allocator;
static void **g_previous_vtable; /* the game's, or that of an earlier build of this DLL */
static bool g_installed, g_destroyed;
static volatile LONG g_active;
static int g_last_error, g_chain_depth;
static DWORD g_heap_spin, g_pool_spin;

/* g_arena_lock may be taken inside g_api_lock. The SharedClass locks and g_threads_lock are only taken alone. */
static SRWLOCK g_arena_lock = SRWLOCK_INIT;
static uintptr_t g_arena;
static uint32_t g_slab_count;
static uint8_t g_slab_class[MAX_SLABS];
static uint8_t g_class_of_size[MAX_BLOCK_BYTES / 16 + 1]; /* by size in 16-byte units, rounded up */
static SharedClass g_shared[ARRAYSIZE(k_classes)];

static SRWLOCK g_threads_lock = SRWLOCK_INIT;
static ThreadCache *g_threads;
static int g_active_threads, g_ended_threads;
static Counters g_ended_counters; /* of threads that ended */
static DWORD g_tls = TLS_OUT_OF_INDEXES;
static DWORD g_fls = FLS_OUT_OF_INDEXES; /* only for its callback when a thread ends */

static BOOLEAN(WINAPI *g_process_is_exiting)(void); /* ntdll's RtlDllShutdownInProgress */

static uint64_t g_fallback_allocs, g_fallback_frees, g_arena_full, g_corrupt;

static bool is_active(void)
{
    return __atomic_load_n(&g_active, __ATOMIC_ACQUIRE);
}

static size_t committed_bytes(void)
{
    return (size_t)__atomic_load_n(&g_slab_count, __ATOMIC_ACQUIRE) << SLAB_SHIFT;
}

static bool is_ours(const void *pointer)
{
    return g_arena && (uintptr_t)pointer - g_arena < ARENA_BYTES;
}

static int class_of_block(const void *block)
{
    return g_slab_class[((uintptr_t)block - g_arena) >> SLAB_SHIFT];
}

/* A link read from a free block. Something else may have written to the block since: follow only a plausible one. */
static Block *checked_link(Block *link)
{
    if (!link || ((uintptr_t)link % 16 == 0 && (uintptr_t)link - g_arena < committed_bytes()))
        return link;
    count_atomic(&g_corrupt, 1);
    return NULL;
}

static void store_batch(int class, Block *batch)
{
    SharedClass *shared = &g_shared[class];
    AcquireSRWLockExclusive(&shared->lock);
    batch->next_batch = shared->batches;
    shared->batches = batch;
    ReleaseSRWLockExclusive(&shared->lock);
}

static void store_loose(int class, Block *block)
{
    SharedClass *shared = &g_shared[class];
    AcquireSRWLockExclusive(&shared->lock);
    while (block) {
        Block *next = checked_link(block->next);
        block->next = shared->loose;
        shared->loose = block;
        if (++shared->loose_count == k_classes[class].batch) {
            block->next_batch = shared->batches;
            shared->batches = block;
            shared->loose = NULL;
            shared->loose_count = 0;
        }
        block = next;
    }
    ReleaseSRWLockExclusive(&shared->lock);
}

static Block *take_batch(int class, uint16_t *count)
{
    SharedClass *shared = &g_shared[class];
    AcquireSRWLockExclusive(&shared->lock);
    Block *blocks = shared->batches;
    if (blocks) {
        *count = k_classes[class].batch;
        shared->batches = checked_link(blocks->next_batch);
    } else {
        blocks = shared->loose;
        *count = (uint16_t)shared->loose_count;
        shared->loose = NULL;
        shared->loose_count = 0;
    }
    ReleaseSRWLockExclusive(&shared->lock);
    return blocks;
}

static uint8_t *commit_slab(int class)
{
    DWORD last_error = GetLastError();
    uint8_t *slab = NULL;
    AcquireSRWLockExclusive(&g_arena_lock);
    if (is_active()) {
        if (g_slab_count < MAX_SLABS)
            slab = VirtualAlloc((void *)(g_arena + committed_bytes()), SLAB_BYTES, MEM_COMMIT, PAGE_READWRITE);
        if (slab) {
            g_slab_class[g_slab_count] = (uint8_t)class;
            __atomic_store_n(&g_slab_count, g_slab_count + 1, __ATOMIC_RELEASE);
        } else {
            count_atomic(&g_arena_full, 1);
        }
    }
    ReleaseSRWLockExclusive(&g_arena_lock);
    SetLastError(last_error);
    return slab;
}

static Block *chain_blocks(uint8_t *memory, uint32_t bytes, uint32_t count)
{
    Block *chain = NULL;
    for (uint32_t i = 0; i < count; i++) {
        Block *block = (Block *)(memory + (size_t)i * bytes);
        block->next = chain;
        chain = block;
    }
    return chain;
}

/* Divides a new slab into batches. The caller gets the first, which may be smaller; the rest go to the shared store. */
static Block *carve_slab(int class, uint16_t *count)
{
    uint8_t *slab = commit_slab(class);
    if (!slab)
        return NULL;
    uint32_t bytes = k_classes[class].bytes, batch = k_classes[class].batch;
    uint32_t total = SLAB_BYTES / bytes;
    uint32_t first = total % batch ? total % batch : batch;
    for (uint32_t i = first; i < total; i += batch)
        store_batch(class, chain_blocks(slab + (size_t)i * bytes, bytes, batch));
    *count = (uint16_t)first;
    return chain_blocks(slab, bytes, first);
}

/* Only the owning thread writes its counters; others read them. */
static inline void add(int64_t *counter, int64_t amount)
{
    __atomic_store_n(counter, *counter + amount, __ATOMIC_RELAXED);
}

static void add_counters(Counters *total, const Counters *counters)
{
    total->allocs += __atomic_load_n(&counters->allocs, __ATOMIC_RELAXED);
    total->frees += __atomic_load_n(&counters->frees, __ATOMIC_RELAXED);
    total->central_hits += __atomic_load_n(&counters->central_hits, __ATOMIC_RELAXED);
    total->central_misses += __atomic_load_n(&counters->central_misses, __ATOMIC_RELAXED);
    total->live_bytes += __atomic_load_n(&counters->live_bytes, __ATOMIC_RELAXED);
}

static Counters total_counters(void)
{
    AcquireSRWLockShared(&g_threads_lock);
    Counters total = g_ended_counters;
    for (ThreadCache *cache = g_threads; cache; cache = cache->next)
        add_counters(&total, &cache->counters);
    ReleaseSRWLockShared(&g_threads_lock);
    return total;
}

static void WINAPI on_thread_end(void *data)
{
    ThreadCache *cache = data;
    /* At process exit, threads may have been killed while holding one of our locks. */
    if (!cache || (g_process_is_exiting && g_process_is_exiting()))
        return;
    TlsSetValue(g_tls, THREAD_ENDED); /* later frees on this thread go to the shared store */
    for (int class = 0; class < CLASSES; class++) {
        if (cache->spare[class])
            store_batch(class, cache->spare[class]);
        if (cache->loaded_count[class] == k_classes[class].batch)
            store_batch(class, cache->loaded[class]);
        else
            store_loose(class, cache->loaded[class]);
    }
    AcquireSRWLockExclusive(&g_threads_lock);
    add_counters(&g_ended_counters, &cache->counters);
    if (cache->previous)
        cache->previous->next = cache->next;
    else
        g_threads = cache->next;
    if (cache->next)
        cache->next->previous = cache->previous;
    g_active_threads--;
    g_ended_threads++;
    ReleaseSRWLockExclusive(&g_threads_lock);
    HeapFree(GetProcessHeap(), 0, cache);
}

static ThreadCache *create_thread_cache(void)
{
    DWORD last_error = GetLastError();
    ThreadCache *cache = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(ThreadCache));
    if (cache && (!TlsSetValue(g_tls, cache) || !FlsSetValue(g_fls, cache))) {
        TlsSetValue(g_tls, NULL);
        HeapFree(GetProcessHeap(), 0, cache);
        cache = NULL;
    }
    if (cache) {
        AcquireSRWLockExclusive(&g_threads_lock);
        cache->next = g_threads;
        if (g_threads)
            g_threads->previous = cache;
        g_threads = cache;
        g_active_threads++;
        ReleaseSRWLockExclusive(&g_threads_lock);
    }
    SetLastError(last_error);
    return cache;
}

/* TlsGetValue without its call and its reset of LastError: reads the slot from the thread's TEB. */
static inline void *read_tls(DWORD index)
{
    if (index < 64)
        return (void *)__readgsqword(0x1480 + index * 8);
    void **expansion_slots = (void **)__readgsqword(0x1780);
    return expansion_slots ? expansion_slots[index - 64] : NULL;
}

/* NULL if the thread is ending or out of memory. */
static inline ThreadCache *thread_cache(void)
{
    ThreadCache *cache = read_tls(g_tls);
    if (!cache)
        return create_thread_cache();
    return cache == THREAD_ENDED ? NULL : cache;
}

/* Gives the thread blocks of a class it has none loaded of. */
static __attribute__((noinline)) bool load_blocks(ThreadCache *cache, int class)
{
    if (cache->spare[class]) {
        cache->loaded[class] = cache->spare[class];
        cache->loaded_count[class] = k_classes[class].batch;
        cache->spare[class] = NULL;
        return true;
    }
    uint16_t count = 0;
    Block *blocks = take_batch(class, &count);
    int64_t *counter = &cache->counters.central_hits;
    if (!blocks) {
        blocks = carve_slab(class, &count);
        counter = &cache->counters.central_misses;
    }
    if (!blocks)
        return false;
    add(counter, 1);
    cache->loaded[class] = blocks;
    cache->loaded_count[class] = count;
    return true;
}

static void *allocate_in_game(void *self, size_t size, size_t alignment)
{
    count_atomic(&g_fallback_allocs, 1);
    return ((void *(*)(void *, size_t, size_t))g_previous_vtable[ALLOCATE])(self, size, alignment);
}

static bool alignment_served(size_t alignment)
{
    return alignment <= 16 && (alignment & (alignment - 1)) == 0;
}

EXPORT void *xp_temp_alloc(void *self, size_t size, size_t alignment)
{
    if (!is_active() || !alignment_served(alignment) || size > MAX_BLOCK_BYTES)
        return allocate_in_game(self, size, alignment);
    int class = g_class_of_size[(max(size, 1) + 15) / 16];
    ThreadCache *cache = thread_cache();
    if (!cache || (!cache->loaded[class] && !load_blocks(cache, class)))
        return allocate_in_game(self, size, alignment);

    Block *block = cache->loaded[class];
    Block *next = checked_link(block->next);
    cache->loaded[class] = next;
    cache->loaded_count[class] = next ? cache->loaded_count[class] - 1 : 0;
    add(&cache->counters.allocs, 1);
    add(&cache->counters.live_bytes, k_classes[class].bytes);
    return block;
}

static void free_on_ending_thread(Block *block, int class)
{
    block->next = NULL;
    store_loose(class, block);
    AcquireSRWLockExclusive(&g_threads_lock);
    g_ended_counters.frees++;
    g_ended_counters.live_bytes -= k_classes[class].bytes;
    ReleaseSRWLockExclusive(&g_threads_lock);
}

EXPORT void xp_temp_free(void *self, void *pointer)
{
    if (!pointer)
        return;
    if (!is_ours(pointer)) {
        count_atomic(&g_fallback_frees, 1);
        ((void (*)(void *, void *))g_previous_vtable[FREE])(self, pointer);
        return;
    }
    Block *block = pointer;
    int class = class_of_block(block);
    ThreadCache *cache = thread_cache();
    if (!cache) {
        free_on_ending_thread(block, class);
        return;
    }
    if (cache->loaded_count[class] == k_classes[class].batch) {
        if (cache->spare[class])
            store_batch(class, cache->spare[class]);
        cache->spare[class] = cache->loaded[class];
        cache->loaded[class] = NULL;
        cache->loaded_count[class] = 0;
    }
    block->next = cache->loaded[class];
    cache->loaded[class] = block;
    cache->loaded_count[class]++;
    add(&cache->counters.frees, 1);
    add(&cache->counters.live_bytes, -(int64_t)k_classes[class].bytes);
}

EXPORT void *xp_temp_realloc(void *self, void *pointer, size_t size, size_t alignment)
{
    if (size == 0) {
        xp_temp_free(self, pointer);
        return NULL;
    }
    if (!pointer)
        return xp_temp_alloc(self, size, alignment);
    if (!is_ours(pointer))
        return ((void *(*)(void *, void *, size_t, size_t))g_previous_vtable[REALLOCATE])(self, pointer, size,
                                                                                          alignment);

    int class = class_of_block(pointer);
    size_t old_size = k_classes[class].bytes, needed = max(size, alignment);
    bool worth_keeping = class == 0 || needed > old_size / 2;
    if (is_active() && alignment_served(alignment) && needed <= old_size && worth_keeping)
        return pointer;
    void *moved = xp_temp_alloc(self, size, alignment);
    if (moved) {
        memcpy(moved, pointer, min(size, old_size));
        xp_temp_free(self, pointer);
    }
    return moved;
}

EXPORT uint64_t xp_temp_get_size(void *self, void *pointer)
{
    if (is_ours(pointer))
        return k_classes[class_of_block(pointer)].bytes;
    return ((uint64_t (*)(void *, void *))g_previous_vtable[GET_SIZE])(self, pointer);
}

static uint64_t previous_total(void *self, int slot)
{
    return ((uint64_t (*)(void *))g_previous_vtable[slot])(self);
}

static uint64_t get_reserved(void *self)
{
    return previous_total(self, GET_RESERVED) + committed_bytes();
}

static uint64_t get_used(void *self)
{
    int64_t live_bytes = total_counters().live_bytes;
    return previous_total(self, GET_USED) + (uint64_t)max(live_bytes, 0);
}

static uint64_t get_peak(void *self)
{
    return previous_total(self, GET_PEAK) + committed_bytes();
}

static uint32_t get_alloc_count(void *self)
{
    return ((uint32_t (*)(void *))g_previous_vtable[GET_ALLOC_COUNT])(self) + (uint32_t)total_counters().allocs;
}

static uint64_t get_pool_reserved(void *self)
{
    return previous_total(self, GET_POOL_RESERVED);
}

static uint64_t get_pool_used(void *self)
{
    return previous_total(self, GET_POOL_USED);
}

/* What still goes to the game's allocator waits less with spinning locks. */
static void set_active_locked(bool active)
{
    if (active == is_active())
        return;
    if (active) {
        g_heap_spin = SetCriticalSectionSpinCount(&g_allocator->heap_lock, SPIN_COUNT);
        g_pool_spin = SetCriticalSectionSpinCount(&g_allocator->pool_lock, SPIN_COUNT);
    } else {
        SetCriticalSectionSpinCount(&g_allocator->heap_lock, g_heap_spin);
        SetCriticalSectionSpinCount(&g_allocator->pool_lock, g_pool_spin);
    }
    __atomic_store_n(&g_active, active, __ATOMIC_RELEASE);
}

static void on_allocator_destroyed(void)
{
    AcquireSRWLockExclusive(&g_api_lock);
    if (g_installed && !g_destroyed) {
        set_active_locked(false);
        g_destroyed = true;
    }
    ReleaseSRWLockExclusive(&g_api_lock);
}

static void *destructor(void *self, uint8_t flags)
{
    on_allocator_destroyed();
    return ((void *(*)(void *, uint8_t))g_previous_vtable[DESTRUCTOR])(self, flags);
}

static void cleanup(void *self)
{
    on_allocator_destroyed();
    ((void (*)(void *))g_previous_vtable[CLEANUP])(self);
}

static WrapperVtable g_wrapper = {
    .magic = WRAPPER_MAGIC,
    .slots =
        {
            [DESTRUCTOR] = destructor,
            [CLEANUP] = cleanup,
            [ALLOCATE] = xp_temp_alloc,
            [REALLOCATE] = xp_temp_realloc,
            [FREE] = xp_temp_free,
            [GET_RESERVED] = get_reserved,
            [GET_USED] = get_used,
            [GET_PEAK] = get_peak,
            [GET_ALLOC_COUNT] = get_alloc_count,
            [GET_SIZE] = xp_temp_get_size,
            [GET_POOL_RESERVED] = get_pool_reserved,
            [GET_POOL_USED] = get_pool_used,
        },
};

static bool is_readable(const void *address, size_t bytes)
{
    MEMORY_BASIC_INFORMATION region;
    return VirtualQuery(address, &region, sizeof(region)) && region.State == MEM_COMMIT
           && !(region.Protect & (PAGE_NOACCESS | PAGE_EXECUTE | PAGE_GUARD))
           && (uintptr_t)address + bytes <= (uintptr_t)region.BaseAddress + region.RegionSize;
}

/* The WrapperVtable that contains these slots, from this build or an earlier one; NULL if it is something else. */
static const WrapperVtable *as_wrapper(void **vtable, void **game_vtable)
{
    const WrapperVtable *wrapper = (const WrapperVtable *)((uintptr_t)vtable - offsetof(WrapperVtable, slots));
    bool valid = is_readable(wrapper, sizeof(*wrapper)) && wrapper->magic == WRAPPER_MAGIC
                 && wrapper->game_vtable == game_vtable;
    return valid ? wrapper : NULL;
}

static bool vtable_matches(void **vtable, const uint8_t *text_start, const uint8_t *text_end)
{
    static const CodeCheck allocate = {0x48b7da91c9e722a0, 0x1b, {0}};
    static const CodeCheck reallocate = {0xbeef36f769143c09, 0x20, {0}};
    static const CodeCheck release = {0x7bf365e5b25c4e12, 0x0e, {0}};
    static const CodeCheck get_size = {0x7bf38de5b25c920a, 0x0e, {0}};
    for (int i = 0; i < VTABLE_SLOTS; i++) {
        const uint8_t *function = vtable[i];
        if (function < text_start || function > text_end - 32)
            return false;
    }
    return code_matches(vtable[ALLOCATE], &allocate) && code_matches(vtable[REALLOCATE], &reallocate)
           && code_matches(vtable[FREE], &release) && code_matches(vtable[GET_SIZE], &get_size);
}

static bool reserve_arena(void)
{
    if (g_arena)
        return true;
    void *memory = VirtualAlloc(NULL, ARENA_BYTES + SLAB_BYTES, MEM_RESERVE, PAGE_NOACCESS);
    g_tls = TlsAlloc();
    g_fls = FlsAlloc(on_thread_end);
    if (!memory || g_tls == TLS_OUT_OF_INDEXES || g_fls == FLS_OUT_OF_INDEXES) {
        if (memory)
            VirtualFree(memory, 0, MEM_RELEASE);
        if (g_tls != TLS_OUT_OF_INDEXES)
            TlsFree(g_tls);
        if (g_fls != FLS_OUT_OF_INDEXES)
            FlsFree(g_fls);
        return false;
    }
    for (uint32_t units = 1, class = 0; units < ARRAYSIZE(g_class_of_size); units++) {
        if (units * 16 > k_classes[class].bytes)
            class++;
        g_class_of_size[units] = (uint8_t)class;
    }
    g_process_is_exiting = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlDllShutdownInProgress");
    g_arena = ((uintptr_t)memory + SLAB_BYTES - 1) & ~(uintptr_t)(SLAB_BYTES - 1);
    return true;
}

static int install(GameAllocator *allocator, void **hybrid_vtable, void **heap_vtable, void **pool_vtable,
                   const uint8_t *text_start, const uint8_t *text_end)
{
    if (g_destroyed || (g_installed && allocator != g_allocator))
        return XP_ERR_STATE;
    if (!hybrid_vtable || !is_readable(allocator, sizeof(*allocator))
        || !is_readable(hybrid_vtable, sizeof(g_wrapper.slots)))
        return XP_ERR_ARGS;

    void **vtable = allocator->vtable;
    const WrapperVtable *wrapper = as_wrapper(vtable, hybrid_vtable);
    if (g_installed) { /* xp_alloc_uninstall left the wrapper in place */
        if (!wrapper)
            return XP_ERR_BYTES;
        g_chain_depth = (int)wrapper->depth;
        return XP_OK;
    }
    if (allocator->heap_vtable != heap_vtable || allocator->pool_vtable != pool_vtable
        || allocator->pool_backing != &allocator->heap_vtable || !vtable_matches(hybrid_vtable, text_start, text_end)
        || (vtable != hybrid_vtable && !wrapper))
        return XP_ERR_BYTES;
    if (wrapper && wrapper->depth >= MAX_CHAIN_DEPTH)
        return XP_ERR_CHAIN;
    if (!reserve_arena())
        return XP_ERR_MEMORY;

    g_allocator = allocator;
    g_previous_vtable = vtable;
    g_wrapper.game_vtable = hybrid_vtable;
    g_wrapper.depth = wrapper ? wrapper->depth + 1 : 1;
    g_chain_depth = (int)g_wrapper.depth;
    if (InterlockedCompareExchangePointer((void *volatile *)&allocator->vtable, g_wrapper.slots, vtable) != vtable)
        return XP_ERR_RACE;
    g_installed = true;
    return XP_OK;
}

EXPORT int xp_alloc_install(void *temp_allocator, void *hybrid_vtable, void *heap_vtable, void *pool_vtable,
                            void *text_start, void *text_end)
{
    AcquireSRWLockExclusive(&g_api_lock);
    int result = g_last_error = install(temp_allocator, hybrid_vtable, heap_vtable, pool_vtable, text_start, text_end);
    ReleaseSRWLockExclusive(&g_api_lock);
    return result;
}

EXPORT int xp_alloc_set_active(int active)
{
    int result = XP_ERR_STATE;
    AcquireSRWLockExclusive(&g_api_lock);
    if (g_installed && !g_destroyed) {
        set_active_locked(active);
        result = XP_OK;
    }
    g_last_error = result;
    ReleaseSRWLockExclusive(&g_api_lock);
    return result;
}

/* Once a slab exists the wrapper stays, inactive: the game may still hold blocks from it and must free them here. */
EXPORT int xp_alloc_uninstall(void)
{
    int result = XP_OK;
    AcquireSRWLockExclusive(&g_api_lock);
    if (g_installed && !g_destroyed) {
        set_active_locked(false);
        AcquireSRWLockExclusive(&g_arena_lock); /* waits for a commit_slab that began while active */
        bool unused = g_slab_count == 0;
        ReleaseSRWLockExclusive(&g_arena_lock);
        if (unused) {
            void *found = InterlockedCompareExchangePointer((void *volatile *)&g_allocator->vtable, g_previous_vtable,
                                                            g_wrapper.slots);
            g_installed = found != g_wrapper.slots;
            result = g_installed ? XP_ERR_RACE : XP_OK;
        }
    }
    g_last_error = result;
    ReleaseSRWLockExclusive(&g_api_lock);
    return result;
}

EXPORT void xp_alloc_get_stats(AllocatorStats *out)
{
    Counters total = total_counters();
    *out = (AllocatorStats){
        .fast_allocs = (uint64_t)total.allocs,
        .fast_frees = (uint64_t)total.frees,
        .fallback_allocs = g_fallback_allocs,
        .fallback_frees = g_fallback_frees,
        .central_hits = (uint64_t)total.central_hits,
        .central_misses = (uint64_t)total.central_misses,
        .arena_full = g_arena_full,
        .corrupt = g_corrupt,
        .live_blocks = total.allocs - total.frees,
        .live_bytes = total.live_bytes,
        .committed_bytes = committed_bytes(),
        .slabs_used = (int32_t)g_slab_count,
        .slabs_max = MAX_SLABS,
        .active_threads = g_active_threads,
        .exited_threads = g_ended_threads,
        .installed = g_installed,
        .active = is_active(),
        .chain_depth = g_chain_depth,
        .last_error = g_last_error,
    };
}
