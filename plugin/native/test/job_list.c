/* The job list replacement in the game's own pool: every task runs once, everything queued before has finished on
 * return, also while the patch goes in and out. */
#include "job_pool.h"

#define MAX_TASKS 4096
#define SYSTEMS 6

typedef struct TestTask {
    Task task;
    volatile LONG runs;
    uint32_t pauses;
} TestTask;

static int (*xp_exec_install)(void *);
static int (*xp_exec_uninstall)(void);
static void (*xp_exec_get_stats)(JobStats *);

static TestTask g_tasks[MAX_TASKS + 1];
static Task *g_task_pointers[MAX_TASKS + 1];
static JobSystem *g_systems[SYSTEMS];
static volatile LONG g_items_done;
static uint32_t g_item_pauses;
static volatile LONG g_stop;
static long g_installs;

static int install(void)
{
    return xp_exec_install(GAME(EXECUTE_JOB_LIST));
}

static void pause(uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        _mm_pause();
}

static void run_task(Task *task)
{
    TestTask *test = (TestTask *)task;
    pause(test->pauses);
    InterlockedIncrement(&test->runs);
}

static void wrong_slot(Task *task)
{
    (void)task;
    die("wrong vtable slot called");
}

static void run_item(void *object, void *item)
{
    (void)object;
    (void)item;
    pause(g_item_pauses);
    InterlockedIncrement(&g_items_done);
}

static uint32_t prepare_tasks(void)
{
    uint32_t count = 1 + random_below(one_in(10) ? MAX_TASKS : 200);
    uint32_t pauses = random_below(one_in(4) ? 200 : 8);
    for (uint32_t i = 0; i < count; i++) {
        g_tasks[i].runs = 0;
        g_tasks[i].pauses = one_in(16) ? pauses * 4 : pauses;
    }
    g_tasks[count].runs = 0;
    return count;
}

static void run_random_lists(void)
{
    g_items_done = 0;
    g_item_pauses = random_below(60);
    LONG items = 0;
    int earlier_lists = (int)random_below(SYSTEMS + 1);
    for (int i = 0; i < earlier_lists; i++) {
        uint32_t count = 1 + random_below(60);
        schedule_items(g_systems[i], count);
        items += (LONG)count;
    }
    uint32_t count = prepare_tasks();
    const float *delta_time = one_in(2) ? &g_delta_time : NULL;
    ((void (*)(void *, const float *, Task **, uint32_t))EXECUTE_JOB_LIST)(&g_manager, delta_time, g_task_pointers,
                                                                           count);

    check(g_items_done == items, "an earlier list was still running");
    for (uint32_t i = 0; i < count; i++)
        check(g_tasks[i].runs == 1, "a task did not run exactly once");
    check(g_tasks[count].runs == 0, "ran past the end");
    for (int i = 0; i < earlier_lists; i++)
        wait_for_items(g_systems[i]);
    check(!any_worker_pending() && WaitForSingleObject(g_manager.pool.idle, 0) == WAIT_OBJECT_0,
          "the pool is not idle");
}

static long run_for(double seconds)
{
    long calls = 0;
    for (double end = now_us() + seconds * 1e6; now_us() < end; calls++)
        run_random_lists();
    return calls;
}

static DWORD WINAPI install_repeatedly(void *unused)
{
    (void)unused;
    for (; !g_stop; g_installs++) {
        check(install() == XP_OK, "install during calls");
        pause(random_below(3000));
        check(xp_exec_uninstall() == XP_OK, "uninstall during calls");
        pause(random_below(3000));
        if (g_installs % 64 == 0)
            Sleep(0);
    }
    return 0;
}

static void test_install(const uint8_t *code, size_t size)
{
    check(xp_exec_install(GAME(EXECUTE_JOB_LIST + 8)) != XP_OK, "wrong address accepted");
    CHECK_REFUSES_CHANGE(EXECUTE_JOB_LIST + 0x100, install());
    check(install() == XP_OK, "install");
    check(install() == XP_ERR_STATE, "installed twice");
    check(xp_exec_uninstall() == XP_OK, "uninstall");
    check(memcmp(code, GAME(EXECUTE_JOB_LIST), size) == 0, "the game's bytes were not restored");
}

int main(int count, char **arguments)
{
    (void)count;
    set_up(arguments);
    LOAD(xp_exec_install);
    LOAD(xp_exec_uninstall);
    LOAD(xp_exec_get_stats);
    seed_random(GetTickCount());
    start_pool(14);
    static void (*const vtable[])(Task *) = {wrong_slot, run_task, wrong_slot};
    for (int i = 0; i <= MAX_TASKS; i++) {
        g_tasks[i].task.vtable = vtable;
        g_task_pointers[i] = &g_tasks[i].task;
    }
    for (int i = 0; i < SYSTEMS; i++)
        g_systems[i] = create_job_system(14, run_item);
    uint8_t code[32];
    memcpy(code, GAME(EXECUTE_JOB_LIST), sizeof(code));

    test_install(code, sizeof(code));
    check(install() == XP_OK, "reinstall");
    long patched = run_for(5);
    JobStats stats;
    xp_exec_get_stats(&stats);
    check(stats.calls == (uint64_t)patched && stats.fallbacks == 0, "calls that did not use the replacement");
    printf("%ld calls: every task ran once; %.1f helpers per call\n", patched, (double)stats.helpers / patched);

    check(xp_exec_uninstall() == XP_OK, "uninstall");
    HANDLE installer = CreateThread(NULL, 0, install_repeatedly, NULL, 0, NULL);
    long mixed = run_for(5);
    g_stop = 1;
    WaitForSingleObject(installer, INFINITE);
    check(memcmp(code, GAME(EXECUTE_JOB_LIST), sizeof(code)) == 0, "the game's bytes were not restored");
    printf("%ld calls during %ld installs and uninstalls: every task ran once\n", mixed, g_installs);
    ExitProcess(0);
}
