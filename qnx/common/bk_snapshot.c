/*
 * bk_snapshot.c - JSON snapshots of the vault and validated control operations.
 */
#include "bk_snapshot.h"

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "quorum.h"
#include "rt_util.h"
#include "sha256.h"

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
    return -1;
}

/* --------------------------------------------------------------------- status */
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

int bk_ctl_fault(bhukampa_shm_t *shm, uint32_t magic, uint32_t fault)
{
    if (magic != BHUKAMPA_CTL_MAGIC || fault > BHUKAMPA_FAULT_STORM_OFF) {
        return EINVAL;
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
