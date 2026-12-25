/* TaskManager.ExecuteJobList runs a list of tasks on the job pool. The game takes a global lock for every task, wakes
 * every worker and leaves the main thread waiting. This claims tasks with a counter, wakes only as many workers as the
 * work is worth, and lets the calling thread help. docs/research/engine-patches.md, "Job list". */
#include "game_structs.h"
#include "patch.h"

#include <intrin.h>

/* One call to ExecuteJobList. A worker that joins gets it as its Task. */
typedef struct Run {
    Task task;
    Task **tasks;
    uint32_t task_count;
    /* Under the queue lock: */
    uint32_t helper_limit, helpers_joined;
    bool closed;
    uint64_t generation; /* tells this run from an earlier one with a leftover entry */
    _Alignas(64) volatile LONG next_task;
    _Alignas(64) volatile LONG helpers_running;
} Run;

typedef void (*execute_fn)(TaskManager *manager, const float *delta_time, Task **tasks, uint32_t count);

static void do_nothing(Task *task);
static void help(Task *task);
static void (*const k_noop_vtable[])(Task *) = {do_nothing, do_nothing, do_nothing};
static void (*const k_run_vtable[])(Task *) = {do_nothing, help, do_nothing};

static SRWLOCK g_lock = SRWLOCK_INIT;
static Detour g_detour;
static execute_fn g_original;
static void (*g_wake_all)(Pool *pool);
static Queue *g_queue;
static JobStats g_stats;

static Task g_noop = {k_noop_vtable};
static Run g_run = {.task = {k_run_vtable}};
static volatile LONG g_busy; /* a second call at the same time takes the game's path */
static uint32_t g_ticks_per_task = 4000;

#define TICKS_PER_HELPER 50000u /* about 15 microseconds of work justify waking a worker */
#define SPINS 2000

static void do_nothing(Task *task)
{
    (void)task;
}

static Task *claim(void *object, const uint64_t *function, void **argument, int *left)
{
    Run *run = object;
    (void)argument;
    if (*function != run->generation || run->closed || run->helpers_joined >= run->helper_limit) {
        *left = 0;
        return &g_noop; /* NULL would tell the worker that the queue is empty */
    }
    run->helpers_joined++;
    InterlockedIncrement(&run->helpers_running);
    *left = (int)(run->helper_limit - run->helpers_joined);
    return &run->task;
}

static uint32_t run_tasks(Run *run)
{
    for (uint32_t done = 0;; done++) {
        uint32_t i = (uint32_t)InterlockedIncrement(&run->next_task) - 1;
        if (i >= run->task_count)
            return done;
        Task *task = run->tasks[i];
        task->vtable[1](task);
    }
}

static void help(Task *task)
{
    Run *run = (Run *)task;
    run_tasks(run);
    InterlockedDecrement(&run->helpers_running); /* last: the run may be reused from here on */
}

static void enqueue_run(float delta_time)
{
    QueueEntry *entry = &g_queue->entries[g_queue->write];
    entry->claim = claim;
    entry->object = &g_run;
    entry->function[0] = g_run.generation;
    entry->function[1] = 0;
    memset(entry->direct, 0, sizeof(entry->direct));
    entry->delta_time = delta_time;
    entry->context = NULL;
    entry->event = NULL;
    entry->use_context = 0;
    g_queue->write = (g_queue->write + 1) % QUEUE_ENTRIES;
}

static void start_run(Task **tasks, uint32_t count, uint32_t helper_limit, float delta_time)
{
    EnterCriticalSection(&g_queue->lock);
    g_run.tasks = tasks;
    g_run.task_count = count;
    g_run.helper_limit = helper_limit;
    g_run.helpers_joined = 0;
    g_run.closed = false;
    g_run.next_task = 0;
    g_run.generation++;
    enqueue_run(delta_time);
    LeaveCriticalSection(&g_queue->lock);
}

/* Lets no more helpers join, removes the entry if it is next in the queue, and waits for those that did join. */
static uint32_t finish_run(void)
{
    EnterCriticalSection(&g_queue->lock);
    g_run.closed = true;
    uint32_t joined = g_run.helpers_joined;
    if (joined < g_run.helper_limit && g_queue->read != g_queue->write) {
        const QueueEntry *next = &g_queue->entries[g_queue->read];
        if (next->object == &g_run && next->function[0] == g_run.generation)
            g_queue->read = (g_queue->read + 1) % QUEUE_ENTRIES;
    }
    LeaveCriticalSection(&g_queue->lock);
    for (int spins = 0; g_run.helpers_running != 0; spins++) {
        if (spins < SPINS)
            _mm_pause();
        else
            SwitchToThread();
    }
    return joined;
}

/* What the game's WakeAllThreads does, for some of the sleeping workers. */
static void wake_workers(Pool *pool, uint32_t count)
{
    uint32_t woken = 0;
    for (uint32_t i = 0; i < pool->worker_count && woken < count; i++) {
        Worker *worker = pool->workers[i];
        if (worker->skip || worker->pending != 0)
            continue;
        if (InterlockedIncrement(&worker->pending) == 1)
            SetEvent(worker->wake);
        woken++;
    }
    if (woken == 0)
        g_wake_all(pool);
}

static bool is_idle(const Pool *pool)
{
    if (g_queue->read != g_queue->write)
        return false;
    for (uint32_t i = 0; i < pool->worker_count; i++)
        if (pool->workers[i]->pending != 0)
            return false;
    return true;
}

/* The game's function also returns only when everything queued before has finished. */
static void wait_until_idle(const Pool *pool)
{
    for (int spins = 0; !is_idle(pool); spins++) {
        if (spins < SPINS)
            _mm_pause();
        else if (spins == SPINS)
            WaitForSingleObject(pool->idle, INFINITE);
        else
            Sleep(0);
    }
}

static uint32_t useful_helpers(uint32_t count, uint32_t worker_count)
{
    uint64_t useful = (uint64_t)count * g_ticks_per_task / TICKS_PER_HELPER;
    uint32_t most = min(count, worker_count);
    return (uint32_t)max(min(useful, most), 1);
}

static void update_ticks_per_task(uint64_t ticks, uint32_t tasks)
{
    if (tasks == 0)
        return;
    uint64_t measured = min(ticks / tasks, 40000000);
    g_ticks_per_task = (uint32_t)max((g_ticks_per_task * 7ull + measured) / 8, 1);
}

EXPORT void xp_execute_job_list(TaskManager *manager, const float *delta_time, Task **tasks, uint32_t count)
{
    if (count == 0)
        return;
    if (count > INT32_MAX || InterlockedCompareExchange(&g_busy, 1, 0) != 0) {
        count_atomic(&g_stats.fallbacks, 1);
        g_original(manager, delta_time, tasks, count);
        return;
    }
    Pool *pool = &manager->pool;
    uint32_t helpers = useful_helpers(count, pool->worker_count);
    ResetEvent(pool->idle);
    start_run(tasks, count, helpers, delta_time ? *delta_time : *manager->default_delta_time);
    wake_workers(pool, helpers);

    uint64_t start = __rdtsc();
    uint32_t caller_tasks = run_tasks(&g_run);
    update_ticks_per_task(__rdtsc() - start, caller_tasks);

    uint32_t joined = finish_run();
    wait_until_idle(pool);
    g_stats.calls++;
    g_stats.tasks += count;
    g_stats.helpers += joined;
    g_stats.caller_tasks += caller_tasks;
    InterlockedExchange(&g_busy, 0);
}

static const CodeCheck k_execute = {0xed14b56c63cb6c1e,
                                    0x1eb,
                                    {0x1b, 0x5f, 0x6f, 0x7f, 0x86, 0x8c, 0x92, 0x99, 0xa4, 0xcc, 0x127, 0x132, 0x138,
                                     0x141, 0x151, 0x160, 0x1a9, 0x1b6, 0x1d6}};
static const CodeCheck k_wake_all = {0xd62796b448f867a8, 0x66, {0x50}};

#define PATCH_AT 0x11 /* sub rsp,100h */
#define BODY_AT 0x18
/* From 0x09, after a test for count == 0: mov r11,rsp; mov [r11+20h],rsi; push rdi; sub rsp,100h */
static const uint8_t k_prologue[] = {0x4c, 0x8b, 0xdc, 0x49, 0x89, 0x73, 0x20, 0x57, 0x48, 0x81, 0xec, 0, 1, 0, 0};

static int install(uint8_t *function)
{
    if (!function)
        return XP_ERR_ARGS;
    int result = detour_begin(&g_detour, function + PATCH_AT);
    if (result != XP_OK)
        return result;
    if (!code_matches(function, &k_execute))
        return XP_ERR_BYTES;
    uint8_t *queue = target_of(function, 0x92), *wake_all = target_of(function, 0x141);
    uint8_t *queue_lock = queue + offsetof(Queue, lock);
    if (target_of(function, 0x99) != queue || target_of(function, 0x127) != queue || target_of(function, 0x132) != queue
        || target_of(function, 0x86) != queue_lock || target_of(function, 0xa4) != queue_lock
        || !code_matches(wake_all, &k_wake_all))
        return XP_ERR_BYTES;

    g_queue = (Queue *)queue;
    g_wake_all = (void *)wake_all;
    if (!g_detour.stub)
        g_original = make_trampoline(k_prologue, sizeof(k_prologue), function + BODY_AT);
    if (!g_original)
        return XP_ERR_MEMORY;
    static const uint8_t undo[] = {0x5f}; /* pop rdi */
    return detour_install(&g_detour, OPCODE_JUMP, undo, sizeof(undo), xp_execute_job_list);
}

EXPORT int xp_exec_install(void *execute_job_list)
{
    AcquireSRWLockExclusive(&g_lock);
    int result = g_stats.last_error = install(execute_job_list);
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

EXPORT int xp_exec_uninstall(void)
{
    AcquireSRWLockExclusive(&g_lock);
    int result = g_stats.last_error = detour_remove(&g_detour);
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

EXPORT void xp_exec_get_stats(JobStats *out)
{
    *out = g_stats;
    out->installed = g_detour.installed;
    out->version = XP_VERSION;
    out->ticks_per_task = (int32_t)g_ticks_per_task;
}
