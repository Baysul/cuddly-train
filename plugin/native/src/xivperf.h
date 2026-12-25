/* What xivperf_native.dll shares with its tests. The stats structs are mirrored in XIVPerf/Native.cs. */
#ifndef XIVPERF_H
#define XIVPERF_H

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define EXPORT __declspec(dllexport)
#define XP_VERSION 6

enum {
    XP_OK = 0,
    XP_ERR_ARGS = -1,
    XP_ERR_BYTES = -2, /* the game's code or data is not what the patch was written for */
    XP_ERR_NEAR = -4,  /* no free memory within 2 GB for a stub */
    XP_ERR_PROTECT = -5,
    XP_ERR_RACE = -6,    /* the bytes changed while patching */
    XP_ERR_STATE = -7,   /* already installed, not installed, or installed elsewhere */
    XP_ERR_GLOBALS = -8, /* Notifier.Link and Unlink use different globals */
    XP_ERR_MEMORY = -10,
    XP_ERR_CHAIN = -11, /* too many reloaded builds wrap the allocator */
    XP_ERR_CPU = -12,   /* no AVX */
};

typedef struct HavokStats {
    uint64_t fast;      /* calls answered from a table */
    uint64_t fallback;  /* calls that had no usable table */
    uint64_t propagate; /* calls with PROPAGATE, always the game's */
    uint64_t verified, mismatches;
    uint64_t tables, rebuilds, bytes, evictions;
    int32_t installed, verify, last_error, version;
} HavokStats;

typedef struct NotifierStats {
    uint64_t links_skipped, links_passed;
    uint64_t checked; /* by the watchdog */
    uint64_t flips;   /* skipped nodes that could work again */
    uint64_t stale;   /* skipped nodes no longer recognised */
    uint64_t last_flip_node;
    int32_t skipped; /* as of the watchdog's last full pass */
    int32_t listed_at_enable, idle_at_enable, working_at_enable, unrecognised_at_enable;
    int32_t installed, active, last_error, last_flip_kind, reserved;
} NotifierStats;

typedef struct AllocatorStats {
    uint64_t fast_allocs, fast_frees, fallback_allocs, fallback_frees;
    uint64_t central_hits, central_misses;
    uint64_t arena_full, corrupt;
    int64_t live_blocks, live_bytes;
    uint64_t committed_bytes;
    int32_t slabs_used, slabs_max;
    int32_t active_threads, exited_threads;
    int32_t installed, active, chain_depth, last_error;
} AllocatorStats;

typedef struct SortStats {
    uint64_t calls, records, passes, extra_copies, small, fallbacks, verified, mismatches;
    int32_t installed, verify, last_error, version;
} SortStats;

typedef struct BoneStats {
    uint64_t parts, bones, verified, mismatches; /* counted while verifying only */
    int32_t installed, verify, last_error, version;
} BoneStats;

typedef struct JobStats {
    uint64_t calls, tasks;
    uint64_t helpers;      /* workers that joined */
    uint64_t caller_tasks; /* tasks run by the calling thread */
    uint64_t fallbacks;
    int32_t installed, last_error, version;
    int32_t ticks_per_task;
} JobStats;

static inline void count_atomic(uint64_t *counter, uint64_t amount)
{
    __atomic_fetch_add(counter, amount, __ATOMIC_RELAXED);
}

#endif
