/* The game's Context.GatherCommands and Device.GatherCommands against the patched ones, on random command lists. */
#include "game.h"

#define DEVICE_GATHER 0x140227780
#define CONTEXT_GATHER 0x14023beb0
#define CONTEXT_BYTES 0x2f78
#define CONTEXTS 12
#define LISTS 87
#define MAX_BLOCKS 24
#define CAPACITY (1u << 22)
#define OUTPUT_BYTES (2 * CONTEXTS * MAX_BLOCKS * sizeof(CommandBlock))

typedef void *(*gather_fn)(Context *context, uint32_t *count, uint32_t list, Command *output, uint32_t capacity);

typedef struct Device {
    uint8_t unknown_00[8];
    uint8_t *contexts;
    uint8_t unknown_10[0x5c];
    uint32_t context_count;
} Device;
_Static_assert(offsetof(Device, context_count) == 0x6c, "");

/* What Device.GatherCommands returns. */
typedef struct Gathered {
    Command *cursor;
    uint32_t room, total;
    void *lists[CONTEXTS];
    uint32_t counts[CONTEXTS];
} Gathered;

static int (*xp_sort_install)(void *, void *);
static int (*xp_sort_uninstall)(void);
static void (*xp_sort_set_verify)(int);
static void (*xp_sort_get_stats)(SortStats *);
static gather_fn xp_gather_commands;

static uint8_t *g_contexts;
static CommandBlock *g_blocks;
static Command *g_expected, *g_actual;

static int install(void)
{
    return xp_sort_install(GAME(DEVICE_GATHER), GAME(CONTEXT_GATHER));
}

static Context *context_at(int index)
{
    return (Context *)(g_contexts + index * CONTEXT_BYTES);
}

static uint32_t random_key(int kind, uint32_t index)
{
    uint32_t key = random_u32();
    switch (kind) {
    case 0:
        return key;
    case 1:
        return key % 8;
    case 2:
        return 7;
    case 3:
        return key & 0xff00ff00;
    case 4:
        return index;
    default:
        return key & 0xff;
    }
}

static uint32_t random_block_count(void)
{
    return one_in(5) ? random_below(MAX_BLOCKS + 1) : random_below(4);
}

/* Block counts and command counts as in the game, with extra weight on the edges of the sort's small case. */
static void fill_list(CommandList *list, CommandBlock *blocks)
{
    static const uint32_t edges[] = {0, 1, 2, 63, 64, 65};
    uint32_t block_count = random_block_count();
    uint32_t unused = 1 + random_below(BLOCK_COMMANDS - 1);
    if (block_count == 1 && one_in(3))
        unused = BLOCK_COMMANDS - edges[random_below(ARRAYSIZE(edges))];
    list->first = block_count ? blocks : NULL;
    list->block_count = block_count;
    list->unused_commands = block_count ? unused : 0;

    int kind = (int)random_below(6);
    for (uint32_t i = 0; i < block_count * BLOCK_COMMANDS; i++)
        blocks[i / BLOCK_COMMANDS].commands[i % BLOCK_COMMANDS] = (Command){random_key(kind, i), i, random_u32()};
    for (uint32_t block = 0; block + 1 < block_count; block++)
        blocks[block].next = &blocks[block + 1];
}

static void gather_device(uint32_t list, Command *output, Gathered *result)
{
    typedef void (*device_gather_fn)(Device *, uint32_t, Command **, uint32_t *, void **, uint32_t *, uint32_t *);
    uint8_t memory[0x100] = {0};
    Device *device = (Device *)memory;
    device->contexts = g_contexts;
    device->context_count = CONTEXTS;
    memset(result, 0, sizeof(*result));
    result->cursor = output;
    result->room = CAPACITY;
    ((device_gather_fn)DEVICE_GATHER)(device, list, &result->cursor, &result->room, result->lists, result->counts,
                                      &result->total);
}

static uint32_t compare_context(int index, uint32_t list)
{
    uint32_t expected_count = 9, actual_count = 9;
    void *expected = ((gather_fn)CONTEXT_GATHER)(context_at(index), &expected_count, list, g_expected, CAPACITY);
    void *actual = xp_gather_commands(context_at(index), &actual_count, list, g_actual, CAPACITY);
    size_t bytes = context_at(index)->lists[list].block_count * sizeof(CommandBlock);
    check(expected_count == actual_count && !expected == !actual, "another count than the game's");
    check(memcmp(g_expected, g_actual, bytes) == 0, "another order than the game's");
    return actual_count;
}

static void compare_device(uint32_t list)
{
    Gathered actual, expected;
    gather_device(list, g_actual, &actual);
    check(xp_sort_uninstall() == XP_OK, "uninstall");
    gather_device(list, g_expected, &expected);
    check(install() == XP_OK, "install");
    check(actual.total == expected.total && actual.room == expected.room
              && memcmp(actual.counts, expected.counts, sizeof(actual.counts)) == 0
              && actual.cursor - g_actual == expected.cursor - g_expected
              && memcmp(g_actual, g_expected, actual.total * sizeof(Command)) == 0,
          "Device.GatherCommands gives another result");
}

static void test_install(void)
{
    uint8_t before[0x132];
    memcpy(before, GAME(DEVICE_GATHER), sizeof(before));
    CHECK_REFUSES_CHANGE(CONTEXT_GATHER + 0x100, install());
    CHECK_REFUSES_CHANGE(CONTEXT_GATHER + 0x15d, install()); /* another call target */
    check(install() == XP_OK, "install");
    check(xp_sort_uninstall() == XP_OK, "uninstall");
    check(memcmp(before, GAME(DEVICE_GATHER), sizeof(before)) == 0, "the game's bytes were not restored");
    check(install() == XP_OK, "reinstall");
}

/* Fills the same list of every context. All lists share g_blocks, so only the last one filled is valid. */
static uint32_t fill_random_list(void)
{
    uint32_t list = random_below(LISTS);
    for (int i = 0; i < CONTEXTS; i++)
        fill_list(&context_at(i)->lists[list], g_blocks + i * MAX_BLOCKS);
    return list;
}

static void test_same_as_game(void)
{
    long rounds = 0;
    long long commands = 0;
    for (double end = now_us() + 5e6; now_us() < end; rounds++) {
        uint32_t list = fill_random_list();
        for (int i = 0; i < CONTEXTS; i++)
            commands += compare_context(i, list);
        compare_device(list);
    }
    printf("%ld lists (%lld commands) and %ld device passes identical\n", rounds * CONTEXTS, commands, rounds);
}

static void test_verify_mode(void)
{
    xp_sort_set_verify(1);
    for (int i = 0; i < 100; i++) {
        Gathered result;
        gather_device(fill_random_list(), g_actual, &result);
    }
    check(xp_sort_uninstall() == XP_OK, "uninstall");
    SortStats stats;
    xp_sort_get_stats(&stats);
    check(stats.verified > 0 && stats.mismatches == 0, "verification");
    check(!stats.verify, "verification stayed on after the uninstall");
    printf("verify mode: %llu lists checked, 0 disagreed\n", stats.verified);
}

int main(int count, char **arguments)
{
    (void)count;
    set_up(arguments);
    LOAD(xp_sort_install);
    LOAD(xp_sort_uninstall);
    LOAD(xp_sort_set_verify);
    LOAD(xp_sort_get_stats);
    LOAD(xp_gather_commands);
    g_contexts = calloc(CONTEXTS, CONTEXT_BYTES);
    g_blocks = _aligned_malloc(CONTEXTS * MAX_BLOCKS * sizeof(CommandBlock), 64);
    g_expected = _aligned_malloc(OUTPUT_BYTES, 64);
    g_actual = _aligned_malloc(OUTPUT_BYTES, 64);

    test_install();
    test_same_as_game();
    test_verify_mode();
    ExitProcess(0);
}
