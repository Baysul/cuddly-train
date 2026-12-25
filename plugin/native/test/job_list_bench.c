/* Times ExecuteJobList with three other busy threads: the game's own, then the replacement. */
#include "job_pool.h"

#define MAX_TASKS 4096
#define MAX_CALLS 400000
#define PAUSE_US 100.0 /* between calls */

static uint64_t g_ticks_per_task;
static volatile LONG g_done;

static double cpu_us(void)
{
    FILETIME created, ended;
    ULARGE_INTEGER kernel, user;
    GetProcessTimes(GetCurrentProcess(), &created, &ended, (FILETIME *)&kernel, (FILETIME *)&user);
    return (double)(kernel.QuadPart + user.QuadPart) / 10;
}

static void spin_us(double duration)
{
    for (double end = now_us() + duration; now_us() < end;)
        _mm_pause();
}

static double ticks_per_us(void)
{
    double start = now_us();
    uint64_t ticks = __rdtsc();
    Sleep(50);
    return (double)(__rdtsc() - ticks) / (now_us() - start);
}

static DWORD WINAPI keep_busy(void *unused)
{
    (void)unused;
    for (;;) {
        spin_us(700);
        Sleep(1);
    }
}

static void run_task(Task *task)
{
    (void)task;
    for (uint64_t end = __rdtsc() + g_ticks_per_task; __rdtsc() < end;)
        _mm_pause();
    InterlockedIncrement(&g_done);
}

static int compare_doubles(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void time_list(Task **tasks, uint32_t count, double task_us, double seconds)
{
    static double times[MAX_CALLS];
    int calls = 0;
    double sum = 0, cpu = cpu_us();
    for (double end = now_us() + seconds * 1e6; now_us() < end && calls < MAX_CALLS; calls++) {
        g_done = 0;
        double start = now_us();
        ((void (*)(void *, const float *, Task **, uint32_t))EXECUTE_JOB_LIST)(&g_manager, NULL, tasks, count);
        times[calls] = now_us() - start;
        sum += times[calls];
        check(g_done == (LONG)count, "a task was lost or repeated");
        spin_us(PAUSE_US);
    }
    cpu = (cpu_us() - cpu) / calls - PAUSE_US;
    qsort(times, calls, sizeof(double), compare_doubles);
    printf("  %4u tasks of %.0f us: mean %6.1f us, median %6.1f, 95%% %6.1f; CPU %6.0f us\n", count, task_us,
           sum / calls, times[calls / 2], times[calls * 95 / 100], cpu);
}

static void time_lists(const char *name, double seconds)
{
    static const struct {
        uint32_t tasks;
        double task_us;
    } cases[] = {{10, 2}, {50, 2}, {300, 1}, {600, 2}, {1000, 1}, {600, 5}};
    static void (*const vtable[])(Task *) = {NULL, run_task, NULL};
    static Task tasks[MAX_TASKS];
    static Task *pointers[MAX_TASKS];
    for (int i = 0; i < MAX_TASKS; i++) {
        tasks[i].vtable = vtable;
        pointers[i] = &tasks[i];
    }
    double ticks = ticks_per_us();
    puts(name);
    for (size_t i = 0; i < ARRAYSIZE(cases); i++) {
        g_ticks_per_task = (uint64_t)(cases[i].task_us * ticks);
        time_list(pointers, cases[i].tasks, cases[i].task_us, seconds);
    }
}

int main(int count, char **arguments)
{
    set_up(arguments);
    double seconds = count > 3 ? atof(arguments[3]) : 0.3;
    start_pool(14);
    for (int i = 0; i < 3; i++)
        CreateThread(NULL, 0, keep_busy, NULL, 0, NULL);
    time_lists("the game:", seconds);
    int (*xp_exec_install)(void *);
    LOAD(xp_exec_install);
    check(xp_exec_install(GAME(EXECUTE_JOB_LIST)) == XP_OK, "install");
    time_lists("the replacement:", seconds);
    ExitProcess(0);
}
