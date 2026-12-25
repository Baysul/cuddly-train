/* Twice a frame the game walks a list of every graphics resource and calls it, though nearly all return at once.
 * This keeps such idle nodes off that list. docs/research/engine-patches.md, "Notifier list". */
#include "game_structs.h"
#include "patch.h"

/* What decides whether a node's callbacks do anything. NotifierList.cs names them in this order. */
typedef enum { UNRECOGNISED, ALWAYS_IDLE, BUFFER, INDEX_BUFFER, TEXTURE, CONSTANT_BUFFER } NodeKind;

/* The BeginFrame and EndFrame callbacks. Each returns at once if node_idle() holds for its kind. */
static const struct {
    NodeKind kind;
    CodeCheck code;
} k_callbacks[] = {
    {BUFFER, {0x2c58d92ea652a7e4, 0x80, {0x08, 0x4c}}}, /* shader-resource buffer */
    {BUFFER, {0xb4a507461508f926, 0x4b, {0x08, 0x29}}},
    {BUFFER, {0x8131ef41c23d35b4, 0x80, {0x08, 0x4c}}}, /* vertex buffer */
    {BUFFER, {0xa3785e18544a48e6, 0x4b, {0x08, 0x29}}},
    {INDEX_BUFFER, {0x832b853d32dd3787, 0x88, {0x08, 0x54}}},
    {INDEX_BUFFER, {0x3249ea8dddb9b8b5, 0x50, {0x08, 0x2e}}},
    {TEXTURE, {0xa13d968333bc67bf, 0x108, {0x63, 0x78}}},
    {TEXTURE, {0x0e1821048ee1a50e, 0x21f, {0x86, 0x8c, 0xfa, 0x14a, 0x18c, 0x1cb}}},
    {CONSTANT_BUFFER, {0xbaac094541436ada, 0xa4, {0x0c, 0x30, 0x79}}}, /* EndFrame only */
};

static const CodeCheck k_link = {0xef9f4d5d2b0ad963, 0x57, {0x0c, 0x12, 0x19, 0x2b, 0x40, 0x47, 0x53}};
static const CodeCheck k_unlink = {0x38372d95b02a9709, 0x75, {0x0c, 0x12, 0x33, 0x3c, 0x45, 0x65, 0x71}};

static SRWLOCK g_api_lock = SRWLOCK_INIT; /* taken before g_list_lock */
static Detour g_detour;
static NotifierStats g_stats;
static uint8_t *g_text_start, *g_text_end;
static uint8_t *g_image_start, *g_image_end;

/* The game's lock and list head. The lock guards everything below as well. */
static CRITICAL_SECTION *g_list_lock;
static Node **g_head;

static bool g_active;
static struct {
    void **vtable;
    NodeKind kind;
} g_known_vtables[256];
static int g_known_vtable_count;

/* Skipped nodes form a second list behind g_skipped. With it as their newest entry, every skipped node has a `next`,
 * and the game's own Unlink then removes one without touching the game's list head. */
static Node g_skipped;
static Node g_watch_position; /* in the same list, just before the next node to check */
static int g_seen_this_pass;

static void insert_behind(Node *newer, Node *node)
{
    node->next = newer;
    node->previous = newer->previous;
    if (newer->previous)
        newer->previous->next = node;
    newer->previous = node;
}

/* Notifier.Link */
static void list_link(Node *node)
{
    Node *head = *g_head;
    if (head)
        head->next = node;
    node->previous = head;
    node->next = NULL;
    *g_head = node;
}

/* Notifier.Unlink */
static void list_unlink(Node *node)
{
    Node *next = node->next, *previous = node->previous;
    if (next)
        next->previous = previous;
    else if (previous || *g_head == node)
        *g_head = previous;
    if (previous)
        previous->next = next;
    node->next = NULL;
    node->previous = NULL;
}

static bool is_linked(const Node *node)
{
    return node->next || node->previous || *g_head == node;
}

static NodeKind kind_of_callback(const uint8_t *function)
{
    if (function < g_text_start || function > g_text_end - 3)
        return UNRECOGNISED;
    bool returns_at_once = function[0] == 0xc3 || (function[0] == 0xc2 && function[1] == 0 && function[2] == 0);
    if (returns_at_once)
        return ALWAYS_IDLE;
    for (size_t i = 0; i < ARRAYSIZE(k_callbacks); i++) {
        const CodeCheck *code = &k_callbacks[i].code;
        if (code->length <= g_text_end - function && code_matches(function, code))
            return k_callbacks[i].kind;
    }
    return UNRECOGNISED;
}

static NodeKind kind_of_vtable(void **vtable)
{
    for (int i = 0; i < g_known_vtable_count; i++)
        if (g_known_vtables[i].vtable == vtable)
            return g_known_vtables[i].kind;
    if (g_known_vtable_count == ARRAYSIZE(g_known_vtables))
        return UNRECOGNISED;

    NodeKind begin = kind_of_callback(vtable[1]), end = kind_of_callback(vtable[2]);
    bool agree = begin == end || (begin == ALWAYS_IDLE && end == CONSTANT_BUFFER);
    NodeKind kind = agree ? end : UNRECOGNISED;
    g_known_vtables[g_known_vtable_count].vtable = vtable;
    g_known_vtables[g_known_vtable_count++].kind = kind;
    return kind;
}

static bool has_game_vtable(const Node *node)
{
    uint8_t *vtable = (uint8_t *)node->vtable;
    return (uintptr_t)vtable % 8 == 0 && vtable >= g_image_start && vtable <= g_image_end - 3 * sizeof(void *);
}

static NodeKind kind_of(const Node *node)
{
    return has_game_vtable(node) ? kind_of_vtable(node->vtable) : UNRECOGNISED;
}

static uint32_t flags_at(const Node *node, int offset)
{
    return *(const uint32_t *)((const uint8_t *)node + offset);
}

/* The conditions under which the callbacks return at once. They depend on flags set when the resource is created. */
static bool node_idle(const Node *node, NodeKind kind)
{
    uint32_t flags;
    switch (kind) {
    case ALWAYS_IDLE:
        return true;
    case BUFFER:
        return (flags_at(node, 0x1c) & 0x11) == 0;
    case INDEX_BUFFER:
        flags = flags_at(node, 0x20);
        return (flags & 0x11) == 0 || (flags & 0x40) != 0;
    case TEXTURE:
        flags = flags_at(node, 0x3c);
        return (flags & 0x100010) != 0x100010 && (flags & 0x2000) == 0;
    case CONSTANT_BUFFER:
        return (flags_at(node, -0x14) & 0x4000) == 0;
    default:
        return false;
    }
}

EXPORT void xp_notifier_link(Node *node)
{
    EnterCriticalSection(g_list_lock);
    if (g_active && !is_linked(node) && node_idle(node, kind_of(node))) {
        insert_behind(&g_skipped, node);
        g_stats.links_skipped++;
    } else {
        list_link(node);
        g_stats.links_passed++;
    }
    LeaveCriticalSection(g_list_lock);
}

static void enable_locked(void)
{
    g_active = true;
    g_known_vtable_count = 0; /* a callback may have been hooked since */
    int listed = 0, idle = 0, unrecognised = 0;
    for (Node *node = *g_head, *previous; node; node = previous) {
        previous = node->previous;
        listed++;
        NodeKind kind = kind_of(node);
        if (kind == UNRECOGNISED) {
            unrecognised++;
        } else if (node_idle(node, kind)) {
            list_unlink(node);
            insert_behind(&g_skipped, node);
            idle++;
        }
    }
    insert_behind(&g_skipped, &g_watch_position);
    g_seen_this_pass = 0;
    g_stats.listed_at_enable = listed;
    g_stats.idle_at_enable = g_stats.skipped = idle;
    g_stats.unrecognised_at_enable = unrecognised;
    g_stats.working_at_enable = listed - idle - unrecognised;
}

static void disable_locked(void)
{
    g_active = false;
    for (Node *node; (node = g_skipped.previous) != NULL;) {
        list_unlink(node);
        if (node == &g_watch_position)
            continue;
        if (has_game_vtable(node))
            list_link(node);
        else
            g_stats.stale++;
    }
    g_stats.skipped = 0;
}

static void set_active(bool active)
{
    EnterCriticalSection(g_list_lock);
    if (active && !g_active)
        enable_locked();
    else if (!active && g_active)
        disable_locked();
    LeaveCriticalSection(g_list_lock);
    g_stats.active = active;
}

/* Puts a skipped node back on the game's list if its callbacks could do work again. */
static void check_skipped_node(Node *node)
{
    g_stats.checked++;
    NodeKind kind = kind_of(node);
    if (node_idle(node, kind)) {
        g_seen_this_pass++;
        return;
    }
    list_unlink(node);
    if (kind == UNRECOGNISED) {
        g_stats.stale++;
        return;
    }
    list_link(node);
    g_stats.flips++;
    g_stats.last_flip_node = (uintptr_t)node;
    g_stats.last_flip_kind = kind;
}

static void watch_locked(int count)
{
    Node *node = g_watch_position.previous;
    for (Node *previous; node && count > 0; node = previous, count--) {
        previous = node->previous;
        check_skipped_node(node);
    }
    list_unlink(&g_watch_position);
    if (node) {
        insert_behind(node->next, &g_watch_position);
    } else {
        insert_behind(&g_skipped, &g_watch_position);
        g_stats.skipped = g_seen_this_pass;
        g_seen_this_pass = 0;
    }
}

static int install(uint8_t *link, uint8_t *unlink)
{
    if (link < g_text_start || link + k_link.length > g_text_end || unlink < g_text_start
        || unlink + k_unlink.length > g_text_end)
        return XP_ERR_ARGS;
    int result = detour_begin(&g_detour, link + 9); /* lea rcx,[lock] */
    if (result != XP_OK)
        return result;
    if (!code_matches(link, &k_link) || !code_matches(unlink, &k_unlink))
        return XP_ERR_BYTES;

    uint8_t *lock = target_of(link, 0x0c), *head = target_of(link, 0x19);
    bool same_lock =
        target_of(link, 0x40) == lock && target_of(unlink, 0x0c) == lock && target_of(unlink, 0x65) == lock;
    bool same_head = target_of(link, 0x2b) == head && target_of(link, 0x47) == head && target_of(unlink, 0x33) == head
                     && target_of(unlink, 0x3c) == head && target_of(unlink, 0x45) == head;
    bool in_image = lock >= g_image_start && lock < g_image_end && head >= g_image_start && head < g_image_end;
    if (!same_lock || !same_head || !in_image)
        return XP_ERR_GLOBALS;
    g_list_lock = (CRITICAL_SECTION *)lock;
    g_head = (Node **)head;

    static const uint8_t undo[] = {0x48, 0x83, 0xc4, 0x20, 0x5b}; /* add rsp,20h; pop rbx */
    return detour_install(&g_detour, OPCODE_JUMP, undo, sizeof(undo), xp_notifier_link);
}

EXPORT int xp_notifier_install(void *link, void *unlink, void *text_start, void *text_end, void *image_start,
                               void *image_end)
{
    int result = XP_OK;
    AcquireSRWLockExclusive(&g_api_lock);
    if (!g_detour.installed) { /* else xp_notifier_uninstall could not remove it, only make it inactive */
        g_text_start = text_start;
        g_text_end = text_end;
        g_image_start = image_start;
        g_image_end = image_end;
        result = install(link, unlink);
    }
    g_stats.last_error = result;
    ReleaseSRWLockExclusive(&g_api_lock);
    return result;
}

EXPORT int xp_notifier_set_active(int on)
{
    int result = XP_OK;
    AcquireSRWLockExclusive(&g_api_lock);
    if (g_detour.installed)
        set_active(on);
    else if (on)
        result = XP_ERR_STATE;
    g_stats.last_error = result;
    ReleaseSRWLockExclusive(&g_api_lock);
    return result;
}

EXPORT int xp_notifier_uninstall(void)
{
    AcquireSRWLockExclusive(&g_api_lock);
    if (g_detour.installed)
        set_active(false);
    int result = g_stats.last_error = detour_remove(&g_detour);
    ReleaseSRWLockExclusive(&g_api_lock);
    return result;
}

/* Once per frame: re-checks up to `count` skipped nodes, in case something changed their flags. */
EXPORT void xp_notifier_watch(int count)
{
    AcquireSRWLockExclusive(&g_api_lock);
    if (g_detour.installed) {
        EnterCriticalSection(g_list_lock);
        if (g_active)
            watch_locked(count);
        LeaveCriticalSection(g_list_lock);
    }
    ReleaseSRWLockExclusive(&g_api_lock);
}

/* For tests: twice the node's kind, plus 1 if it is idle. */
EXPORT int xp_notifier_classify(Node *node)
{
    int result = -1;
    AcquireSRWLockExclusive(&g_api_lock);
    if (g_detour.installed) {
        EnterCriticalSection(g_list_lock);
        NodeKind kind = kind_of(node);
        result = 2 * kind + node_idle(node, kind);
        LeaveCriticalSection(g_list_lock);
    }
    ReleaseSRWLockExclusive(&g_api_lock);
    return result;
}

EXPORT void xp_notifier_get_stats(NotifierStats *out)
{
    *out = g_stats;
    out->installed = g_detour.installed;
}
