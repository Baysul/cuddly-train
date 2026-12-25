/* The replaced Notifier.Link and the game's own Unlink: against a model, with threads caught inside them while the
 * patch goes in, and with threads creating and destroying nodes. */
#include "game.h"

#define LINK 0x140216890
#define UNLINK 0x1402168f0
#define LINK_AND_UNLINK_BYTES 0xe0
#define LIST_LOCK ((CRITICAL_SECTION *)GAME(0x14290ff40))
#define LIST_HEAD (*(Node **)GAME(0x14290ff28))
#define ENTER_CRITICAL_SECTION_IMPORT (*(void **)GAME(0x14211a648))
#define WATCH_COUNT 64

typedef struct Resource {
    uint8_t before[0x40]; /* a constant buffer's flags come before its node */
    Node node;
    uint32_t fields[14];
    bool live;
} Resource;

static int (*xp_notifier_install)(void *, void *, void *, void *, void *, void *);
static int (*xp_notifier_uninstall)(void);
static int (*xp_notifier_set_active)(int);
static int (*xp_notifier_classify)(Node *);
static void (*xp_notifier_watch)(int);
static void (*xp_notifier_get_stats)(NotifierStats *);
static void (*const Link)(Node *) = (void *)LINK;
static void (*const Unlink)(Node *) = (void *)UNLINK;

static int install(void)
{
    return xp_notifier_install(GAME(LINK), GAME(UNLINK), GAME(TEXT_START), GAME(TEXT_END), GAME(IMAGE_START),
                               GAME(IMAGE_END));
}

static NotifierStats get_stats(void)
{
    NotifierStats stats;
    xp_notifier_get_stats(&stats);
    return stats;
}

/* ---- Resources ---- */

/* Where each class keeps its flags, and values that make its callbacks idle or let them work. */
typedef struct ResourceClass {
    uint64_t vtable;
    int flags_offset;
    uint32_t idle_flags, working_flags;
} ResourceClass;

static const ResourceClass k_classes[] = {
    {0x142150658, 0x1c, 0x100, 0x10},  /* shader-resource buffer */
    {0x142150718, 0x1c, 0x100, 0x10},  /* vertex buffer */
    {0x1421507d8, 0x20, 0x41, 0x01},   /* index buffer */
    {0x142150240, 0x3c, 0x10, 0x2000}, /* texture */
    {0x142150880, -0x14, 0, 0x4000},   /* constant buffer */
    {0x142150668, 0x1c, 0, 0},         /* not a vtable that the patch recognises */
};

static void set_flags(Resource *resource, const ResourceClass *class, bool working)
{
    *(uint32_t *)((uint8_t *)&resource->node + class->flags_offset) =
        working ? class->working_flags : class->idle_flags;
}

static Resource *create(const ResourceClass *class, bool working)
{
    Resource *resource = calloc(1, sizeof(*resource));
    resource->node.vtable = GAME(class->vtable);
    resource->live = true;
    set_flags(resource, class, working);
    Link(&resource->node);
    return resource;
}

static Resource *create_random(void)
{
    return create(&k_classes[random_below(ARRAYSIZE(k_classes))], one_in(5));
}

static void destroy(Resource *resource)
{
    Unlink(&resource->node);
    check(!resource->node.next && !resource->node.previous, "links left after Unlink");
    memset(resource, 0xdd, sizeof(*resource));
    resource->live = false;
    free(resource);
}

static bool is_idle(Resource *resource)
{
    return xp_notifier_classify(&resource->node) % 2;
}

static int listed_count(void)
{
    int count = 0;
    Node *newer = NULL;
    for (Node *node = LIST_HEAD; node; newer = node, node = node->previous, count++) {
        check(CONTAINING_RECORD(node, Resource, node)->live, "a dead node is listed");
        check(node->next == newer, "broken link");
    }
    return count;
}

static void watch_full_pass(int nodes)
{
    for (int i = 0; i < 2 * (nodes / WATCH_COUNT + 2); i++)
        xp_notifier_watch(WATCH_COUNT);
}

/* ---- Threads inside Link or Unlink, before the lock, while the patch goes in ---- */

static HANDLE g_entered, g_continue;

static void WINAPI enter_when_told(CRITICAL_SECTION *lock)
{
    SetEvent(g_entered);
    WaitForSingleObject(g_continue, INFINITE);
    EnterCriticalSection(lock);
}

static DWORD WINAPI call_link(void *node)
{
    Link(node);
    return 0;
}

static DWORD WINAPI call_unlink(void *node)
{
    Unlink(node);
    return 0;
}

static void install_during(LPTHREAD_START_ROUTINE call, Resource *resource, bool watch_first)
{
    ResetEvent(g_entered);
    ResetEvent(g_continue);
    ENTER_CRITICAL_SECTION_IMPORT = enter_when_told;
    HANDLE thread = CreateThread(NULL, 0, call, &resource->node, 0, NULL);
    WaitForSingleObject(g_entered, INFINITE);
    ENTER_CRITICAL_SECTION_IMPORT = EnterCriticalSection;
    check(install() == XP_OK && xp_notifier_set_active(1) == XP_OK, "install during a call");
    if (watch_first)
        xp_notifier_watch(1);
    SetEvent(g_continue);
    WaitForSingleObject(thread, INFINITE);
}

static void test_unlink_in_flight(int count, int position, bool watch_first)
{
    Resource *resources[4];
    for (int i = 0; i < count; i++)
        resources[i] = create(&k_classes[0], false);
    install_during(call_unlink, resources[position], watch_first);
    check(!resources[position]->node.next && !resources[position]->node.previous, "links left by the Unlink");
    memset(resources[position], 0xdd, sizeof(Resource));
    check(!LIST_HEAD, "an idle node is listed");
    for (int i = 0; i < 2 * (count + 1); i++)
        xp_notifier_watch(1);
    NotifierStats stats = get_stats();
    check(stats.skipped == count - 1 && !stats.stale && !stats.flips, "count of skipped nodes");
    check(xp_notifier_uninstall() == XP_OK && listed_count() == count - 1, "uninstall");
    for (int i = 0; i < count; i++)
        if (i != position)
            destroy(resources[i]);
    check(!LIST_HEAD, "list not empty");
    free(resources[position]);
}

static void test_calls_in_flight(void)
{
    for (int count = 1; count <= 4; count++)
        for (int position = 0; position < count; position++)
            for (int watch_first = 0; watch_first < 2; watch_first++)
                test_unlink_in_flight(count, position, watch_first);

    Resource *resource = create(&k_classes[0], false);
    Unlink(&resource->node);
    install_during(call_link, resource, true);
    check(listed_count() == 1, "a Link in flight must link");
    destroy(resource);
    check(!LIST_HEAD && xp_notifier_uninstall() == XP_OK, "uninstall");
    puts("installed during calls to Link and Unlink");
}

/* ---- One thread against a model: a node is listed if it can work or is unrecognised, or if the skip is off ---- */

#define RESOURCES 3000
static Resource *g_resources[RESOURCES];

static void change_random_resource(void)
{
    Resource **resource = &g_resources[random_below(RESOURCES)];
    if (!*resource) {
        *resource = create_random();
    } else if (one_in(8)) {
        Unlink(&(*resource)->node);
        Unlink(&(*resource)->node);
        Link(&(*resource)->node);
    } else {
        destroy(*resource);
        *resource = NULL;
    }
}

static void check_against_model(bool active)
{
    int listed = 0, skipped = 0;
    for (int i = 0; i < RESOURCES; i++) {
        if (!g_resources[i])
            continue;
        if (!active || !is_idle(g_resources[i])) {
            listed++;
            continue;
        }
        skipped++;
        const Node *node = &g_resources[i]->node;
        bool links_agree =
            node->next && node->next->previous == node && (!node->previous || node->previous->next == node);
        check(links_agree, "broken link between skipped nodes");
    }
    check(listed_count() == listed, "another number of listed nodes than the model");
    watch_full_pass(RESOURCES);
    check(get_stats().skipped == skipped, "another number of skipped nodes than the model");
}

static void test_against_model(void)
{
    for (int i = 0; i < RESOURCES; i += 2)
        g_resources[i] = create_random();
    check(install() == XP_OK && listed_count() == RESOURCES / 2, "install");
    long operations = 0;
    double end = now_us() + 2.5e6;
    for (int round = 0; now_us() < end; round++) {
        bool active = round % 4 != 3;
        check(xp_notifier_set_active(active) == XP_OK, "turn on or off");
        for (int i = 0; i < 4000; i++, operations++) {
            change_random_resource();
            if (one_in(16))
                xp_notifier_watch((int)random_below(200));
        }
        check_against_model(active);
    }
    printf("%ld operations match the model\n", operations);
}

static void test_watchdog(void)
{
    enum { CHANGED = 40 };
    xp_notifier_set_active(1);
    uint64_t flips = get_stats().flips;
    int listed = listed_count(), changed = 0;
    for (int i = 0; i < RESOURCES && changed < CHANGED; i++) {
        Resource *resource = g_resources[i];
        if (resource && resource->node.vtable == GAME(k_classes[0].vtable) && is_idle(resource)) {
            set_flags(resource, &k_classes[0], true);
            changed++;
        }
    }
    watch_full_pass(RESOURCES);
    check(changed == CHANGED && get_stats().flips - flips == CHANGED, "nodes that can work again were missed");
    check(listed_count() == listed + CHANGED, "nodes that can work again are not listed");
    printf("watchdog put %d changed nodes back\n", CHANGED);
}

static void test_uninstall(const uint8_t *code)
{
    int count = 0;
    for (int i = 0; i < RESOURCES; i++)
        count += g_resources[i] != NULL;
    check(xp_notifier_uninstall() == XP_OK, "uninstall");
    check(listed_count() == count, "not every node is back on the list");
    check(memcmp(code, GAME(LINK), LINK_AND_UNLINK_BYTES) == 0, "the game's bytes were not restored");
    for (int i = 0; i < RESOURCES; i++)
        if (g_resources[i])
            destroy(g_resources[i]);
    check(!LIST_HEAD, "list not empty");
}

/* ---- Threads ---- */

static volatile LONG g_stop, g_delays;
static volatile LONG64 g_operations;

static void WINAPI enter_sometimes_late(CRITICAL_SECTION *lock)
{
    if (one_in(512)) {
        InterlockedIncrement(&g_delays);
        Sleep(random_below(4));
    }
    EnterCriticalSection(lock);
}

static DWORD WINAPI create_and_destroy(void *seed)
{
    Resource *resources[600] = {0};
    seed_random((uint32_t)(uintptr_t)seed);
    while (!g_stop) {
        Resource **resource = &resources[random_below(ARRAYSIZE(resources))];
        if (*resource) {
            destroy(*resource);
            *resource = NULL;
        } else {
            *resource = create_random();
        }
        InterlockedIncrement64(&g_operations);
    }
    for (size_t i = 0; i < ARRAYSIZE(resources); i++)
        if (resources[i])
            destroy(resources[i]);
    return 0;
}

static DWORD WINAPI walk_and_watch(void *unused)
{
    (void)unused;
    while (!g_stop) {
        EnterCriticalSection(LIST_LOCK);
        listed_count();
        LeaveCriticalSection(LIST_LOCK);
        xp_notifier_watch(WATCH_COUNT);
    }
    return 0;
}

static void test_threads(void)
{
    enum { THREADS = 6 };
    ENTER_CRITICAL_SECTION_IMPORT = enter_sometimes_late;
    uint64_t flips = get_stats().flips;
    check(install() == XP_OK, "install");
    HANDLE threads[THREADS];
    for (int i = 0; i < THREADS; i++)
        threads[i] = CreateThread(NULL, 0, i ? create_and_destroy : walk_and_watch, (void *)(uintptr_t)i, 0, NULL);
    int toggles = 0, installs = 0;
    for (double end = now_us() + 6e6; now_us() < end; toggles++) {
        check(xp_notifier_set_active(toggles % 2) == XP_OK, "toggle");
        if (toggles % 3 == 0) {
            check(xp_notifier_uninstall() == XP_OK && install() == XP_OK, "reinstall");
            installs++;
        }
        if (toggles % 5 == 0)
            Sleep(1);
        else
            for (uint32_t i = random_below(4000); i > 0; i--)
                _mm_pause();
    }
    check(xp_notifier_set_active(1) == XP_OK, "turn on");
    g_stop = 1;
    WaitForMultipleObjects(THREADS, threads, TRUE, INFINITE);
    watch_full_pass(0);
    NotifierStats stats = get_stats();
    check(!LIST_HEAD && !stats.skipped && !stats.stale && stats.flips == flips, "nodes left over");
    check(xp_notifier_uninstall() == XP_OK, "uninstall");
    printf("%lld operations on %d threads, %ld delayed before the lock, during %d toggles and %d installs\n",
           g_operations, THREADS - 1, g_delays, toggles, installs);
}

int main(int count, char **arguments)
{
    (void)count;
    set_up(arguments);
    LOAD(xp_notifier_install);
    LOAD(xp_notifier_uninstall);
    LOAD(xp_notifier_set_active);
    LOAD(xp_notifier_classify);
    LOAD(xp_notifier_watch);
    LOAD(xp_notifier_get_stats);
    seed_random(GetTickCount());
    g_entered = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_continue = CreateEventA(NULL, TRUE, FALSE, NULL);
    InitializeCriticalSection(LIST_LOCK);
    uint8_t code[LINK_AND_UNLINK_BYTES];
    memcpy(code, GAME(LINK), sizeof(code));

    test_calls_in_flight();
    test_against_model();
    test_watchdog();
    test_uninstall(code);
    test_threads();
    ExitProcess(0);
}
