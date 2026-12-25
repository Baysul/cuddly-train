/* hkaPose::accessBoneModelSpace finds a bone's children by scanning the whole skeleton. This keeps a table of
 * children per skeleton instead. docs/research/engine-patches.md, "Havok child table". */
#include "game_structs.h"
#include "patch.h"

#define SLOT_BITS 12
#define SLOTS (1u << SLOT_BITS)
#define MAX_PROBE 32
#define MAX_TABLE_BYTES (64u << 20)
#define RETIRE_FRAMES 3600 /* game threads read tables without a lock, so a replaced one is freed much later */

typedef Transform *(*access_fn)(HavokPose *pose, int bone, int propagate);

typedef struct ChildTable {
    const HavokSkeleton *skeleton;
    const int16_t *parents; /* the skeleton's own array */
    int16_t *parents_copy;
    int bone_count;
    uint16_t *first; /* the children of bone b are child[first[b]] up to child[first[b + 1] - 1] */
    int16_t *child;
    uint32_t bytes;
    volatile LONG validated_frame;
    LONG retired_frame;
    struct ChildTable *next_retired;
} ChildTable;

static SRWLOCK g_lock = SRWLOCK_INIT;
static Detour g_detour;
static access_fn g_original;
static calculate_fn g_calculate;
static HavokStats g_stats; /* plain increments from several threads: approximate */
static volatile LONG g_verify;
static volatile LONG g_frame = 1;
static ChildTable *volatile g_slots[SLOTS];
static ChildTable *g_oldest_retired, *g_newest_retired;

static unsigned first_slot(const HavokSkeleton *skeleton)
{
    uint64_t x = (uintptr_t)skeleton;
    x ^= x >> 17;
    x *= 0x9E3779B97F4A7C15;
    return (unsigned)(x >> (64 - SLOT_BITS));
}

static bool has_parent(const int16_t *parents, int bone)
{
    return parents[bone] >= 0 && parents[bone] < bone;
}

static ChildTable *build_table(const HavokSkeleton *skeleton, const int16_t *parents, int bone_count)
{
    size_t parents_bytes = sizeof(int16_t) * (size_t)bone_count;
    size_t bytes = sizeof(ChildTable) + 3 * parents_bytes + sizeof(uint16_t);
    if (g_stats.bytes + bytes > MAX_TABLE_BYTES)
        return NULL;
    ChildTable *table = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);
    if (!table)
        return NULL;
    table->skeleton = skeleton;
    table->parents = parents;
    table->bone_count = bone_count;
    table->bytes = (uint32_t)bytes;
    table->validated_frame = g_frame;
    table->parents_copy = (int16_t *)(table + 1);
    table->child = table->parents_copy + bone_count;
    table->first = (uint16_t *)(table->child + bone_count);
    memcpy(table->parents_copy, parents, parents_bytes);
    parents = table->parents_copy;

    uint16_t *first = table->first;
    for (int bone = 1; bone < bone_count; bone++)
        if (has_parent(parents, bone))
            first[parents[bone]]++;
    for (int bone = 1; bone <= bone_count; bone++)
        first[bone] += first[bone - 1];
    /* first[] now holds the end of each range. Filling backwards turns it into the start and keeps bones in order. */
    for (int bone = bone_count - 1; bone > 0; bone--)
        if (has_parent(parents, bone))
            table->child[--first[parents[bone]]] = (int16_t)bone;

    g_stats.bytes += bytes;
    g_stats.tables++;
    return table;
}

/* Compares the parents once a frame: another skeleton may have been loaded at the same address. */
static bool still_valid(ChildTable *table, const int16_t *parents, int bone_count)
{
    if (table->parents != parents || table->bone_count != bone_count)
        return false;
    LONG frame = g_frame;
    if (table->validated_frame == frame)
        return true;
    if (memcmp(table->parents_copy, parents, sizeof(int16_t) * (size_t)bone_count) != 0)
        return false;
    table->validated_frame = frame;
    return true;
}

static void retire_locked(ChildTable *table)
{
    table->retired_frame = g_frame;
    table->next_retired = NULL;
    if (g_newest_retired)
        g_newest_retired->next_retired = table;
    else
        g_oldest_retired = table;
    g_newest_retired = table;
}

static void free_retired_locked(void)
{
    ULONG frame = (ULONG)g_frame;
    while (g_oldest_retired && frame - (ULONG)g_oldest_retired->retired_frame > RETIRE_FRAMES) {
        ChildTable *table = g_oldest_retired;
        g_oldest_retired = table->next_retired;
        if (!g_oldest_retired)
            g_newest_retired = NULL;
        g_stats.bytes -= table->bytes;
        HeapFree(GetProcessHeap(), 0, table);
    }
}

/* The slot that holds the skeleton's table, else an empty one, else the one unused for longest. */
static unsigned choose_slot(const HavokSkeleton *skeleton)
{
    unsigned first = first_slot(skeleton), chosen = first;
    LONG frame = g_frame, oldest = -1;
    for (unsigned i = 0; i < MAX_PROBE; i++) {
        unsigned slot = (first + i) & (SLOTS - 1);
        ChildTable *table = g_slots[slot];
        if (!table || table->skeleton == skeleton)
            return slot;
        LONG age = frame - table->validated_frame;
        if (age > oldest) {
            oldest = age;
            chosen = slot;
        }
    }
    return chosen;
}

static ChildTable *replace_table(const HavokSkeleton *skeleton, const int16_t *parents, int bone_count)
{
    AcquireSRWLockExclusive(&g_lock);
    unsigned slot = choose_slot(skeleton);
    ChildTable *old = g_slots[slot], *table = old;
    if (!old || old->skeleton != skeleton || !still_valid(old, parents, bone_count)) {
        free_retired_locked();
        table = build_table(skeleton, parents, bone_count);
        if (table) {
            __atomic_store_n(&g_slots[slot], table, __ATOMIC_RELEASE);
            if (old) {
                if (old->skeleton == skeleton)
                    g_stats.rebuilds++;
                else
                    g_stats.evictions++;
                retire_locked(old);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return table;
}

static ChildTable *find_table(const HavokSkeleton *skeleton, const int16_t *parents, int bone_count)
{
    unsigned first = first_slot(skeleton);
    for (unsigned i = 0; i < MAX_PROBE; i++) {
        ChildTable *table = __atomic_load_n(&g_slots[(first + i) & (SLOTS - 1)], __ATOMIC_ACQUIRE);
        if (!table)
            break;
        if (table->skeleton == skeleton) {
            if (still_valid(table, parents, bone_count))
                return table;
            break;
        }
    }
    return replace_table(skeleton, parents, bone_count);
}

static bool matches_scan(const ChildTable *table, const int16_t *parents, int bone)
{
    int next = table->first[bone], end = table->first[bone + 1];
    for (int other = bone + 1; other < table->bone_count; other++)
        if (parents[other] == bone && (next == end || table->child[next++] != other))
            return false;
    return next == end;
}

/* The skeleton's table, if it still lists the right children for this bone. */
static const ChildTable *usable_table(const HavokSkeleton *skeleton, int bone)
{
    if (!skeleton || !skeleton->parents || bone < 0 || bone >= skeleton->bone_count || skeleton->bone_count > INT16_MAX)
        return NULL;
    const int16_t *parents = skeleton->parents;
    ChildTable *table = find_table(skeleton, parents, skeleton->bone_count);
    if (!table)
        return NULL;
    if (g_verify) {
        if (!matches_scan(table, parents, bone)) {
            InterlockedIncrement64((volatile LONG64 *)&g_stats.mismatches);
            table->validated_frame = 0;
            return NULL;
        }
        g_stats.verified++;
    }
    for (int i = table->first[bone], end = table->first[bone + 1]; i < end; i++) {
        if (parents[table->child[i]] != bone) {
            table->validated_frame = 0;
            return NULL;
        }
    }
    return table;
}

/* The caller may change the model transform, so the local one counts as out of date afterwards. */
static inline void open_model_transform(HavokPose *pose, int bone)
{
    if (pose->flags[bone] & MODEL_DIRTY)
        g_calculate(pose, bone);
    pose->flags[bone] = LOCAL_DIRTY;
    pose->local_in_sync = 0;
}

EXPORT Transform *xp_havok_access_bone_model_space(HavokPose *pose, int bone, int propagate)
{
    if (propagate) {
        g_stats.propagate++;
        return g_original(pose, bone, propagate);
    }
    const ChildTable *table = usable_table(pose->skeleton, bone);
    if (!table) {
        g_stats.fallback++;
        return g_original(pose, bone, propagate);
    }
    g_stats.fast++;
    for (int i = table->first[bone], end = table->first[bone + 1]; i < end; i++)
        open_model_transform(pose, table->child[i]);
    open_model_transform(pose, bone);
    return &pose->model[bone];
}

/* accessBoneModelSpace without its PROPAGATE part: the start, and the tail that it jumps to. */
static const CodeCheck k_start = {0xf13cee568ce1c4c3, 0x8a, {0x35, 0x60, 0x86}};
static const CodeCheck k_tail = {0xb0d431b616f46cd3, 0x4d, {0x24}};

#define PATCH_AT 0x08 /* sub rsp,0b8h */
/* mov rax,rsp; mov [rax+10h],edx; push rbx; push rdi; sub rsp,0b8h; mov [rax+18h],rbp */
static const uint8_t k_prologue[] = {0x48, 0x8b, 0xc4, 0x89, 0x50, 0x10, 0x53, 0x57, 0x48, 0x81,
                                     0xec, 0xb8, 0,    0,    0,    0x48, 0x89, 0x68, 0x18};

static int install(uint8_t *function)
{
    if (!function)
        return XP_ERR_ARGS;
    int result = detour_begin(&g_detour, function + PATCH_AT);
    if (result != XP_OK)
        return result;
    if (!code_matches(function, &k_start))
        return XP_ERR_BYTES;
    uint8_t *tail = target_of(function, 0x86), *calculate = target_of(function, 0x60);
    if (target_of(function, 0x35) != tail || !code_matches(tail, &k_tail) || target_of(tail, 0x24) != calculate)
        return XP_ERR_BYTES;

    g_calculate = (calculate_fn)(void *)calculate;
    if (!g_detour.stub)
        g_original = make_trampoline(k_prologue, sizeof(k_prologue), function + sizeof(k_prologue));
    if (!g_original)
        return XP_ERR_MEMORY;
    static const uint8_t undo[] = {0x5f, 0x5b}; /* pop rdi; pop rbx */
    return detour_install(&g_detour, OPCODE_JUMP, undo, sizeof(undo), xp_havok_access_bone_model_space);
}

EXPORT int xp_havok_install(void *access_bone_model_space)
{
    AcquireSRWLockExclusive(&g_lock);
    int result = g_stats.last_error = install(access_bone_model_space);
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

EXPORT int xp_havok_uninstall(void)
{
    AcquireSRWLockExclusive(&g_lock);
    int result = g_stats.last_error = detour_remove(&g_detour);
    InterlockedExchange(&g_verify, 0);
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

EXPORT void xp_havok_set_verify(int on)
{
    InterlockedExchange(&g_verify, on != 0);
}

/* Once per frame, from the main thread. */
EXPORT void xp_new_frame(void)
{
    LONG frame = InterlockedIncrement(&g_frame);
    if (frame % 1024 == 0 && g_oldest_retired && TryAcquireSRWLockExclusive(&g_lock)) {
        free_retired_locked();
        ReleaseSRWLockExclusive(&g_lock);
    }
}

EXPORT void xp_get_stats(HavokStats *out)
{
    *out = g_stats;
    out->installed = g_detour.installed;
    out->verify = g_verify;
    out->version = XP_VERSION;
}
