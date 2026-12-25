/* Context.GatherCommands collects a frame's render commands and sorts them by key. The game copies them twice and
 * merge sorts; this copies them once and radix sorts, with the same result.
 * docs/research/engine-patches.md, "Command sort". */
#include "game_structs.h"
#include "patch.h"

#define INSERTION_SORT_LIMIT 64u

typedef void *(*gather_fn)(Context *context, uint32_t *count, uint32_t list, Command *output, uint32_t capacity);

static SRWLOCK g_lock = SRWLOCK_INIT;
static Detour g_detour;
static gather_fn g_original;
static SortStats g_stats;
static volatile LONG g_verify;

/* Whether the last sort of a list took an odd number of passes, to guess which buffer the next one ends in. */
static volatile uint8_t g_odd_passes[32][128];

static volatile uint8_t *odd_passes(const Context *context, uint32_t list)
{
    return &g_odd_passes[(uintptr_t)context / 8 % 32][list % 128];
}

static void insertion_sort(Command *commands, uint32_t count)
{
    for (uint32_t i = 1; i < count; i++) {
        Command moving = commands[i];
        uint32_t at = i;
        for (; at > 0 && commands[at - 1].key > moving.key; at--)
            commands[at] = commands[at - 1];
        commands[at] = moving;
    }
}

static void radix_pass(const Command *from, Command *to, uint32_t count, const uint32_t *histogram, int shift)
{
    uint32_t next[256], total = 0;
    for (int byte = 0; byte < 256; byte++) {
        next[byte] = total;
        total += histogram[byte];
    }
    for (uint32_t i = 0; i < count; i++)
        to[next[from[i].key >> shift & 0xff]++] = from[i];
}

/* Sorts back and forth between the two buffers and returns the number of passes: after an odd number the result is in
 * `other`. */
static int radix_sort(Command *commands, Command *other, uint32_t count)
{
    uint32_t histograms[4][256] = {0};
    for (uint32_t i = 0; i < count; i++) {
        uint32_t key = commands[i].key;
        histograms[0][key & 0xff]++;
        histograms[1][key >> 8 & 0xff]++;
        histograms[2][key >> 16 & 0xff]++;
        histograms[3][key >> 24]++;
    }
    uint32_t any_key = commands[0].key;
    int passes = 0;
    for (int byte = 0; byte < 4; byte++) {
        int shift = 8 * byte;
        bool all_equal = histograms[byte][any_key >> shift & 0xff] == count;
        if (all_equal)
            continue;
        radix_pass(commands, other, count, histograms[byte], shift);
        Command *sorted = other;
        other = commands;
        commands = sorted;
        passes++;
    }
    return passes;
}

static void copy_blocks(const CommandList *list, Command *to)
{
    const CommandBlock *block = list->first;
    for (uint32_t i = 0; i < list->block_count; i++, to += BLOCK_COMMANDS) {
        if (i > 0)
            block = block->next;
        memcpy(to, block, sizeof(*block));
    }
}

static void verify(Context *context, uint32_t list, const Command *output, uint32_t count, uint32_t total,
                   uint32_t capacity)
{
    Command *expected = HeapAlloc(GetProcessHeap(), 0, 2 * total * sizeof(Command));
    if (!expected)
        return;
    uint32_t expected_count = 0;
    void *result = g_original(context, &expected_count, list, expected, capacity);
    count_atomic(&g_stats.verified, 1);
    if (result != expected || expected_count != count || memcmp(expected, output, total * sizeof(Command)) != 0)
        count_atomic(&g_stats.mismatches, 1);
    HeapFree(GetProcessHeap(), 0, expected);
}

/* `output` has room for the list twice. The first half receives the sorted commands and, unsorted, the unused end of
 * the last block, which the game copies too. The second half is scratch. */
EXPORT void *xp_gather_commands(Context *context, uint32_t *out_count, uint32_t list_index, Command *output,
                                uint32_t capacity)
{
    const CommandList *list = &context->lists[list_index];
    *out_count = 0;
    if (list->block_count == 0)
        return NULL;
    uint32_t total = list->block_count * BLOCK_COMMANDS;
    uint32_t count = total - list->unused_commands;
    bool sizes_overflow = list->block_count >= 1u << 18 || count > total;
    if (sizes_overflow) {
        count_atomic(&g_stats.fallbacks, 1);
        return g_original(context, out_count, list_index, output, capacity);
    }

    Command *scratch = output + total;
    volatile uint8_t *odd_last_time = odd_passes(context, list_index);
    bool small = count < INSERTION_SORT_LIMIT;
    Command *copy = !small && *odd_last_time ? scratch : output;
    Command *sorted = copy;
    copy_blocks(list, copy);
    if (small) {
        insertion_sort(copy, count);
        count_atomic(&g_stats.small, 1);
    } else {
        Command *other = copy == output ? scratch : output;
        int passes = radix_sort(copy, other, count);
        bool odd = passes % 2;
        sorted = odd ? other : copy;
        *odd_last_time = odd;
        count_atomic(&g_stats.passes, (uint64_t)passes);
    }
    if (sorted != output) {
        memcpy(output, sorted, count * sizeof(Command));
        count_atomic(&g_stats.extra_copies, 1);
    }
    if (copy != output)
        memcpy(output + count, copy + count, (total - count) * sizeof(Command));

    *out_count = count;
    count_atomic(&g_stats.calls, 1);
    count_atomic(&g_stats.records, count);
    if (g_verify)
        verify(context, list_index, output, count, total, capacity);
    return output;
}

/* Device.GatherCommands, its call to Context.GatherCommands, and that function's merge sort and memcpy. */
static const CodeCheck k_device_gather = {0x5b2e5589d0da3a76, 0x132, {0x9a}};
static const CodeCheck k_context_gather = {0x62072c6683cb2306, 0x21b, {0x7d, 0x9f, 0x148, 0x15d, 0x1f1}};
static const CodeCheck k_merge_sort = {0x0f2afa1941a514a1, 0x1ba, {0x197}};
#define CALL_AT 0x99

static int install(uint8_t *device_gather, uint8_t *context_gather)
{
    if (!device_gather || !context_gather)
        return XP_ERR_ARGS;
    int result = detour_begin(&g_detour, device_gather + CALL_AT);
    if (result != XP_OK)
        return result;
    if (!code_matches(device_gather, &k_device_gather) || !code_matches(context_gather, &k_context_gather)
        || target_of(device_gather, CALL_AT + 1) != context_gather)
        return XP_ERR_BYTES;
    uint8_t *merge_sort = target_of(context_gather, 0x148), *copy = target_of(context_gather, 0x7d);
    if (target_of(context_gather, 0x15d) != merge_sort || target_of(context_gather, 0x9f) != copy
        || target_of(context_gather, 0x1f1) != copy || !code_matches(merge_sort, &k_merge_sort)
        || target_of(merge_sort, 0x197) != copy)
        return XP_ERR_BYTES;
    g_original = (gather_fn)(void *)context_gather;
    return detour_install(&g_detour, OPCODE_CALL, NULL, 0, xp_gather_commands);
}

EXPORT int xp_sort_install(void *device_gather, void *context_gather)
{
    AcquireSRWLockExclusive(&g_lock);
    int result = g_stats.last_error = install(device_gather, context_gather);
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

EXPORT int xp_sort_uninstall(void)
{
    AcquireSRWLockExclusive(&g_lock);
    int result = g_stats.last_error = detour_remove(&g_detour);
    InterlockedExchange(&g_verify, 0);
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

EXPORT void xp_sort_set_verify(int on)
{
    InterlockedExchange(&g_verify, on != 0);
}

EXPORT void xp_sort_get_stats(SortStats *out)
{
    *out = g_stats;
    out->installed = g_detour.installed;
    out->verify = g_verify;
    out->version = XP_VERSION;
}
