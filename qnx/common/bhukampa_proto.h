/*
 * bhukampa_proto.h - BhukampaNet shared wire contracts.
 *
 * Fixed-size binary messages, station/facility topology, scenario file header
 * and devctl command codes shared by every BhukampaNet process.
 * BhukampaNet is an engineering prototype, not a certified life-safety system.
 */
#ifndef BHUKAMPA_PROTO_H
#define BHUKAMPA_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __QNX__
#include <devctl.h>
#endif

/* ---------------------------------------------------------------- constants */
#define BHUKAMPA_NUM_STATIONS      5
#define BHUKAMPA_NUM_FACILITIES    5
#define BHUKAMPA_SAMPLE_RATE_HZ    100
#define BHUKAMPA_TICK_NS           10000000ULL /* 10 ms = 100 Hz */

/* Reference origin of the local tangent plane: Kathmandu. */
#define BHUKAMPA_REF_LAT_DEG       27.7172
#define BHUKAMPA_REF_LON_DEG       85.3240

/* Crustal wave model (km/s) and assumed focal depth (km). */
#define BHUKAMPA_VP_KMS            6.0
#define BHUKAMPA_VS_KMS            3.45
#define BHUKAMPA_VP_MIN_KMS        5.2  /* slowest Vp allowed by causal cone */
#define BHUKAMPA_FOCAL_DEPTH_KM    15.0

/* Local tangent-plane scale factors (km per degree) at the reference origin. */
#define BHUKAMPA_KM_PER_DEG_LAT    110.574
#define BHUKAMPA_KM_PER_DEG_LON    98.5465 /* 111.320 * cos(27.7172 deg) */

/* SCHED_FIFO priority ladder (higher number = higher priority). */
#define BHUKAMPA_PRIO_SUPERVISORD  62
#define BHUKAMPA_PRIO_QUORUMD      55
#define BHUKAMPA_PRIO_DETECTD      50
#define BHUKAMPA_PRIO_SENSORD      45
#define BHUKAMPA_PRIO_SEISMORM     25
#define BHUKAMPA_PRIO_BRIDGED      12
#define BHUKAMPA_PRIO_STORMD       10

/* Resource-manager mount point. */
#define BHUKAMPA_DEV_DIR           "/dev/bhukampa"

/* ------------------------------------------------------- station topology */
typedef struct {
    const char *id;     /* short code, e.g. "NP-GRK" */
    const char *name;   /* human readable site */
    double lat_deg;
    double lon_deg;
    double x_km;        /* east offset from Kathmandu (local tangent plane) */
    double y_km;        /* north offset from Kathmandu */
} bhukampa_site_t;

/* Index order is the wire order of every 5-station frame. */
enum {
    BHUKAMPA_STN_GRK = 0,
    BHUKAMPA_STN_NWK = 1,
    BHUKAMPA_STN_KTM = 2,
    BHUKAMPA_STN_DHK = 3,
    BHUKAMPA_STN_HTD = 4
};

static const bhukampa_site_t BHUKAMPA_STATIONS[BHUKAMPA_NUM_STATIONS] = {
    { "NP-GRK", "Gorkha (Barpak Ridge)",        28.2305, 84.7314, -58.399,  56.758 },
    { "NP-NWK", "Nuwakot (Bidur)",              27.9130, 85.1646, -15.708,  21.650 },
    { "NP-KTM", "Kathmandu (Lainchaur)",        27.7172, 85.3240,   0.000,   0.000 },
    { "NP-DHK", "Dhulikhel (Kathmandu Univ.)",  27.6195, 85.5386,  21.148, -10.803 },
    { "NP-HTD", "Hetauda (Makwanpur)",          27.4287, 85.0322, -28.756, -31.901 }
};

/* Protected Kathmandu Valley facilities that receive an S-wave countdown. */
static const bhukampa_site_t BHUKAMPA_FACILITIES[BHUKAMPA_NUM_FACILITIES] = {
    { "TUTH",  "TU Teaching Hospital (Maharajgunj)",   27.7359, 85.3303,   0.621,   2.068 },
    { "BIR",   "Bir Hospital (Ratnapark)",             27.7048, 85.3137,  -1.015,  -1.371 },
    { "TIA",   "Tribhuvan Int'l Airport",              27.6966, 85.3591,   3.459,  -2.278 },
    { "KUD",   "Kathmandu University (Dhulikhel)",     27.6195, 85.5386,  21.148, -10.803 },
    { "PATAN", "Patan Hospital (Lalitpur)",            27.6681, 85.3204,  -0.355,  -5.429 }
};

/* ---------------------------------------------------------------- scenarios */
typedef enum {
    SCENARIO_GORKHA_2015      = 0,
    SCENARIO_KATHMANDU_LOCAL  = 1,
    SCENARIO_TRUCK_NOISE      = 2,
    SCENARIO_QUIET            = 3,
    SCENARIO_COUNT            = 4
} bhukampa_scenario_t;

static inline const char *bhukampa_scenario_file(int s)
{
    switch (s) {
    case SCENARIO_GORKHA_2015:     return "gorkha_2015_m78.bin";
    case SCENARIO_KATHMANDU_LOCAL: return "kathmandu_local_m62.bin";
    case SCENARIO_TRUCK_NOISE:     return "truck_false_alarm.bin";
    case SCENARIO_QUIET:           return "quiet_baseline.bin";
    default:                       return NULL;
    }
}

static inline const char *bhukampa_scenario_label(int s)
{
    switch (s) {
    case SCENARIO_GORKHA_2015:     return "gorkha_2015";
    case SCENARIO_KATHMANDU_LOCAL: return "kathmandu_local_m62";
    case SCENARIO_TRUCK_NOISE:     return "truck_false_alarm";
    case SCENARIO_QUIET:           return "quiet_noise";
    default:                       return "unknown";
    }
}

/*
 * Scenario binary file: one 64-byte header followed by num_frames frames,
 * each frame being BHUKAMPA_NUM_STATIONS little-endian float32 samples (g).
 * Python struct format of the header: "<6I4f24s".
 */
#define BHUKAMPA_SCENARIO_MAGIC    0x43534B42u /* "BKSC" little-endian */
#define BHUKAMPA_SCENARIO_VERSION  1u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t num_stations;
    uint32_t sample_rate_hz;
    uint32_t num_frames;
    uint32_t scenario_id;
    float    epicenter_lat_deg;  /* ground truth for evidence only; 0 if none */
    float    epicenter_lon_deg;
    float    depth_km;
    float    magnitude;
    char     name[24];
} bhukampa_scenario_header_t;

_Static_assert(sizeof(bhukampa_scenario_header_t) == 64,
               "scenario header must be exactly 64 bytes");

#define BHUKAMPA_FRAME_BYTES \
    ((size_t)BHUKAMPA_NUM_STATIONS * sizeof(float))

/* ------------------------------------------------------------ ledger events */
typedef enum {
    EVT_SCENARIO_START    = 1,
    EVT_TRIGGER           = 2,
    EVT_NOISE_REJECTED    = 3,
    EVT_QUORUM_LOCK       = 4,
    EVT_ALERT_DISPATCHED  = 5,
    EVT_PROCESS_RECOVERY  = 6,
    EVT_RESET             = 7
} bhukampa_event_code_t;

/* Alert tiers. */
typedef enum {
    TIER_NOMINAL          = 0,
    TIER_LOCAL_WATCH      = 1,
    TIER_REGIONAL_ALERT   = 2,
    TIER_CONFIRMED_QUAKE  = 3
} bhukampa_tier_t;

/* ------------------------------------------------------------ IPC messages */
#define BHUKAMPA_MSG_MAGIC   0x534D4842u /* "BHMS" little-endian */
#define BHUKAMPA_MSG_VERSION 1u

typedef enum {
    BHUKAMPA_MSG_SAMPLE  = 1,  /* sensord -> detectd */
    BHUKAMPA_MSG_TRIGGER = 2   /* detectd -> quorumd */
} bhukampa_msg_type_t;

/* sensord -> detectd: one synchronized 10 ms frame. */
typedef struct {
    uint32_t magic;
    uint16_t type;                 /* BHUKAMPA_MSG_SAMPLE */
    uint16_t version;
    uint32_t frame_idx;            /* sample index within the scenario */
    uint32_t scenario;             /* bhukampa_scenario_t */
    uint64_t t_sensor_ns;          /* rt_now_ns() when the tick fired */
    float    accel_g[BHUKAMPA_NUM_STATIONS];
    uint32_t reserved;
} bhukampa_sample_msg_t;

/* detectd -> quorumd: per-station trigger / update event. */
typedef struct {
    uint32_t magic;
    uint16_t type;                 /* BHUKAMPA_MSG_TRIGGER */
    uint16_t version;
    uint32_t station_idx;
    uint32_t flags;                /* BHUKAMPA_TRIG_* bits */
    uint64_t t_sensor_ns;          /* origin stamp, carried for latency proof */
    uint64_t t_detect_ns;          /* rt_now_ns() when detectd decided */
    double   trigger_time_s;       /* scenario time of trigger onset */
    float    sta_lta;
    float    peak_g;
    float    pd_cm;                /* peak initial displacement */
    float    tau_c_s;              /* predominant period */
} bhukampa_trigger_msg_t;

#define BHUKAMPA_TRIG_ONSET     0x1u
#define BHUKAMPA_TRIG_DETRIGGER 0x2u
#define BHUKAMPA_TRIG_PD_UPDATE 0x4u /* 1.5 s Pd / tau_c window finished */

/* Reply used on every synchronous MsgSend(). */
typedef struct {
    uint32_t magic;
    int32_t  status;               /* 0 = OK, otherwise bhukampa_status_t */
    uint32_t echo;                 /* frame_idx or station_idx echoed back */
    uint32_t tier;                 /* quorumd: current alert tier */
} bhukampa_reply_t;

typedef enum {
    BHUKAMPA_OK         = 0,
    BHUKAMPA_E_MAGIC    = 1,
    BHUKAMPA_E_SIZE     = 2,
    BHUKAMPA_E_TYPE     = 3,
    BHUKAMPA_E_RANGE    = 4,
    BHUKAMPA_E_INTERNAL = 5
} bhukampa_status_t;

/* Pulse codes shared by timer-driven servers. */
#define BHUKAMPA_PULSE_TICK   (1)   /* _PULSE_CODE_MINAVAIL is 0 on QNX */

/* ---------------------------------------------------------- latency stats */
#define BHUKAMPA_HIST_BUCKETS     32
#define BHUKAMPA_LATENCY_WINDOW   4096

/*
 * Latency accumulators. Writers only touch the counters, the histogram and
 * the window ring (O(1), RT-safe). p50_us / p99_us are derived by readers
 * (see rt_latency_percentiles()) from the exact window, never in the RT path.
 */
typedef struct {
    uint64_t sample_count;
    uint32_t min_us;
    uint32_t max_us;
    uint32_t p50_us;               /* filled by readers on a snapshot */
    uint32_t p99_us;               /* filled by readers on a snapshot */
    uint64_t deadline_misses;      /* detection-to-quorum > 10 ms budget */
    uint32_t histogram[BHUKAMPA_HIST_BUCKETS];
    uint32_t window_head;          /* next write index into window_us */
    uint32_t window_us[BHUKAMPA_LATENCY_WINDOW];
    uint32_t supervisor_restarts;
    uint32_t last_restart_ms;
} bhukampa_latency_stats_t;

/* ------------------------------------------------------------- devctl API */
#define BHUKAMPA_CTL_MAGIC    0x4C544342u /* "BCTL" little-endian */

#define BHUKAMPA_FAULT_NONE            0u
#define BHUKAMPA_FAULT_SENSOR_BLACKOUT 1u
#define BHUKAMPA_FAULT_STORM_PROTECTED 2u /* stormd at low prio (SCHED_FIFO) */
#define BHUKAMPA_FAULT_STORM_BESTEFFORT 3u /* stormd at equal prio, no FIFO */
#define BHUKAMPA_FAULT_STORM_OFF       4u
#define BHUKAMPA_FAULT_KILL_DETECTD    5u /* one-shot: supervisord SIGKILLs detectd */
#define BHUKAMPA_FAULT_KILL_QUORUMD    6u /* one-shot: supervisord SIGKILLs quorumd */
#define BHUKAMPA_FAULT_MAX             6u

typedef struct {
    uint32_t magic;                /* BHUKAMPA_CTL_MAGIC */
    uint32_t scenario;             /* bhukampa_scenario_t */
} bhukampa_scenario_ctl_t;

typedef struct {
    uint32_t magic;                /* BHUKAMPA_CTL_MAGIC */
    uint32_t fault;                /* BHUKAMPA_FAULT_* */
} bhukampa_fault_ctl_t;

typedef struct {
    uint64_t sample_count;
    uint32_t min_us;
    uint32_t p50_us;
    uint32_t p99_us;
    uint32_t max_us;
    uint64_t deadline_misses;
    uint32_t supervisor_restarts;
    uint32_t last_restart_ms;
} bhukampa_stats_reply_t;

#ifdef __QNX__
#define DCMD_BHUKAMPA_RESET     __DION (_DCMD_MISC, 0x4201)
#define DCMD_BHUKAMPA_SCENARIO  __DIOT (_DCMD_MISC, 0x4202, bhukampa_scenario_ctl_t)
#define DCMD_BHUKAMPA_FAULT     __DIOT (_DCMD_MISC, 0x4203, bhukampa_fault_ctl_t)
#define DCMD_BHUKAMPA_GET_STATS __DIOF (_DCMD_MISC, 0x4204, bhukampa_stats_reply_t)
#else
/* Portable host fallbacks: plain distinct command numbers. */
#define DCMD_BHUKAMPA_RESET     0xB4204201u
#define DCMD_BHUKAMPA_SCENARIO  0xB4204202u
#define DCMD_BHUKAMPA_FAULT     0xB4204203u
#define DCMD_BHUKAMPA_GET_STATS 0xB4204204u
#endif

#endif /* BHUKAMPA_PROTO_H */
