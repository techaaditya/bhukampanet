/*
 * bk_snapshot.c - JSON snapshots of the vault and validated control operations.
 */
#include "bk_snapshot.h"

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "quorum.h"
#include "rt_util.h"
#include "sha256.h"

#ifdef __QNX__
#ifndef EOK
#define EOK 0
#endif
#include <devctl.h>
#include <fcntl.h>
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#endif

static __thread int g_truncated;

int bk_json_truncated(void)
{
    return g_truncated;
}

/* ------------------------------------------------------------- JSON builder */
typedef struct {
    char  *b;
    size_t cap, len;
} jb_t;

static void jb_init(jb_t *j, char *buf, size_t cap)
{
    j->b = buf;
    j->cap = cap;
    j->len = 0;
    g_truncated = 0;
    if (cap > 0) {
        buf[0] = '\0';
    }
}

static void jb_f(jb_t *j, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void jb_f(jb_t *j, const char *fmt, ...)
{
    if (j->cap == 0 || g_truncated) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(j->b + j->len, j->cap - j->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= j->cap - j->len) {
        g_truncated = 1;
        j->len = j->cap - 1;
        j->b[j->len] = '\0';
        return;
    }
    j->len += (size_t)n;
}

/* Quoted, escaped JSON string. Non-ASCII bytes become '?' (summaries are ASCII). */
static void jb_str(jb_t *j, const char *s, size_t max)
{
    jb_f(j, "\"");
    for (size_t i = 0; i < max && s[i] != '\0'; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            jb_f(j, "\\%c", c);
        } else if (c < 0x20) {
            jb_f(j, "\\u%04x", c);
        } else if (c >= 0x7f) {
            jb_f(j, "?");
        } else {
            jb_f(j, "%c", c);
        }
    }
    jb_f(j, "\"");
}

static double fin(double v)
{
    return isfinite(v) ? v : 0.0;
}

static const char *jbool(int v)
{
    return v ? "true" : "false";
}

/* -------------------------------------------------------------------- names */
const char *bk_tier_name(uint32_t tier)
{
    switch (tier) {
    case TIER_NOMINAL:         return "NOMINAL";
    case TIER_LOCAL_WATCH:     return "LOCAL_WATCH";
    case TIER_REGIONAL_ALERT:  return "REGIONAL_ALERT";
    case TIER_CONFIRMED_QUAKE: return "CONFIRMED_QUAKE";
    default:                   return "UNKNOWN";
    }
}

const char *bk_event_name(uint32_t code)
{
    switch (code) {
    case EVT_SCENARIO_START:   return "SCENARIO_START";
    case EVT_TRIGGER:          return "TRIGGER";
    case EVT_NOISE_REJECTED:   return "NOISE_REJECTED";
    case EVT_QUORUM_LOCK:      return "QUORUM_LOCK";
    case EVT_ALERT_DISPATCHED: return "ALERT_DISPATCHED";
    case EVT_PROCESS_RECOVERY: return "PROCESS_RECOVERY";
    case EVT_RESET:            return "RESET";
    default:                   return "UNKNOWN";
    }
}

const char *bk_fault_name(uint32_t fault)
{
    switch (fault) {
    case BHUKAMPA_FAULT_NONE:             return "none";
    case BHUKAMPA_FAULT_SENSOR_BLACKOUT:  return "sensor_blackout";
    case BHUKAMPA_FAULT_STORM_PROTECTED:  return "storm_protected";
    case BHUKAMPA_FAULT_STORM_BESTEFFORT: return "storm_besteffort";
    case BHUKAMPA_FAULT_STORM_OFF:        return "storm_off";
    case BHUKAMPA_FAULT_KILL_DETECTD:     return "kill_detectd";
    case BHUKAMPA_FAULT_KILL_QUORUMD:     return "kill_quorumd";
    default:                              return "unknown";
    }
}

int bk_parse_scenario(const char *name)
{
    if (!name) return -1;
    if (!strcmp(name, "gorkha") || !strcmp(name, "gorkha_2015")) return SCENARIO_GORKHA_2015;
    if (!strcmp(name, "local") || !strcmp(name, "kathmandu_local_m62")) return SCENARIO_KATHMANDU_LOCAL;
    if (!strcmp(name, "truck") || !strcmp(name, "truck_false_alarm")) return SCENARIO_TRUCK_NOISE;
    if (!strcmp(name, "quiet") || !strcmp(name, "quiet_noise")) return SCENARIO_QUIET;
    return -1;
}

int bk_parse_fault(const char *name)
{
    if (!name) return -1;
    if (!strcmp(name, "none")) return BHUKAMPA_FAULT_NONE;
    if (!strcmp(name, "blackout")) return BHUKAMPA_FAULT_SENSOR_BLACKOUT;
    if (!strcmp(name, "storm-protected")) return BHUKAMPA_FAULT_STORM_PROTECTED;
    if (!strcmp(name, "storm-besteffort")) return BHUKAMPA_FAULT_STORM_BESTEFFORT;
    if (!strcmp(name, "storm-off")) return BHUKAMPA_FAULT_STORM_OFF;
    if (!strcmp(name, "kill-detectd")) return BHUKAMPA_FAULT_KILL_DETECTD;
    if (!strcmp(name, "kill-quorumd")) return BHUKAMPA_FAULT_KILL_QUORUMD;
    return -1;
}

/* --------------------------------------------------------------------- status */
static const char *storm_mode_name(uint32_t sflags)
{
    if (!(sflags & BHUKAMPA_SUP_STORM_ACTIVE)) return "off";
    return (sflags & BHUKAMPA_SUP_STORM_UNPROT) ? "unprotected" : "protected";
}

size_t bk_json_status(const bhukampa_shm_t *shm, char *buf, size_t cap)
{
    jb_t j;
    jb_init(&j, buf, cap);

    bhukampa_alert_state_t a;
    bhukampa_control_t c;
    shm_snapshot(&a, &shm->alert, sizeof(a), &shm->alert.seq);
    shm_snapshot(&c, &shm->control, sizeof(c), &shm->control.seq);
    double mesh_t;
    uint32_t frame;
    uint64_t s;
    do {
        s = shm_read_begin(&shm->mesh.seq);
        mesh_t = shm->mesh.scenario_time_s;
        frame = shm->mesh.frame_idx;
    } while (shm_read_retry(&shm->mesh.seq, s));

    uint32_t rst, lastrst;
    rst = __atomic_load_n(&shm->stats.v.supervisor_restarts, __ATOMIC_RELAXED);
    lastrst = __atomic_load_n(&shm->stats.v.last_restart_ms, __ATOMIC_RELAXED);
    uint64_t dslot = atomic_load_explicit(&shm->ipc.slot[BHUKAMPA_IPC_SLOT_DETECTD], memory_order_acquire);
    uint64_t qslot = atomic_load_explicit(&shm->ipc.slot[BHUKAMPA_IPC_SLOT_QUORUMD], memory_order_acquire);
    uint64_t now = rt_now_ns();
    double age_ms = (a.last_update_ns != 0 && now >= a.last_update_ns)
                        ? (double)(now - a.last_update_ns) / 1.0e6 : -1.0;
    int have_fix = a.quorum_count >= QUORUM_MIN_REGIONAL && (a.triangulated_lat != 0.0 ||
                                                                     a.triangulated_lon != 0.0);

    jb_f(&j, "{\"runtime\":\"%s\",\"prototype\":\"engineering prototype, not a certified "
             "life-safety system\",", rt_runtime_name());
    jb_f(&j, "\"scenario\":\"%s\",\"scenario_id\":%u,", bhukampa_scenario_label((int)a.scenario), a.scenario);
    jb_f(&j, "\"tier\":%u,\"tier_name\":\"%s\",\"quorum_count\":%u,\"latched\":%s,",
         a.tier, bk_tier_name(a.tier), a.quorum_count, jbool(a.latched));
    jb_f(&j, "\"alert_id\":%u,\"dispatch_count\":%u,\"false_alarm_rejections\":%u,",
         a.alert_id, a.dispatch_count, a.false_alarm_rejections);
    jb_f(&j, "\"epicenter\":{\"valid\":%s,\"lat\":%.5f,\"lon\":%.5f,\"origin_time_s\":%.3f,"
             "\"est_mw\":%.2f,\"residual_km\":%.2f},",
         jbool(have_fix), fin(a.triangulated_lat), fin(a.triangulated_lon),
         fin(a.origin_time_s), (double)fin(a.est_mw), (double)fin(a.epicenter_err_km));
    jb_f(&j, "\"facilities\":[");
    for (int f = 0; f < BHUKAMPA_NUM_FACILITIES; f++) {
        jb_f(&j, "%s{\"id\":\"%s\",\"name\":", f ? "," : "", BHUKAMPA_FACILITIES[f].id);
        jb_str(&j, BHUKAMPA_FACILITIES[f].name, 64);
        jb_f(&j, ",\"lat\":%.5f,\"lon\":%.5f,\"s_wave_eta_s\":%.1f}", BHUKAMPA_FACILITIES[f].lat_deg,
             BHUKAMPA_FACILITIES[f].lon_deg, (double)fin(a.facility_eta_s[f]));
    }
    jb_f(&j, "],\"mesh_time_s\":%.2f,\"frame_idx\":%u,", fin(mesh_t), frame);
    jb_f(&j, "\"fault\":\"%s\",\"fault_code\":%u,\"supervisor_restarts\":%u,\"last_restart_ms\":%u,",
         bk_fault_name(c.fault), c.fault, rst, lastrst);
    uint32_t sflags = atomic_load_explicit(&shm->recovery.flags, memory_order_acquire);
    jb_f(&j, "\"best_effort_mode\":%s,\"storm_active\":%s,\"storm_mode\":\"%s\",\"supervisor_pid\":%u,",
         jbool(sflags & BHUKAMPA_SUP_BEST_EFFORT), jbool(sflags & BHUKAMPA_SUP_STORM_ACTIVE), storm_mode_name(sflags),
         atomic_load_explicit(&shm->recovery.supervisor_pid, memory_order_acquire));
    jb_f(&j, "\"detectd_pid\":%u,\"quorumd_pid\":%u,\"alert_age_ms\":%.1f,\"generation\":%llu}\n",
         (unsigned)(dslot >> 32), (unsigned)(qslot >> 32), age_ms,
         (unsigned long long)atomic_load_explicit(&shm->generation, memory_order_acquire));
    return j.len;
}

/* ----------------------------------------------------------------------- mesh */
size_t bk_json_mesh(const bhukampa_shm_t *shm, char *buf, size_t cap)
{
    jb_t j;
    jb_init(&j, buf, cap);
    bhukampa_mesh_t *m = malloc(sizeof(*m));
    if (!m) {
        g_truncated = 1;
        return 0;
    }
    shm_snapshot(m, &shm->mesh, sizeof(*m), &shm->mesh.seq);
    uint64_t now = rt_now_ns();

    jb_f(&j, "{\"runtime\":\"%s\",\"scenario_time_s\":%.2f,\"frame_idx\":%u,\"sample_rate_hz\":%d,"
             "\"stations\":[", rt_runtime_name(), fin(m->scenario_time_s), m->frame_idx,
         BHUKAMPA_SAMPLE_RATE_HZ);
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        const bhukampa_station_state_t *st = &m->stations[k];
        double hb_ms = (st->last_heartbeat_ns != 0 && now >= st->last_heartbeat_ns)
                           ? (double)(now - st->last_heartbeat_ns) / 1.0e6 : -1.0;
        jb_f(&j, "%s{\"id\":\"%s\",\"name\":", k ? "," : "", BHUKAMPA_STATIONS[k].id);
        jb_str(&j, BHUKAMPA_STATIONS[k].name, 64);
        jb_f(&j, ",\"lat\":%.5f,\"lon\":%.5f,\"accel_g\":%.6f,\"filtered_g\":%.6f,\"sta_lta\":%.2f,"
                 "\"peak_g\":%.5f,\"pd_cm\":%.5f,\"tau_c_s\":%.3f,\"triggered\":%s,"
                 "\"trigger_time_s\":%.2f,\"heartbeat_age_ms\":%.1f,\"ring_g\":[",
             BHUKAMPA_STATIONS[k].lat_deg, BHUKAMPA_STATIONS[k].lon_deg,
             (double)fin(st->accel_g), (double)fin(st->filtered_g), (double)fin(st->sta_lta_ratio),
             (double)fin(st->peak_g), (double)fin(st->pd_cm), (double)fin(st->tau_c_s),
             jbool(st->triggered), fin(st->trigger_time_s), hb_ms);
        uint64_t n = st->ring_count < BHUKAMPA_RING_SAMPLES ? st->ring_count : BHUKAMPA_RING_SAMPLES;
        for (uint64_t i = 0; i < n; i++) {
            uint64_t idx = (st->ring_count - n + i) % BHUKAMPA_RING_SAMPLES;
            jb_f(&j, "%s%.5f", i ? "," : "", (double)fin(st->ring_g[idx]));
        }
        jb_f(&j, "]}");
    }
    jb_f(&j, "]}\n");
    free(m);
    return j.len;
}

/* ---------------------------------------------------------------------- stats */
static void json_latency(jb_t *j, const char *name, const bhukampa_latency_stats_t *v)
{
    uint32_t p50 = 0, p99 = 0;
    rt_latency_percentiles(v, &p50, &p99);
    jb_f(j, "\"%s\":{\"count\":%llu,\"min_us\":%u,\"p50_us\":%u,\"p95_us\":%u,\"p99_us\":%u,\"max_us\":%u,"
            "\"deadline_misses\":%llu,\"histogram\":[",
         name, (unsigned long long)v->sample_count, v->sample_count ? v->min_us : 0u, p50,
         rt_latency_percentile_us(v, 95), p99,
         v->max_us, (unsigned long long)v->deadline_misses);
    for (int i = 0; i < BHUKAMPA_HIST_BUCKETS; i++) {
        jb_f(j, "%s%u", i ? "," : "", v->histogram[i]);
    }
    jb_f(j, "]}");
}

size_t bk_json_stats(const bhukampa_shm_t *shm, char *buf, size_t cap)
{
    jb_t j;
    jb_init(&j, buf, cap);
    bhukampa_latency_stats_t *q = malloc(sizeof(*q));
    bhukampa_latency_stats_t *d = malloc(sizeof(*d));
    if (!q || !d) {
        free(q);
        free(d);
        g_truncated = 1;
        return 0;
    }
    shm_snapshot(q, &shm->stats.v, sizeof(*q), &shm->stats.seq);
    shm_snapshot(d, &shm->detect_stats.v, sizeof(*d), &shm->detect_stats.seq);

    jb_f(&j, "{\"runtime\":\"%s\",\"deadline_budget_us\":10000,\"bucket_edges_us\":[", rt_runtime_name());
    for (int i = 0; i < BHUKAMPA_HIST_BUCKETS - 1; i++) {
        jb_f(&j, "%s%u", i ? "," : "", rt_latency_bucket_edge_us(i));
    }
    jb_f(&j, "],");
    json_latency(&j, "detect_to_quorum", q);
    jb_f(&j, ",");
    json_latency(&j, "sample_to_detect", d);
    jb_f(&j, ",\"supervisor_restarts\":%u,\"last_restart_ms\":%u}\n",
         __atomic_load_n(&shm->stats.v.supervisor_restarts, __ATOMIC_RELAXED),
         __atomic_load_n(&shm->stats.v.last_restart_ms, __ATOMIC_RELAXED));
    free(q);
    free(d);
    return j.len;
}

void bk_get_stats(const bhukampa_shm_t *shm, bhukampa_stats_reply_t *out)
{
    memset(out, 0, sizeof(*out));
    bhukampa_latency_stats_t *q = malloc(sizeof(*q));
    if (!q) {
        return;
    }
    shm_snapshot(q, &shm->stats.v, sizeof(*q), &shm->stats.seq);
    rt_latency_percentiles(q, &out->p50_us, &out->p99_us);
    out->sample_count = q->sample_count;
    out->min_us = q->sample_count ? q->min_us : 0u;
    out->max_us = q->max_us;
    out->deadline_misses = q->deadline_misses;
    out->supervisor_restarts = __atomic_load_n(&shm->stats.v.supervisor_restarts, __ATOMIC_RELAXED);
    out->last_restart_ms = __atomic_load_n(&shm->stats.v.last_restart_ms, __ATOMIC_RELAXED);
    free(q);
}

/* --------------------------------------------------------------------- ledger */
size_t bk_json_ledger(const bhukampa_shm_t *shm, char *buf, size_t cap)
{
    jb_t j;
    jb_init(&j, buf, cap);
    bhukampa_ledger_ring_t *l = malloc(sizeof(*l));
    if (!l) {
        g_truncated = 1;
        return 0;
    }
    bhukampa_ledger_snapshot(&shm->ledger, l);
    int bad = bhukampa_ledger_verify(l);

    jb_f(&j, "{\"runtime\":\"%s\",\"count\":%u,\"next_seq_no\":%llu,\"chain_ok\":%s,"
             "\"first_bad_position\":%d,\"entries\":[",
         rt_runtime_name(), l->count, (unsigned long long)l->next_seq_no, jbool(bad == 0), bad);
    uint32_t n = l->count <= BHUKAMPA_LEDGER_ENTRIES ? l->count : 0u;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t seq = l->next_seq_no - n + i;
        const bhukampa_ledger_entry_t *e = &l->entries[seq % BHUKAMPA_LEDGER_ENTRIES];
        jb_f(&j, "%s{\"seq_no\":%llu,\"ts_ns\":%llu,\"event_code\":%u,\"event\":\"%s\",\"summary\":",
             i ? "," : "", (unsigned long long)e->seq_no, (unsigned long long)e->ts_ns,
             e->event_code, bk_event_name(e->event_code));
        jb_str(&j, e->summary, BHUKAMPA_SUMMARY_LEN);
        jb_f(&j, ",\"prev_hash\":");
        jb_str(&j, e->prev_hash, BHUKAMPA_HASH_HEX_LEN);
        jb_f(&j, ",\"hash\":");
        jb_str(&j, e->hash, BHUKAMPA_HASH_HEX_LEN);
        jb_f(&j, "}");
    }
    jb_f(&j, "]}\n");
    free(l);
    return j.len;
}

/* -------------------------------------------------------------- control ops */
int bk_ctl_reset(bhukampa_shm_t *shm)
{
    bhukampa_control_t *c = &shm->control;
    shm_write_begin(&c->seq);
    c->reset_generation++;
    shm_write_end(&c->seq);
    shm_bump_generation(shm);
    return 0;
}

int bk_ctl_scenario(bhukampa_shm_t *shm, uint32_t magic, uint32_t scenario)
{
    if (magic != BHUKAMPA_CTL_MAGIC || scenario >= SCENARIO_COUNT) {
        return EINVAL;
    }
    bhukampa_control_t *c = &shm->control;
    shm_write_begin(&c->seq);
    c->scenario = scenario;
    c->scenario_generation++;
    shm_write_end(&c->seq);
    shm_bump_generation(shm);
    return 0;
}

/*
 * Ask supervisord (the only process allowed to signal / spawn workers) to act.
 * One request at a time: EBUSY if the previous one has not been consumed,
 * ESRCH if no supervisor is running.
 */
static int post_supervisor_request(bhukampa_shm_t *shm, uint32_t req)
{
    uint32_t pid = atomic_load_explicit(&shm->recovery.supervisor_pid, memory_order_acquire);
    if (pid == 0) {
        return ESRCH;
    }
    uint32_t none = BHUKAMPA_REQ_NONE;
    if (!atomic_compare_exchange_strong(&shm->recovery.request, &none, req)) {
        return EBUSY;
    }
    if (kill((pid_t)pid, SIGUSR1) != 0) {
        atomic_store_explicit(&shm->recovery.request, BHUKAMPA_REQ_NONE, memory_order_release);
        return ESRCH;
    }
    return 0;
}

int bk_ctl_fault(bhukampa_shm_t *shm, uint32_t magic, uint32_t fault)
{
    if (magic != BHUKAMPA_CTL_MAGIC || fault > BHUKAMPA_FAULT_MAX) {
        return EINVAL;
    }
    uint32_t req = BHUKAMPA_REQ_NONE;
    switch (fault) {
    case BHUKAMPA_FAULT_STORM_PROTECTED:   req = BHUKAMPA_REQ_STORM_PROTECTED; break;
    case BHUKAMPA_FAULT_STORM_BESTEFFORT:  req = BHUKAMPA_REQ_STORM_UNPROTECTED; break;
    case BHUKAMPA_FAULT_STORM_OFF:         req = BHUKAMPA_REQ_STORM_OFF; break;
    case BHUKAMPA_FAULT_KILL_DETECTD:      req = BHUKAMPA_REQ_KILL_DETECTD; break;
    case BHUKAMPA_FAULT_KILL_QUORUMD:      req = BHUKAMPA_REQ_KILL_QUORUMD; break;
    default: break;
    }
    if (req != BHUKAMPA_REQ_NONE) {
        int rc = post_supervisor_request(shm, req);
        if (rc != 0) {
            return rc;
        }
    }
    if (fault == BHUKAMPA_FAULT_KILL_DETECTD || fault == BHUKAMPA_FAULT_KILL_QUORUMD) {
        shm_bump_generation(shm);
        return 0;   /* one-shot action: not a persistent fault state */
    }
    bhukampa_control_t *c = &shm->control;
    shm_write_begin(&c->seq);
    c->fault = fault;
    c->fault_generation++;
    shm_write_end(&c->seq);
    shm_bump_generation(shm);
    return 0;
}

/* ----------------------------------------------------------- host fallback */
const char *bk_host_dir(char *out, size_t cap)
{
    const char *e = getenv("BHUKAMPA_DEV_DIR");
    snprintf(out, cap, "%s", (e && *e) ? e : BK_HOST_DIR_DEFAULT);
    return out;
}

int bk_host_apply(bhukampa_shm_t *shm, const bk_host_req_t *req)
{
    if (req->magic != BHUKAMPA_CTL_MAGIC) {
        return EINVAL;
    }
    switch (req->cmd) {
    case BK_HOST_CMD_RESET:    return bk_ctl_reset(shm);
    case BK_HOST_CMD_SCENARIO: return bk_ctl_scenario(shm, req->magic, req->arg);
    case BK_HOST_CMD_FAULT:    return bk_ctl_fault(shm, req->magic, req->arg);
    default:                   return EINVAL;
    }
}

/* ----------------------------------------------------------- remote control */
#ifdef __QNX__
int bk_remote_ctl(uint32_t cmd, uint32_t arg)
{
    int fd = open(BHUKAMPA_DEV_DIR "/ctl", O_RDWR);
    if (fd < 0) {
        return errno;
    }
    int rc;
    if (cmd == BK_HOST_CMD_RESET) {
        rc = devctl(fd, DCMD_BHUKAMPA_RESET, NULL, 0, NULL);
    } else if (cmd == BK_HOST_CMD_SCENARIO) {
        bhukampa_scenario_ctl_t c = { BHUKAMPA_CTL_MAGIC, arg };
        rc = devctl(fd, DCMD_BHUKAMPA_SCENARIO, &c, sizeof(c), NULL);
    } else if (cmd == BK_HOST_CMD_FAULT) {
        bhukampa_fault_ctl_t c = { BHUKAMPA_CTL_MAGIC, arg };
        rc = devctl(fd, DCMD_BHUKAMPA_FAULT, &c, sizeof(c), NULL);
    } else {
        rc = EINVAL;
    }
    close(fd);
    return rc;
}
#else
int bk_remote_ctl(uint32_t cmd, uint32_t arg)
{
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    char dir[200];
    bk_host_dir(dir, sizeof(dir));
    if (snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/ctl.sock", dir) >= (int)sizeof(sa.sun_path)) {
        return ENAMETOOLONG;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return errno;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int e = errno;
        close(fd);
        return e;
    }
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    bk_host_req_t req = { BHUKAMPA_CTL_MAGIC, cmd, arg };
    bk_host_rep_t rep;
    int rc = EIO;
    if (send(fd, &req, sizeof(req), MSG_NOSIGNAL) == (ssize_t)sizeof(req) &&
        recv(fd, &rep, sizeof(rep), 0) == (ssize_t)sizeof(rep) && rep.magic == BHUKAMPA_CTL_MAGIC) {
        rc = rep.status;
    }
    close(fd);
    return rc;
}
#endif

/* ------------------------------------------------------------------- hello */
void bk_bridge_init(bk_bridge_state_t *st)
{
    memset(st, 0, sizeof(*st));
    st->chain_ok = 1;
}

size_t bk_json_hello(const bhukampa_shm_t *shm, char *buf, size_t cap)
{
    jb_t j;
    jb_init(&j, buf, cap);
    jb_f(&j, "{\"type\":\"hello\",\"protocol\":1,\"runtime\":\"%s\",\"prototype\":\"engineering "
             "prototype, not a certified life-safety system\",\"sample_rate_hz\":%d,\"frame_period_ms\":50,"
             "\"stations\":[", rt_runtime_name(), BHUKAMPA_SAMPLE_RATE_HZ);
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        jb_f(&j, "%s{\"id\":\"%s\",\"name\":", k ? "," : "", BHUKAMPA_STATIONS[k].id);
        jb_str(&j, BHUKAMPA_STATIONS[k].name, 64);
        jb_f(&j, ",\"lat\":%.5f,\"lon\":%.5f}", BHUKAMPA_STATIONS[k].lat_deg, BHUKAMPA_STATIONS[k].lon_deg);
    }
    jb_f(&j, "],\"facilities\":[");
    for (int f = 0; f < BHUKAMPA_NUM_FACILITIES; f++) {
        jb_f(&j, "%s{\"id\":\"%s\",\"name\":", f ? "," : "", BHUKAMPA_FACILITIES[f].id);
        jb_str(&j, BHUKAMPA_FACILITIES[f].name, 64);
        jb_f(&j, ",\"lat\":%.5f,\"lon\":%.5f}", BHUKAMPA_FACILITIES[f].lat_deg, BHUKAMPA_FACILITIES[f].lon_deg);
    }
    jb_f(&j, "],\"bucket_edges_us\":[");
    for (int i = 0; i < BHUKAMPA_HIST_BUCKETS - 1; i++) {
        jb_f(&j, "%s%u", i ? "," : "", rt_latency_bucket_edge_us(i));
    }
    jb_f(&j, "],\"ledger\":");
    char *tmp = malloc(BK_JSON_LEDGER_MAX);
    if (!tmp) {
        g_truncated = 1;
        return j.len;
    }
    size_t n = bk_json_ledger(shm, tmp, BK_JSON_LEDGER_MAX);
    int lt = g_truncated;
    while (n > 0 && (tmp[n - 1] == '\n')) {
        tmp[--n] = '\0';
    }
    g_truncated = lt;
    jb_f(&j, "%s}\n", tmp);
    free(tmp);
    return j.len;
}

/* ------------------------------------------------------------------- frame */
static void frame_stats_block(jb_t *j, const char *name, const bhukampa_latency_stats_t *v,
                              uint32_t p50, uint32_t p95, uint32_t p99, int with_hist)
{
    jb_f(j, "\"%s\":{\"count\":%llu,\"p50_us\":%u,\"p95_us\":%u,\"p99_us\":%u,\"max_us\":%u,"
            "\"deadline_misses\":%llu", name, (unsigned long long)v->sample_count, p50, p95, p99, v->max_us,
         (unsigned long long)v->deadline_misses);
    if (with_hist) {
        jb_f(j, ",\"histogram\":[");
        for (int i = 0; i < BHUKAMPA_HIST_BUCKETS; i++) {
            jb_f(j, "%s%u", i ? "," : "", v->histogram[i]);
        }
        jb_f(j, "]");
    }
    jb_f(j, "}");
}

size_t bk_json_frame(bk_bridge_state_t *st, const bhukampa_shm_t *shm, uint64_t now_ns,
                     char *buf, size_t cap)
{
    jb_t j;
    jb_init(&j, buf, cap);

    bhukampa_alert_state_t a;
    bhukampa_control_t c;
    shm_snapshot(&a, &shm->alert, sizeof(a), &shm->alert.seq);
    shm_snapshot(&c, &shm->control, sizeof(c), &shm->control.seq);
    bhukampa_mesh_t *m = malloc(sizeof(*m));
    bhukampa_latency_stats_t *q = malloc(sizeof(*q));
    bhukampa_latency_stats_t *d = malloc(sizeof(*d));
    bhukampa_ledger_ring_t *l = malloc(sizeof(*l));
    if (!m || !q || !d || !l) {
        free(m); free(q); free(d); free(l);
        g_truncated = 1;
        return 0;
    }
    shm_snapshot(m, &shm->mesh, sizeof(*m), &shm->mesh.seq);
    shm_snapshot(q, &shm->stats.v, sizeof(*q), &shm->stats.seq);
    shm_snapshot(d, &shm->detect_stats.v, sizeof(*d), &shm->detect_stats.seq);
    bhukampa_ledger_snapshot(&shm->ledger, l);

    /* Sorting 4096 samples and re-hashing the ledger are cheap but pointless at 20 Hz. */
    if (st->seq == 0 || now_ns - st->cache_ns >= 250000000ULL || now_ns < st->cache_ns) {
        rt_latency_percentiles(q, &st->q_p50, &st->q_p99);
        st->q_p95 = rt_latency_percentile_us(q, 95);
        rt_latency_percentiles(d, &st->s_p50, &st->s_p99);
        st->s_p95 = rt_latency_percentile_us(d, 95);
        st->chain_ok = bhukampa_ledger_verify(l) == 0;
        st->cache_ns = now_ns;
    }
    uint32_t sflags = atomic_load_explicit(&shm->recovery.flags, memory_order_acquire);
    uint32_t restarts = __atomic_load_n(&shm->stats.v.supervisor_restarts, __ATOMIC_RELAXED);
    uint32_t last_ms = __atomic_load_n(&shm->stats.v.last_restart_ms, __ATOMIC_RELAXED);
    int have_fix = a.quorum_count >= QUORUM_MIN_REGIONAL && (a.triangulated_lat != 0.0 || a.triangulated_lon != 0.0);

    jb_f(&j, "{\"type\":\"frame\",\"runtime\":\"%s\",\"seq\":%llu,\"ts_ns\":%llu,\"scenario\":\"%s\","
             "\"scenario_id\":%u,\"sim_time_s\":%.2f,\"frame_idx\":%u,\"best_effort_mode\":%s,"
             "\"storm_active\":%s,\"storm_mode\":\"%s\",\"fault\":\"%s\",",
         rt_runtime_name(), (unsigned long long)st->seq, (unsigned long long)now_ns,
         bhukampa_scenario_label((int)a.scenario), a.scenario, fin(m->scenario_time_s), m->frame_idx,
         jbool(sflags & BHUKAMPA_SUP_BEST_EFFORT), jbool(sflags & BHUKAMPA_SUP_STORM_ACTIVE),
         storm_mode_name(sflags), bk_fault_name(c.fault));
    jb_f(&j, "\"alert\":{\"tier\":%u,\"tier_name\":\"%s\",\"quorum_count\":%u,\"latched\":%s,"
             "\"alert_id\":%u,\"dispatch_count\":%u,\"false_alarm_rejections\":%u,"
             "\"epicenter\":{\"valid\":%s,\"lat\":%.5f,\"lon\":%.5f,\"origin_time_s\":%.3f,"
             "\"est_mw\":%.2f,\"residual_km\":%.2f},\"facilities\":[",
         a.tier, bk_tier_name(a.tier), a.quorum_count, jbool(a.latched), a.alert_id, a.dispatch_count,
         a.false_alarm_rejections, jbool(have_fix), fin(a.triangulated_lat), fin(a.triangulated_lon),
         fin(a.origin_time_s), (double)fin(a.est_mw), (double)fin(a.epicenter_err_km));
    for (int f = 0; f < BHUKAMPA_NUM_FACILITIES; f++) {
        jb_f(&j, "%s{\"id\":\"%s\",\"s_wave_eta_s\":%.1f}", f ? "," : "", BHUKAMPA_FACILITIES[f].id,
             (double)fin(a.facility_eta_s[f]));
    }
    jb_f(&j, "]},\"stations\":[");
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        const bhukampa_station_state_t *s = &m->stations[k];
        uint64_t total = s->ring_count, from = st->last_ring[k];
        int restart = total < from;
        int gap = 0;
        if (restart) {
            from = 0;
        }
        if (total - from > BHUKAMPA_RING_SAMPLES) {
            from = total - BHUKAMPA_RING_SAMPLES;
            gap = 1;
        }
        jb_f(&j, "%s{\"id\":\"%s\",\"first_index\":%llu,\"restart\":%s,\"gap\":%s,\"samples\":[",
             k ? "," : "", BHUKAMPA_STATIONS[k].id, (unsigned long long)from, jbool(restart), jbool(gap));
        for (uint64_t i = from; i < total; i++) {
            jb_f(&j, "%s%.5f", i > from ? "," : "", (double)fin(s->ring_g[i % BHUKAMPA_RING_SAMPLES]));
        }
        jb_f(&j, "],\"filtered_g\":%.6f,\"sta_lta\":%.2f,\"triggered\":%s,\"trigger_time_s\":%.2f,"
                 "\"peak_g\":%.5f,\"pd_cm\":%.5f,\"tau_c_s\":%.3f}",
             (double)fin(s->filtered_g), (double)fin(s->sta_lta_ratio), jbool(s->triggered),
             fin(s->trigger_time_s), (double)fin(s->peak_g), (double)fin(s->pd_cm), (double)fin(s->tau_c_s));
        st->last_ring[k] = total;
    }
    jb_f(&j, "],\"stats\":{");
    frame_stats_block(&j, "detect_to_quorum", q, st->q_p50, st->q_p95, st->q_p99, 1);
    jb_f(&j, ",");
    frame_stats_block(&j, "sample_to_detect", d, st->s_p50, st->s_p95, st->s_p99, 0);
    jb_f(&j, ",\"supervisor_restarts\":%u,\"last_restart_ms\":%u},", restarts, last_ms);

    uint32_t n = l->count <= BHUKAMPA_LEDGER_ENTRIES ? l->count : 0u;
    uint32_t tail = n < BK_LEDGER_TAIL ? n : BK_LEDGER_TAIL;
    jb_f(&j, "\"ledger_tail\":{\"total\":%llu,\"chain_ok\":%s,\"entries\":[",
         (unsigned long long)l->next_seq_no, jbool(st->chain_ok));
    for (uint32_t i = 0; i < tail; i++) {
        uint64_t seq = l->next_seq_no - tail + i;
        const bhukampa_ledger_entry_t *e = &l->entries[seq % BHUKAMPA_LEDGER_ENTRIES];
        jb_f(&j, "%s{\"seq_no\":%llu,\"ts_ns\":%llu,\"event_code\":%u,\"event\":\"%s\",\"summary\":",
             i ? "," : "", (unsigned long long)e->seq_no, (unsigned long long)e->ts_ns, e->event_code,
             bk_event_name(e->event_code));
        jb_str(&j, e->summary, BHUKAMPA_SUMMARY_LEN);
        jb_f(&j, ",\"prev_hash\":");
        jb_str(&j, e->prev_hash, BHUKAMPA_HASH_HEX_LEN);
        jb_f(&j, ",\"hash\":");
        jb_str(&j, e->hash, BHUKAMPA_HASH_HEX_LEN);
        jb_f(&j, "}");
    }
    jb_f(&j, "]}}\n");
    st->seq++;
    free(m); free(q); free(d); free(l);
    return j.len;
}

/* ---------------------------------------------------------------- commands */
/*
 * Strict flat-object parser: {"key":"string"|true|false|number, ...}. Anything
 * else (nesting, escapes, duplicate keys, oversize) is rejected: this input
 * arrives over a network socket.
 */
#define CMD_MAX_FIELDS 6
#define CMD_STR_MAX    32

typedef struct {
    char key[16];
    char sval[CMD_STR_MAX];
    int  is_str, is_bool, bval;
} cmd_field_t;

static int cmd_scan(const char *p, const char *end, cmd_field_t *f, int *nf)
{
    *nf = 0;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end || *p++ != '{') return EINVAL;
    for (;;) {
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p < end && *p == '}' && *nf == 0) { p++; break; }
        if (*nf >= CMD_MAX_FIELDS || p >= end || *p++ != '"') return EINVAL;
        cmd_field_t *c = &f[*nf];
        memset(c, 0, sizeof(*c));
        size_t k = 0;
        while (p < end && *p != '"') {
            if (*p == '\\' || (unsigned char)*p < 0x20 || k >= sizeof(c->key) - 1) return EINVAL;
            c->key[k++] = *p++;
        }
        if (p >= end) return EINVAL;
        p++;
        for (int i = 0; i < *nf; i++) {
            if (!strcmp(f[i].key, c->key)) return EINVAL;   /* duplicate key */
        }
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end || *p++ != ':') return EINVAL;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end) return EINVAL;
        if (*p == '"') {
            p++;
            size_t n = 0;
            while (p < end && *p != '"') {
                if (*p == '\\' || (unsigned char)*p < 0x20 || n >= CMD_STR_MAX - 1) return EINVAL;
                c->sval[n++] = *p++;
            }
            if (p >= end) return EINVAL;
            p++;
            c->is_str = 1;
        } else if (end - p >= 4 && !strncmp(p, "true", 4)) {
            p += 4; c->is_bool = 1; c->bval = 1;
        } else if (end - p >= 5 && !strncmp(p, "false", 5)) {
            p += 5; c->is_bool = 1; c->bval = 0;
        } else {
            return EINVAL;   /* numbers and nested values are not part of the protocol */
        }
        (*nf)++;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p < end && *p == ',') { p++; continue; }
        if (p < end && *p == '}') { p++; break; }
        return EINVAL;
    }
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p == end ? 0 : EINVAL;
}

static const cmd_field_t *cmd_get(const cmd_field_t *f, int nf, const char *key)
{
    for (int i = 0; i < nf; i++) {
        if (!strcmp(f[i].key, key)) return &f[i];
    }
    return NULL;
}

int bk_parse_command(const char *line, size_t len, bk_cmd_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!line || len == 0 || len > 256) return EINVAL;
    cmd_field_t f[CMD_MAX_FIELDS];
    int nf = 0;
    if (cmd_scan(line, line + len, f, &nf) != 0) return EINVAL;
    const cmd_field_t *cmd = cmd_get(f, nf, "cmd");
    if (!cmd || !cmd->is_str) return EINVAL;

    if (!strcmp(cmd->sval, "reset") && nf == 1) {
        out->kind = BK_CMD_RESET;
        out->ctl_cmd = BK_HOST_CMD_RESET;
        return 0;
    }
    if (!strcmp(cmd->sval, "scenario") && nf == 2) {
        const cmd_field_t *v = cmd_get(f, nf, "value");
        int s = (v && v->is_str) ? bk_parse_scenario(v->sval) : -1;
        if (s < 0) return EINVAL;
        out->kind = BK_CMD_SCENARIO;
        out->ctl_cmd = BK_HOST_CMD_SCENARIO;
        out->arg = (uint32_t)s;
        return 0;
    }
    if (!strcmp(cmd->sval, "storm") && (nf == 2 || nf == 3)) {
        const cmd_field_t *on = cmd_get(f, nf, "active");
        const cmd_field_t *mode = cmd_get(f, nf, "mode");
        if (!on || !on->is_bool || (nf == 3 && !mode)) return EINVAL;
        uint32_t code = BHUKAMPA_FAULT_STORM_OFF;
        if (on->bval) {
            code = BHUKAMPA_FAULT_STORM_PROTECTED;
            if (mode) {
                if (!mode->is_str) return EINVAL;
                if (!strcmp(mode->sval, "best-effort") || !strcmp(mode->sval, "unprotected")) {
                    code = BHUKAMPA_FAULT_STORM_BESTEFFORT;
                } else if (strcmp(mode->sval, "protected") != 0) {
                    return EINVAL;
                }
            }
        } else if (mode) {
            return EINVAL;
        }
        out->kind = BK_CMD_STORM;
        out->ctl_cmd = BK_HOST_CMD_FAULT;
        out->arg = code;
        return 0;
    }
    if (!strcmp(cmd->sval, "kill") && nf == 2) {
        const cmd_field_t *t = cmd_get(f, nf, "target");
        if (!t || !t->is_str) return EINVAL;
        if (!strcmp(t->sval, "detectd")) out->arg = BHUKAMPA_FAULT_KILL_DETECTD;
        else if (!strcmp(t->sval, "quorumd")) out->arg = BHUKAMPA_FAULT_KILL_QUORUMD;
        else return EINVAL;   /* only the two workers a respawn demo is about */
        out->kind = BK_CMD_KILL;
        out->ctl_cmd = BK_HOST_CMD_FAULT;
        return 0;
    }
    return EINVAL;
}

size_t bk_run_command(const char *line, size_t len, int (*ctl)(uint32_t, uint32_t),
                      char *reply, size_t cap)
{
    bk_cmd_t c;
    int rc = bk_parse_command(line, len, &c);
    const char *what = "rejected: malformed or unknown command";
    if (rc == 0) {
        rc = ctl(c.ctl_cmd, c.arg);
        what = rc == 0 ? "ok" : strerror(rc);
    }
    int n = snprintf(reply, cap, "{\"type\":\"ack\",\"ok\":%s,\"error_code\":%d,\"message\":\"%s\"}\n",
                     rc == 0 ? "true" : "false", rc, what);
    if (n < 0 || (size_t)n >= cap) {
        if (cap > 0) reply[0] = '\0';
        return 0;
    }
    return (size_t)n;
}
