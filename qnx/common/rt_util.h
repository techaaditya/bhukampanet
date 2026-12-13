/*
 * rt_util.h - cross-platform real-time helpers for BhukampaNet.
 *
 * On QNX Neutrino 8.0 these use ClockCycles(), slog2 and the native
 * scheduler. On a POSIX host they fall back to CLOCK_MONOTONIC, stderr and
 * plain sched_setscheduler(), purely so unit tests and the host simulation
 * run on a developer machine. Every evidence file must record which runtime
 * produced it: see rt_runtime_name().
 */
#ifndef BHUKAMPA_RT_UTIL_H
#define BHUKAMPA_RT_UTIL_H

#include <stdint.h>

#include "bhukampa_proto.h"
#include "bhukampa_shm.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RT_LOG_INFO  0
#define RT_LOG_WARN  1
#define RT_LOG_ERROR 2

/* Honest runtime stamp for evidence logs: "qnx8-qemu" or "host-posix-sim". */
const char *rt_runtime_name(void);

/*
 * High-resolution timestamp in nanoseconds. On QNX derived from
 * ClockCycles() / cycles_per_sec; on host CLOCK_MONOTONIC. Valid only for
 * differences between two calls within one boot.
 */
uint64_t rt_now_ns(void);

/* CLOCK_MONOTONIC nanoseconds on every platform (used for absolute timers). */
uint64_t rt_mono_ns(void);

/* SCHED_FIFO at `prio` for the calling process. 0 on success, -1 on failure. */
int rt_set_fifo_priority(int prio);

/* mlockall(MCL_CURRENT | MCL_FUTURE). 0 on success, -1 on failure. */
int rt_lock_memory(void);

/* printf-style log: slog2c on QNX, stderr on host. Never use on the RT path. */
void rt_log(int level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/*
 * Map the shared-memory vault. With create != 0 the object is created and
 * initialised if missing or corrupt; an existing valid vault is ADOPTED
 * untouched so latches survive a restart (*adopted set to 1). Returns NULL on
 * failure (errno set).
 */
bhukampa_shm_t *rt_shm_map(int create, int *adopted);

/*
 * Map the vault READ-ONLY (O_RDONLY / PROT_READ) for network-facing readers
 * such as bridged: a bug or exploit there cannot corrupt the latches or the
 * ledger. Returns NULL (errno set) if the vault does not exist or is invalid.
 */
bhukampa_shm_t *rt_shm_map_ro(void);

/* Remove the vault name (host tests / clean restart only). */
void rt_shm_unlink(void);

/* O(1) latency record: counters, histogram bucket, exact window ring. */
void rt_record_latency_us(bhukampa_latency_stats_t *s, uint32_t us);

/* Exact p50/p99 over the retained window. Not for the RT path (sorts). */
void rt_latency_percentiles(const bhukampa_latency_stats_t *s,
                            uint32_t *p50_us, uint32_t *p99_us);

/* Exact nearest-rank percentile (1..100) over the retained window; 0 if empty. */
uint32_t rt_latency_percentile_us(const bhukampa_latency_stats_t *s, unsigned pct);

/* Upper bound (exclusive, us) of histogram bucket i; 0 for the open last bucket. */
uint32_t rt_latency_bucket_edge_us(int i);

/* Convert a ClockCycles-derived ns delta to whole microseconds (rounded). */
static inline uint32_t rt_ns_to_us(uint64_t ns)
{
    uint64_t us = (ns + 500u) / 1000u;
    return us > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)us;
}

#ifdef __cplusplus
}
#endif

#endif /* BHUKAMPA_RT_UTIL_H */
