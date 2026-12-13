/*
 * bhukampa_shm.h - BhukampaNet shared-memory vault (/bhukampa_shm).
 *
 * The vault is created with shm_open()+mmap() and outlives any single
 * process, so alert latches and the hash-chained ledger survive a
 * `slay -9` of the daemon that wrote them. A restarted daemon finds a valid
 * magic/version and resumes from the latched state instead of re-initialising.
 *
 * Concurrency model: every section has exactly one writer process and its own
 * seqlock counter (even = stable, odd = writer active). Readers never block
 * writers and never take a lock; they copy the section and retry if the
 * counter moved. The top-level `generation` counter is bumped on any change
 * so pollers (bridged, seismorm) can cheaply detect "nothing new".
 *
 *   section   writer      reader(s)
 *   alert     quorumd     seismorm, bridged, supervisord
 *   mesh      detectd     quorumd, seismorm, bridged
 *   control   seismorm    sensord, detectd, quorumd, stormd
 *   stats     quorumd     seismorm, bridged   (detection-to-quorum latency)
 *   dstats    detectd     seismorm, bridged   (sample-to-detect latency)
 *   ledger    quorumd     seismorm, bridged
 *   ipc       each server publishes only its own slot (single atomic word)
 *
 * supervisor_restarts / last_restart_ms inside `stats` are written only by
 * supervisord with single aligned 32-bit stores and are NOT covered by the
 * stats seqlock (plain word stores are atomic on x86_64 and aarch64).
 */
#ifndef BHUKAMPA_SHM_H
#define BHUKAMPA_SHM_H

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "bhukampa_proto.h"

#define BHUKAMPA_SHM_NAME        "/bhukampa_shm"
#define BHUKAMPA_SHM_MAGIC       0x4248554Bu /* "KUHB" little-endian */
#define BHUKAMPA_SHM_VERSION     4u /* v4: supervisor request/flags (v3: recovery mailbox) */

#define BHUKAMPA_RING_SAMPLES    128
#define BHUKAMPA_LEDGER_ENTRIES  128
#define BHUKAMPA_SUMMARY_LEN     96
#define BHUKAMPA_HASH_HEX_LEN    65  /* 64 hex digits + NUL */

typedef _Atomic uint64_t bhukampa_seq_t;

/* ------------------------------------------------------------- seqlock API */

/* Writer: bracket every update of one section. Single writer per section. */
static inline void shm_write_begin(bhukampa_seq_t *seq)
{
    uint64_t s = atomic_load_explicit(seq, memory_order_relaxed);
    atomic_store_explicit(seq, s + 1, memory_order_relaxed); /* odd */
    atomic_thread_fence(memory_order_release);
}

static inline void shm_write_end(bhukampa_seq_t *seq)
{
    uint64_t s = atomic_load_explicit(seq, memory_order_relaxed);
    atomic_store_explicit(seq, s + 1, memory_order_release); /* even */
}

/*
 * Reader: returns a stable (even) sequence value to compare against. If the
 * counter stays odd far longer than any live writer holds it (the writer was
 * killed mid-update and has not been respawned yet), give up after a bounded
 * spin and return the odd value: the snapshot is then possibly stale or torn,
 * but a reader can never hang on a dead writer.
 */
#define BHUKAMPA_SEQ_SPIN_LIMIT 2000000u

static inline uint64_t shm_read_begin(const bhukampa_seq_t *seq)
{
    uint64_t s;
    uint32_t spins = 0;
    do {
        s = atomic_load_explicit(seq, memory_order_acquire);
    } while ((s & 1u) && ++spins < BHUKAMPA_SEQ_SPIN_LIMIT);
    return s;
}

/*
 * Writer start-up: a predecessor killed inside shm_write_begin()/end() leaves
 * the counter odd. Each section has exactly one writer, so the new owner makes
 * it even again before its first write. Returns 1 if a repair was needed.
 */
static inline int shm_repair_seq(bhukampa_seq_t *seq)
{
    uint64_t s = atomic_load_explicit(seq, memory_order_acquire);
    if (s & 1u) {
        atomic_store_explicit(seq, s + 1, memory_order_release);
        return 1;
    }
    return 0;
}

/* Reader: non-zero if the section changed while it was being copied. */
static inline int shm_read_retry(const bhukampa_seq_t *seq, uint64_t begin)
{
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(seq, memory_order_relaxed) != begin;
}

/* Copy `n` bytes of a seqlock-protected section into `dst`, retrying. */
static inline void shm_snapshot(void *dst, const void *src, size_t n,
                                const bhukampa_seq_t *seq)
{
    uint64_t s;
    do {
        s = shm_read_begin(seq);
        memcpy(dst, src, n);
    } while (shm_read_retry(seq, s));
}

/* ------------------------------------------------------------ alert section */
typedef struct {
    bhukampa_seq_t seq;
    uint32_t tier;                 /* bhukampa_tier_t */
    uint32_t quorum_count;         /* causally consistent triggered stations */
    uint32_t latched;              /* 1 once a tier>=2 alert is latched */
    uint32_t alert_id;             /* increments per newly latched alert */
    uint32_t dispatch_count;       /* relay trips; must equal alert_id count */
    uint32_t scenario;             /* active bhukampa_scenario_t */
    uint32_t false_alarm_rejections;
    uint32_t reserved0;
    double   triangulated_lat;
    double   triangulated_lon;
    double   origin_time_s;        /* estimated t0 in scenario time */
    float    est_mw;
    float    epicenter_err_km;     /* grid residual proxy, informational */
    float    facility_eta_s[BHUKAMPA_NUM_FACILITIES]; /* S-wave countdown */
    uint32_t reserved1;
    uint64_t last_update_ns;
    /* Event record so a respawned quorumd rebuilds the identical state. */
    uint32_t event_mask;           /* stations with an accepted onset */
    uint32_t pd_mask;              /* stations with a valid Pd / tau_c */
    double   station_trig_s[BHUKAMPA_NUM_STATIONS];
    float    station_pd_cm[BHUKAMPA_NUM_STATIONS];
    float    station_tau_c_s[BHUKAMPA_NUM_STATIONS];
    float    station_peak_g[BHUKAMPA_NUM_STATIONS];
    uint32_t confirmed_n;
    uint32_t reserved2;
} bhukampa_alert_state_t;

/* ------------------------------------------------------------- mesh section */
typedef struct {
    float    accel_g;              /* latest raw sample */
    float    filtered_g;           /* latest bandpassed sample */
    float    sta_lta_ratio;
    float    peak_g;               /* peak |filtered| since trigger onset */
    float    pd_cm;
    float    tau_c_s;
    uint32_t triggered;            /* 1 while the station is in trigger */
    uint32_t reserved;
    double   trigger_time_s;       /* scenario time of last trigger onset */
    uint64_t last_heartbeat_ns;
    uint64_t ring_count;           /* total samples ever pushed */
    float    ring_g[BHUKAMPA_RING_SAMPLES]; /* raw samples for the UI */
} bhukampa_station_state_t;

typedef struct {
    bhukampa_seq_t seq;
    double   scenario_time_s;      /* time of the newest sample */
    uint32_t frame_idx;
    uint32_t reserved;
    bhukampa_station_state_t stations[BHUKAMPA_NUM_STATIONS];
} bhukampa_mesh_t;

/* ---------------------------------------------------------- control section */
typedef struct {
    bhukampa_seq_t seq;
    uint32_t scenario;             /* requested bhukampa_scenario_t */
    uint32_t reset_generation;     /* bumped by DCMD_BHUKAMPA_RESET */
    uint32_t scenario_generation;  /* bumped by DCMD_BHUKAMPA_SCENARIO */
    uint32_t fault;                /* BHUKAMPA_FAULT_* */
    uint32_t fault_generation;
    uint32_t reserved;
} bhukampa_control_t;

/* ------------------------------------------------------------ stats section */
typedef struct {
    bhukampa_seq_t seq;
    bhukampa_latency_stats_t v;
} bhukampa_stats_block_t;

/* -------------------------------------------------------------- ipc section */
/*
 * Rendezvous for QNX message passing. Servers create their channel with
 * ChannelCreate(_NTO_CHF_FIXED_PRIORITY | ...) (name_attach() cannot set that
 * flag) and publish (pid, chid) here; clients ConnectAttach() to it and, on
 * EBADF/ESRCH after a restart, simply re-read the slot. Each slot is one
 * atomic word: (uint32 pid << 32) | uint32 chid; 0 = not published.
 */
#define BHUKAMPA_IPC_SLOT_DETECTD 0
#define BHUKAMPA_IPC_SLOT_QUORUMD 1
#define BHUKAMPA_IPC_SLOTS        2

typedef struct {
    _Atomic uint64_t slot[BHUKAMPA_IPC_SLOTS];
} bhukampa_ipc_t;

/* ----------------------------------------------------------- ledger section */
typedef struct {
    uint64_t seq_no;               /* 0-based, strictly increasing */
    uint64_t ts_ns;
    uint32_t event_code;           /* bhukampa_event_code_t */
    uint32_t reserved;
    char     summary[BHUKAMPA_SUMMARY_LEN];
    char     prev_hash[BHUKAMPA_HASH_HEX_LEN];
    char     hash[BHUKAMPA_HASH_HEX_LEN];
    uint8_t  pad[6];
} bhukampa_ledger_entry_t;

_Static_assert(sizeof(bhukampa_ledger_entry_t) == 256,
               "ledger entry must be exactly 256 bytes");

typedef struct {
    bhukampa_seq_t seq;
    uint64_t next_seq_no;          /* seq_no the next append will receive */
    uint32_t count;                /* valid entries, <= BHUKAMPA_LEDGER_ENTRIES */
    uint32_t reserved;
    bhukampa_ledger_entry_t entries[BHUKAMPA_LEDGER_ENTRIES];
} bhukampa_ledger_ring_t;

/* --------------------------------------------------------- recovery mailbox */
/*
 * The ledger has exactly one writer (quorumd). supervisord therefore does not
 * touch it: it posts a record here after every respawn and quorumd, which
 * drains the mailbox on every loop (and at startup, so a respawn of quorumd
 * itself is not lost), appends the hash-chained EVT_PROCESS_RECOVERY entry.
 * Single producer / single consumer; head and tail only ever increase.
 */
#define BHUKAMPA_RECOVERY_SLOTS 16

typedef struct {
    char     name[16];             /* worker binary name, e.g. "detectd" */
    uint32_t restart_no;           /* total restarts including this one */
    uint32_t new_pid;
    int32_t  term_signal;          /* >0: killed by signal; 0: exited */
    int32_t  exit_code;            /* valid when term_signal == 0 */
    uint32_t spawn_us;             /* death noticed -> posix_spawn() returned */
    uint32_t ready_us;             /* death noticed -> service published, 0 if n/a */
} bhukampa_recovery_entry_t;

/*
 * Requests that need the supervisor's privileges (signal / spawn). A hardened,
 * network-facing bridged can do neither, so a request travels
 * bridged -> devctl -> seismorm -> this word + SIGUSR1 -> supervisord, which is
 * the only process allowed to kill or start workers.
 */
#define BHUKAMPA_REQ_NONE            0u
#define BHUKAMPA_REQ_KILL_DETECTD    1u
#define BHUKAMPA_REQ_KILL_QUORUMD    2u
#define BHUKAMPA_REQ_STORM_PROTECTED 3u
#define BHUKAMPA_REQ_STORM_UNPROTECTED 4u
#define BHUKAMPA_REQ_STORM_OFF       5u

/* Supervisor state bits, maintained by supervisord. */
#define BHUKAMPA_SUP_BEST_EFFORT     0x1u
#define BHUKAMPA_SUP_STORM_ACTIVE    0x2u
#define BHUKAMPA_SUP_STORM_UNPROT    0x4u   /* the running storm is the unprotected (equal-priority) kind */

typedef struct {
    _Atomic uint32_t head;         /* producer: next slot to fill */
    _Atomic uint32_t tail;         /* consumer: next slot to read */
    _Atomic uint32_t dropped;      /* producer: records lost to a full ring */
    _Atomic uint32_t request;      /* BHUKAMPA_REQ_*: seismorm -> supervisord */
    _Atomic uint32_t supervisor_pid; /* published by supervisord, 0 when gone */
    _Atomic uint32_t flags;        /* BHUKAMPA_SUP_* */
    uint32_t reserved[2];
    bhukampa_recovery_entry_t e[BHUKAMPA_RECOVERY_SLOTS];
} bhukampa_recovery_t;

/* Returns 0 if posted, -1 if the ring was full (counted in `dropped`). */
static inline int shm_recovery_post(bhukampa_recovery_t *r, const bhukampa_recovery_entry_t *e)
{
    uint32_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (h - t >= BHUKAMPA_RECOVERY_SLOTS) {
        atomic_fetch_add_explicit(&r->dropped, 1, memory_order_relaxed);
        return -1;
    }
    r->e[h % BHUKAMPA_RECOVERY_SLOTS] = *e;
    atomic_store_explicit(&r->head, h + 1, memory_order_release);
    return 0;
}

/* Returns 1 and fills *e if a record was pending, else 0. */
static inline int shm_recovery_take(bhukampa_recovery_t *r, bhukampa_recovery_entry_t *e)
{
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&r->head, memory_order_acquire);
    if (t == h) {
        return 0;
    }
    *e = r->e[t % BHUKAMPA_RECOVERY_SLOTS];
    atomic_store_explicit(&r->tail, t + 1, memory_order_release);
    return 1;
}

/* ---------------------------------------------------------------- the vault */
typedef struct {
    uint32_t magic;                /* BHUKAMPA_SHM_MAGIC */
    uint32_t version;              /* BHUKAMPA_SHM_VERSION */
    bhukampa_seq_t generation;     /* bumped on any section change */
    uint64_t created_ns;
    bhukampa_alert_state_t alert;
    bhukampa_mesh_t        mesh;
    bhukampa_control_t     control;
    bhukampa_stats_block_t stats;
    bhukampa_stats_block_t detect_stats;
    bhukampa_ipc_t         ipc;
    bhukampa_ledger_ring_t ledger;
    bhukampa_recovery_t    recovery;
} bhukampa_shm_t;

static inline void shm_bump_generation(bhukampa_shm_t *shm)
{
    atomic_fetch_add_explicit(&shm->generation, 1, memory_order_release);
}

#endif /* BHUKAMPA_SHM_H */
