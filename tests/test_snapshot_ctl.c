/*
 * test_snapshot_ctl.c - JSON snapshot validity, truncation safety and the
 * validated control operations behind DCMD_BHUKAMPA_*.
 * Works on a private in-memory vault, no shared memory or daemons needed.
 */
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <unistd.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bhukampa_proto.h"
#include "bhukampa_shm.h"
#include "bk_snapshot.h"
#include "quorum.h"
#include "rt_util.h"
#include "sha256.h"

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failed++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                    \
    } while (0)

/* ----------------------------------------------- strict JSON validator (RFC 8259) */
typedef struct { const char *p; int depth; } jv_t;

static void jv_ws(jv_t *v) { while (*v->p == ' ' || *v->p == '\n' || *v->p == '\t' || *v->p == '\r') v->p++; }
static int jv_value(jv_t *v);

static int jv_string(jv_t *v)
{
    if (*v->p != '"') return 0;
    v->p++;
    while (*v->p && *v->p != '"') {
        unsigned char c = (unsigned char)*v->p;
        if (c < 0x20) return 0;
        if (c == '\\') {
            v->p++;
            if (!strchr("\"\\/bfnrtu", *v->p) || !*v->p) return 0;
            if (*v->p == 'u') {
                for (int i = 1; i <= 4; i++) {
                    if (!((v->p[i] >= '0' && v->p[i] <= '9') || (v->p[i] >= 'a' && v->p[i] <= 'f') ||
                          (v->p[i] >= 'A' && v->p[i] <= 'F'))) return 0;
                }
                v->p += 4;
            }
        }
        v->p++;
    }
    if (*v->p != '"') return 0;
    v->p++;
    return 1;
}

static int jv_number(jv_t *v)
{
    const char *s = v->p;
    if (*v->p == '-') v->p++;
    if (*v->p == '0') v->p++;
    else if (*v->p >= '1' && *v->p <= '9') while (*v->p >= '0' && *v->p <= '9') v->p++;
    else return 0;
    if (*v->p == '.') {
        v->p++;
        if (!(*v->p >= '0' && *v->p <= '9')) return 0;
        while (*v->p >= '0' && *v->p <= '9') v->p++;
    }
    if (*v->p == 'e' || *v->p == 'E') {
        v->p++;
        if (*v->p == '+' || *v->p == '-') v->p++;
        if (!(*v->p >= '0' && *v->p <= '9')) return 0;
        while (*v->p >= '0' && *v->p <= '9') v->p++;
    }
    return v->p > s;
}

static int jv_value(jv_t *v)
{
    if (++v->depth > 16) return 0;
    jv_ws(v);
    int ok = 0;
    if (*v->p == '{') {
        v->p++;
        jv_ws(v);
        if (*v->p == '}') { v->p++; ok = 1; }
        else for (;;) {
            jv_ws(v);
            if (!jv_string(v)) break;
            jv_ws(v);
            if (*v->p++ != ':') break;
            if (!jv_value(v)) break;
            jv_ws(v);
            if (*v->p == ',') { v->p++; continue; }
            if (*v->p == '}') { v->p++; ok = 1; }
            break;
        }
    } else if (*v->p == '[') {
        v->p++;
        jv_ws(v);
        if (*v->p == ']') { v->p++; ok = 1; }
        else for (;;) {
            if (!jv_value(v)) break;
            jv_ws(v);
            if (*v->p == ',') { v->p++; continue; }
            if (*v->p == ']') { v->p++; ok = 1; }
            break;
        }
    } else if (*v->p == '"') {
        ok = jv_string(v);
    } else if (!strncmp(v->p, "true", 4)) { v->p += 4; ok = 1; }
    else if (!strncmp(v->p, "false", 5)) { v->p += 5; ok = 1; }
    else if (!strncmp(v->p, "null", 4)) { v->p += 4; ok = 1; }
    else ok = jv_number(v);
    v->depth--;
    return ok;
}

static int json_valid(const char *s)
{
    jv_t v = { s, 0 };
    if (!jv_value(&v)) return 0;
    jv_ws(&v);
    return *v.p == '\0';
}

/* The validator itself must reject bad input, or the tests below prove nothing. */
static void test_validator(void)
{
    printf("[validator] self-check\n");
    CHECK(json_valid("{\"a\":[1,2.5e-3,-0.1,true,null],\"b\":{\"c\":\"x\\n\\u00e9\"}}"));
    CHECK(json_valid("[]") && json_valid("{}") && json_valid(" 0 "));
    CHECK(!json_valid("{\"a\":1,}") && !json_valid("{\"a\":}") && !json_valid("[1 2]"));
    CHECK(!json_valid("{\"a\":nan}") && !json_valid("{\"a\":inf}") && !json_valid("{a:1}"));
    CHECK(!json_valid("{\"a\":01}") && !json_valid("\"unterminated") && !json_valid("{\"a\":1} x"));
    CHECK(!json_valid("\"bad\tctl\"") && !json_valid(""));
}

static bhukampa_shm_t *make_vault(void)
{
    bhukampa_shm_t *s = calloc(1, sizeof(*s));
    s->magic = BHUKAMPA_SHM_MAGIC;
    s->version = BHUKAMPA_SHM_VERSION;
    return s;
}

static void fill_vault(bhukampa_shm_t *s)
{
    quorum_t q;
    quorum_events_t ev;
    quorum_reset(&q, SCENARIO_GORKHA_2015);
    ev.n = 0;
    quorum_on_trigger(&q, 0, BHUKAMPA_TRIG_ONSET, 2.6, 2.8, 0.3, 0, 0, &ev);
    quorum_on_trigger(&q, 1, BHUKAMPA_TRIG_ONSET, 9.6, 9.8, 0.1, 0, 0, &ev);
    for (int i = 0; i < ev.n; i++) {
        bhukampa_ledger_append(&s->ledger, 1000u + (uint64_t)i, ev.ev[i].code, ev.ev[i].summary);
    }
    quorum_export(&q, &s->alert, 9.8);
    s->alert.last_update_ns = rt_now_ns();
    s->mesh.scenario_time_s = 9.8;
    s->mesh.frame_idx = 980;
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        bhukampa_station_state_t *st = &s->mesh.stations[k];
        st->accel_g = 0.001f * (float)k;
        st->sta_lta_ratio = 1.5f;
        st->triggered = (k < 2);
        st->trigger_time_s = k < 2 ? 2.6 + 7.0 * k : 0.0;
        for (int i = 0; i < 200; i++) {
            st->ring_g[st->ring_count % BHUKAMPA_RING_SAMPLES] = 0.0001f * (float)i;
            st->ring_count++;
        }
        st->last_heartbeat_ns = rt_now_ns();
    }
    rt_record_latency_us(&s->stats.v, 120);
    rt_record_latency_us(&s->stats.v, 450);
    rt_record_latency_us(&s->detect_stats.v, 90);
    s->stats.v.supervisor_restarts = 2;
}

static void test_documents(void)
{
    printf("[json] status / mesh / stats / ledger validity\n");
    bhukampa_shm_t *s = make_vault();
    fill_vault(s);
    char *buf = malloc(BK_JSON_LEDGER_MAX);

    size_t n = bk_json_status(s, buf, BK_JSON_STATUS_MAX);
    CHECK(!bk_json_truncated() && n == strlen(buf) && json_valid(buf));
    CHECK(strstr(buf, "\"tier_name\":\"REGIONAL_ALERT\"") != NULL);
    CHECK(strstr(buf, "\"alert_id\":1") && strstr(buf, "\"dispatch_count\":1"));
    CHECK(strstr(buf, "\"s_wave_eta_s\"") && strstr(buf, "\"TUTH\"") && strstr(buf, "\"PATAN\""));
    CHECK(strstr(buf, "\"supervisor_restarts\":2") && strstr(buf, "\"runtime\":\"host-posix-sim\""));
    CHECK(strstr(buf, "not a certified life-safety system") != NULL);
    CHECK(strstr(buf, "\"valid\":true") != NULL);

    n = bk_json_mesh(s, buf, BK_JSON_MESH_MAX);
    CHECK(!bk_json_truncated() && n == strlen(buf) && json_valid(buf));
    CHECK(strstr(buf, "\"NP-GRK\"") && strstr(buf, "\"NP-HTD\"") && strstr(buf, "\"ring_g\":["));
    CHECK(n < BK_JSON_MESH_MAX);

    n = bk_json_stats(s, buf, BK_JSON_STATS_MAX);
    CHECK(!bk_json_truncated() && n == strlen(buf) && json_valid(buf));
    CHECK(strstr(buf, "\"detect_to_quorum\":{\"count\":2") && strstr(buf, "\"sample_to_detect\":{\"count\":1"));
    CHECK(strstr(buf, "\"p99_us\":450") != NULL && strstr(buf, "\"p95_us\":450") != NULL);
    {
        bhukampa_latency_stats_t *w = calloc(1, sizeof(*w));
        for (uint32_t i = 1; i <= 100; i++) rt_record_latency_us(w, i);
        CHECK(rt_latency_percentile_us(w, 50) == 50 && rt_latency_percentile_us(w, 95) == 95);
        CHECK(rt_latency_percentile_us(w, 99) == 99 && rt_latency_percentile_us(w, 100) == 100);
        CHECK(rt_latency_percentile_us(w, 0) == 0 && rt_latency_percentile_us(w, 101) == 0);
        bhukampa_latency_stats_t *z = calloc(1, sizeof(*z));
        CHECK(rt_latency_percentile_us(z, 95) == 0);
        free(w); free(z);
    }

    n = bk_json_ledger(s, buf, BK_JSON_LEDGER_MAX);
    CHECK(!bk_json_truncated() && n == strlen(buf) && json_valid(buf));
    CHECK(strstr(buf, "\"chain_ok\":true") && strstr(buf, "\"first_bad_position\":0"));
    CHECK(strstr(buf, "\"event\":\"TRIGGER\"") && strstr(buf, "\"event\":\"ALERT_DISPATCHED\""));

    /* Tamper with a retained entry: chain_ok flips and the position is reported. */
    s->ledger.entries[1].summary[0] ^= 0x20;
    n = bk_json_ledger(s, buf, BK_JSON_LEDGER_MAX);
    CHECK(json_valid(buf) && strstr(buf, "\"chain_ok\":false") && strstr(buf, "\"first_bad_position\":2"));

    /* Hostile summary bytes are escaped, never emitted raw. */
    bhukampa_shm_t *t = make_vault();
    bhukampa_ledger_append(&t->ledger, 1, EVT_RESET, "quote\" back\\ nl\n tab\t ctl\x01 hi\xc3\xa9");
    bk_json_ledger(t, buf, BK_JSON_LEDGER_MAX);
    CHECK(json_valid(buf) && strstr(buf, "\"chain_ok\":true"));

    /* A completely empty vault still yields valid documents. */
    bhukampa_shm_t *e = make_vault();
    CHECK(bk_json_status(e, buf, BK_JSON_STATUS_MAX) > 0 && json_valid(buf));
    CHECK(strstr(buf, "\"tier_name\":\"NOMINAL\"") && strstr(buf, "\"valid\":false"));
    CHECK(bk_json_mesh(e, buf, BK_JSON_MESH_MAX) > 0 && json_valid(buf));
    CHECK(bk_json_stats(e, buf, BK_JSON_STATS_MAX) > 0 && json_valid(buf));
    CHECK(bk_json_ledger(e, buf, BK_JSON_LEDGER_MAX) > 0 && json_valid(buf));

    /* NaN / inf in shared memory must not leak into the JSON. */
    s->alert.triangulated_lat = NAN;
    s->mesh.stations[0].filtered_g = INFINITY;
    bk_json_status(s, buf, BK_JSON_STATUS_MAX);
    CHECK(json_valid(buf));
    bk_json_mesh(s, buf, BK_JSON_MESH_MAX);
    CHECK(json_valid(buf));

    free(buf); free(s); free(t); free(e);
}

static void test_truncation(void)
{
    printf("[json] truncation safety\n");
    bhukampa_shm_t *s = make_vault();
    fill_vault(s);
    char guard[600];
    memset(guard, 'G', sizeof(guard));
    size_t caps[] = { 1, 2, 17, 100, 255 };
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
        size_t cap = caps[i];
        char *b = guard + 64;
        memset(guard, 'G', sizeof(guard));
        size_t n = bk_json_status(s, b, cap);
        CHECK(bk_json_truncated());
        CHECK(n < cap && b[n] == '\0' && strlen(b) == n);
        for (size_t k = 0; k < 64; k++) CHECK(guard[k] == 'G');              /* no underflow */
        for (size_t k = cap; k < 64; k++) CHECK(b[k] == 'G');                 /* no overflow */
    }
    char big[BK_JSON_LEDGER_MAX];
    bk_json_ledger(s, big, 300);
    CHECK(bk_json_truncated() && strlen(big) < 300);
    bk_json_ledger(s, big, sizeof(big));
    CHECK(!bk_json_truncated());   /* the flag resets on every call */
    CHECK(bk_json_status(s, NULL, 0) == 0);
    free(s);
}

static volatile sig_atomic_t g_usr1;
static void on_usr1(int sig) { (void)sig; g_usr1++; }

static void test_ctl_ops(void)
{
    printf("[ctl] validated control operations\n");
    bhukampa_shm_t *s = make_vault();
    uint64_t g0;

    CHECK(bk_ctl_reset(s) == 0 && s->control.reset_generation == 1);
    CHECK(bk_ctl_reset(s) == 0 && s->control.reset_generation == 2);
    CHECK((s->control.seq & 1u) == 0);          /* seqlock left stable */

    g0 = s->generation;
    CHECK(bk_ctl_scenario(s, BHUKAMPA_CTL_MAGIC, SCENARIO_TRUCK_NOISE) == 0);
    CHECK(s->control.scenario == SCENARIO_TRUCK_NOISE && s->control.scenario_generation == 1);
    CHECK(s->generation == g0 + 1);

    /* Rejected input changes nothing. */
    g0 = s->generation;
    CHECK(bk_ctl_scenario(s, 0xDEADBEEFu, SCENARIO_QUIET) == EINVAL);
    CHECK(bk_ctl_scenario(s, BHUKAMPA_CTL_MAGIC, SCENARIO_COUNT) == EINVAL);
    CHECK(bk_ctl_scenario(s, BHUKAMPA_CTL_MAGIC, 0xFFFFFFFFu) == EINVAL);
    CHECK(s->control.scenario == SCENARIO_TRUCK_NOISE && s->control.scenario_generation == 1);

    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, BHUKAMPA_FAULT_SENSOR_BLACKOUT) == 0);
    CHECK(s->control.fault == BHUKAMPA_FAULT_SENSOR_BLACKOUT && s->control.fault_generation == 1);
    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, BHUKAMPA_FAULT_MAX + 1) == EINVAL);
    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, 0xFFFFFFFFu) == EINVAL);
    CHECK(bk_ctl_fault(s, 0u, BHUKAMPA_FAULT_NONE) == EINVAL);
    CHECK(s->control.fault == BHUKAMPA_FAULT_SENSOR_BLACKOUT && s->control.fault_generation == 1);
    CHECK(s->generation == g0 + 1);             /* only the one accepted fault bumped it */

    /* Supervisor-mediated faults: without a supervisor they are refused and change nothing. */
    g0 = s->generation;
    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, BHUKAMPA_FAULT_STORM_PROTECTED) == ESRCH);
    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, BHUKAMPA_FAULT_KILL_QUORUMD) == ESRCH);
    CHECK(s->control.fault == BHUKAMPA_FAULT_SENSOR_BLACKOUT && s->control.fault_generation == 1);
    CHECK(atomic_load(&s->recovery.request) == BHUKAMPA_REQ_NONE && s->generation == g0);

    /* With a live "supervisor" (this process, SIGUSR1 handled) the request is posted once. */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);   /* signal() is one-shot under strict POSIX feature macros */
    atomic_store(&s->recovery.supervisor_pid, (uint32_t)getpid());
    g_usr1 = 0;
    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, BHUKAMPA_FAULT_KILL_DETECTD) == 0);
    CHECK(atomic_load(&s->recovery.request) == BHUKAMPA_REQ_KILL_DETECTD && g_usr1 == 1);
    CHECK(s->control.fault == BHUKAMPA_FAULT_SENSOR_BLACKOUT && s->control.fault_generation == 1); /* one-shot */
    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, BHUKAMPA_FAULT_KILL_QUORUMD) == EBUSY);   /* one pending */
    CHECK(g_usr1 == 1);
    atomic_store(&s->recovery.request, BHUKAMPA_REQ_NONE);
    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, BHUKAMPA_FAULT_STORM_PROTECTED) == 0);
    CHECK(atomic_load(&s->recovery.request) == BHUKAMPA_REQ_STORM_PROTECTED);
    CHECK(s->control.fault == BHUKAMPA_FAULT_STORM_PROTECTED && s->control.fault_generation == 2);
    atomic_store(&s->recovery.request, BHUKAMPA_REQ_NONE);
    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, BHUKAMPA_FAULT_STORM_BESTEFFORT) == 0);
    CHECK(atomic_load(&s->recovery.request) == BHUKAMPA_REQ_STORM_UNPROTECTED);
    atomic_store(&s->recovery.request, BHUKAMPA_REQ_NONE);
    CHECK(bk_ctl_fault(s, BHUKAMPA_CTL_MAGIC, BHUKAMPA_FAULT_STORM_OFF) == 0);
    CHECK(atomic_load(&s->recovery.request) == BHUKAMPA_REQ_STORM_OFF);
    atomic_store(&s->recovery.request, BHUKAMPA_REQ_NONE);
    atomic_store(&s->recovery.supervisor_pid, 0u);

    /* Host socket request decoding. */
    bk_host_req_t r = { BHUKAMPA_CTL_MAGIC, BK_HOST_CMD_SCENARIO, SCENARIO_QUIET };
    CHECK(bk_host_apply(s, &r) == 0 && s->control.scenario == SCENARIO_QUIET);
    r.cmd = 99;
    CHECK(bk_host_apply(s, &r) == EINVAL);
    r.cmd = BK_HOST_CMD_RESET; r.magic = 1;
    CHECK(bk_host_apply(s, &r) == EINVAL);

    /* Names. */
    CHECK(bk_parse_scenario("gorkha") == SCENARIO_GORKHA_2015 && bk_parse_scenario("local") == SCENARIO_KATHMANDU_LOCAL);
    CHECK(bk_parse_scenario("truck") == SCENARIO_TRUCK_NOISE && bk_parse_scenario("quiet") == SCENARIO_QUIET);
    CHECK(bk_parse_scenario("nope") == -1 && bk_parse_scenario(NULL) == -1 && bk_parse_scenario("") == -1);
    CHECK(bk_parse_fault("blackout") == BHUKAMPA_FAULT_SENSOR_BLACKOUT && bk_parse_fault("storm-off") == BHUKAMPA_FAULT_STORM_OFF);
    CHECK(bk_parse_fault("kill-detectd") == BHUKAMPA_FAULT_KILL_DETECTD && bk_parse_fault("kill-quorumd") == BHUKAMPA_FAULT_KILL_QUORUMD);
    CHECK(bk_parse_fault("storm") == -1 && bk_parse_fault(NULL) == -1);
    for (int t = 0; t <= 3; t++) CHECK(strcmp(bk_tier_name((uint32_t)t), "UNKNOWN") != 0);
    CHECK(!strcmp(bk_tier_name(9), "UNKNOWN") && !strcmp(bk_event_name(0), "UNKNOWN"));

    /* GET_STATS reply. */
    fill_vault(s);
    bhukampa_stats_reply_t st;
    bk_get_stats(s, &st);
    CHECK(st.sample_count == 2 && st.min_us == 120 && st.max_us == 450 && st.p99_us == 450);
    CHECK(st.supervisor_restarts == 2);
    free(s);
}

static void test_seqlock_repair(void)
{
    printf("[seqlock] dead-writer handling\n");
    bhukampa_shm_t *s = make_vault();
    fill_vault(s);
    /* A writer killed inside shm_write_begin()/end() leaves the counter odd. */
    shm_write_begin(&s->alert.seq);
    CHECK((s->alert.seq & 1u) == 1u);
    bhukampa_alert_state_t a;
    shm_snapshot(&a, &s->alert, sizeof(a), &s->alert.seq);   /* must return, not hang */
    CHECK(a.alert_id == 1);
    char *buf = malloc(BK_JSON_STATUS_MAX);
    bk_json_status(s, buf, BK_JSON_STATUS_MAX);              /* readers survive a dead writer */
    CHECK(json_valid(buf));
    free(buf);
    CHECK(shm_repair_seq(&s->alert.seq) == 1);
    CHECK((s->alert.seq & 1u) == 0 && shm_repair_seq(&s->alert.seq) == 0);
    free(s);
}

/* ------------------------------------------------------------ bridge frames */
static int lastcmd, lastarg, ctl_calls, ctl_rc;
static int fake_ctl(uint32_t cmd, uint32_t arg) { lastcmd = (int)cmd; lastarg = (int)arg; ctl_calls++; return ctl_rc; }

static int parse(const char *line, bk_cmd_t *c) { return bk_parse_command(line, strlen(line), c); }

static void test_commands(void)
{
    printf("[bridge] command parser\n");
    bk_cmd_t c;
    CHECK(parse("{\"cmd\":\"reset\"}", &c) == 0 && c.kind == BK_CMD_RESET && c.ctl_cmd == BK_HOST_CMD_RESET);
    CHECK(parse("{\"cmd\":\"scenario\",\"value\":\"gorkha\"}", &c) == 0 && c.kind == BK_CMD_SCENARIO && c.arg == SCENARIO_GORKHA_2015);
    CHECK(parse(" { \"value\" : \"truck\" , \"cmd\" : \"scenario\" } ", &c) == 0 && c.arg == SCENARIO_TRUCK_NOISE);
    CHECK(parse("{\"cmd\":\"storm\",\"active\":true}", &c) == 0 && c.kind == BK_CMD_STORM && c.arg == BHUKAMPA_FAULT_STORM_PROTECTED);
    CHECK(parse("{\"cmd\":\"storm\",\"active\":true,\"mode\":\"best-effort\"}", &c) == 0 && c.arg == BHUKAMPA_FAULT_STORM_BESTEFFORT);
    CHECK(parse("{\"cmd\":\"storm\",\"active\":true,\"mode\":\"unprotected\"}", &c) == 0 && c.arg == BHUKAMPA_FAULT_STORM_BESTEFFORT);
    CHECK(parse("{\"cmd\":\"storm\",\"active\":true,\"mode\":\"protected\"}", &c) == 0 && c.arg == BHUKAMPA_FAULT_STORM_PROTECTED);
    CHECK(parse("{\"cmd\":\"storm\",\"active\":false}", &c) == 0 && c.arg == BHUKAMPA_FAULT_STORM_OFF);
    CHECK(parse("{\"cmd\":\"kill\",\"target\":\"detectd\"}", &c) == 0 && c.kind == BK_CMD_KILL && c.arg == BHUKAMPA_FAULT_KILL_DETECTD);
    CHECK(parse("{\"cmd\":\"kill\",\"target\":\"quorumd\"}", &c) == 0 && c.arg == BHUKAMPA_FAULT_KILL_QUORUMD);

    /* Everything else is rejected. */
    const char *bad[] = {
        "", "{}", "[]", "null", "{\"cmd\":1}", "{\"cmd\":\"nope\"}", "{\"cmd\":\"reset\",\"x\":1}",
        "{\"cmd\":\"reset\"} trailing", "{\"cmd\":\"reset\",\"cmd\":\"reset\"}",
        "{\"cmd\":\"scenario\"}", "{\"cmd\":\"scenario\",\"value\":\"mars\"}", "{\"cmd\":\"scenario\",\"value\":3}",
        "{\"cmd\":\"storm\"}", "{\"cmd\":\"storm\",\"active\":\"yes\"}", "{\"cmd\":\"storm\",\"active\":true,\"mode\":\"x\"}",
        "{\"cmd\":\"storm\",\"active\":false,\"mode\":\"protected\"}", "{\"cmd\":\"storm\",\"active\":true,\"mode\":5}",
        "{\"cmd\":\"kill\"}", "{\"cmd\":\"kill\",\"target\":\"seismorm\"}", "{\"cmd\":\"kill\",\"target\":\"supervisord\"}",
        "{\"cmd\":\"kill\",\"target\":\"../../bin/sh\"}", "{\"cmd\":\"re\\u0073et\"}", "{\"cmd\":\"reset\"",
        "{\"cmd\":\"reset\",}", "{'cmd':'reset'}", "{\"a\":1,\"b\":2,\"c\":3,\"d\":4,\"e\":5,\"f\":6,\"g\":7,\"cmd\":\"reset\"}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(parse(bad[i], &c) == EINVAL);
    }
    char big[400];
    memset(big, ' ', sizeof(big));
    memcpy(big, "{\"cmd\":\"reset\"}", 15);
    CHECK(bk_parse_command(big, 257, &c) == EINVAL);          /* over the 256-byte cap */
    CHECK(bk_parse_command(NULL, 5, &c) == EINVAL);
    CHECK(bk_parse_command("{\"cmd\":\"reset\"}", 0, &c) == EINVAL);
    /* Length, not NUL, bounds the scan (no overread past len). */
    CHECK(bk_parse_command("{\"cmd\":\"reset\"}garbage", 15, &c) == 0);

    /* Execution + acknowledgement. */
    char reply[256];
    ctl_calls = 0; ctl_rc = 0;
    const char *ln = "{\"cmd\":\"kill\",\"target\":\"quorumd\"}";
    size_t n = bk_run_command(ln, strlen(ln), fake_ctl, reply, sizeof(reply));
    CHECK(n == strlen(reply) && reply[n - 1] == '\n' && ctl_calls == 1);
    CHECK(lastcmd == BK_HOST_CMD_FAULT && lastarg == BHUKAMPA_FAULT_KILL_QUORUMD);
    reply[n - 1] = '\0';
    CHECK(json_valid(reply) && strstr(reply, "\"ok\":true") != NULL && strstr(reply, "\"type\":\"ack\"") != NULL);
    ctl_rc = ESRCH;
    n = bk_run_command(ln, strlen(ln), fake_ctl, reply, sizeof(reply));
    reply[n - 1] = '\0';
    CHECK(json_valid(reply) && strstr(reply, "\"ok\":false") != NULL && ctl_calls == 2);
    ln = "{\"cmd\":\"kill\",\"target\":\"init\"}";
    n = bk_run_command(ln, strlen(ln), fake_ctl, reply, sizeof(reply));
    reply[n - 1] = '\0';
    CHECK(json_valid(reply) && strstr(reply, "\"ok\":false") != NULL && ctl_calls == 2);   /* never reached ctl */
}

static const char *find_sub(const char *h, const char *needle) { return strstr(h, needle); }

static void test_bridge_frames(void)
{
    printf("[bridge] hello and frames\n");
    bhukampa_shm_t *s = make_vault();
    fill_vault(s);
    char *hello = malloc(BK_JSON_HELLO_MAX);
    char *frame = malloc(BK_JSON_FRAME_MAX);
    size_t hn = bk_json_hello(s, hello, BK_JSON_HELLO_MAX);
    CHECK(hn > 0 && hn < BK_JSON_HELLO_MAX && hello[hn] == '\0' && !bk_json_truncated());
    CHECK(hello[hn - 1] == '\n');
    hello[hn - 1] = '\0';
    CHECK(json_valid(hello) && strstr(hello, "\"type\":\"hello\"") != NULL);
    CHECK(strstr(hello, "NP-KTM") != NULL && strstr(hello, "host-posix-sim") != NULL);

    bk_bridge_state_t st;
    bk_bridge_init(&st);
    uint64_t now = rt_now_ns();
    size_t fn = bk_json_frame(&st, s, now, frame, BK_JSON_FRAME_MAX);
    CHECK(fn > 0 && frame[fn - 1] == '\n' && !bk_json_truncated());
    frame[fn - 1] = '\0';
    CHECK(json_valid(frame) && strstr(frame, "\"type\":\"frame\"") != NULL && strstr(frame, "\"seq\":0,") != NULL);
    /* 200 samples were produced but the ring only retains the last 128: the first frame
       is a flagged catch-up from index 72, never silently padded. */
    CHECK(find_sub(frame, "\"first_index\":72") != NULL && find_sub(frame, "\"gap\":true") != NULL);
    CHECK(find_sub(frame, "\"ledger_tail\"") != NULL && find_sub(frame, "\"chain_ok\":true") != NULL);
    CHECK(st.last_ring[0] == 200 && st.last_ring[4] == 200);

    /* Next frame carries only the 5 new samples, tagged with the right absolute index. */
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        bhukampa_station_state_t *m = &s->mesh.stations[k];
        for (int i = 0; i < 5; i++) { m->ring_g[m->ring_count % BHUKAMPA_RING_SAMPLES] = 0.5f; m->ring_count++; }
    }
    fn = bk_json_frame(&st, s, now + 50000000ull, frame, BK_JSON_FRAME_MAX);
    frame[fn - 1] = '\0';
    CHECK(json_valid(frame) && strstr(frame, "\"seq\":1,") != NULL);
    CHECK(find_sub(frame, "\"first_index\":200") != NULL && find_sub(frame, "\"samples\":[0.50000,0.50000,0.50000,0.50000,0.50000]") != NULL);
    CHECK(find_sub(frame, "\"gap\":true") == NULL && find_sub(frame, "\"restart\":true") == NULL);

    /* Supervisor flags surface as storm state / mode. */
    CHECK(find_sub(frame, "\"storm_mode\":\"off\"") != NULL && find_sub(frame, "\"storm_active\":false") != NULL);
    atomic_store(&s->recovery.flags, BHUKAMPA_SUP_STORM_ACTIVE);
    fn = bk_json_frame(&st, s, now + 60000000ull, frame, BK_JSON_FRAME_MAX);
    frame[fn - 1] = '\0';
    CHECK(find_sub(frame, "\"storm_mode\":\"protected\"") != NULL && find_sub(frame, "\"storm_active\":true") != NULL);
    atomic_store(&s->recovery.flags, BHUKAMPA_SUP_STORM_ACTIVE | BHUKAMPA_SUP_STORM_UNPROT | BHUKAMPA_SUP_BEST_EFFORT);
    fn = bk_json_frame(&st, s, now + 70000000ull, frame, BK_JSON_FRAME_MAX);
    frame[fn - 1] = '\0';
    CHECK(json_valid(frame) && find_sub(frame, "\"storm_mode\":\"unprotected\"") != NULL &&
          find_sub(frame, "\"best_effort_mode\":true") != NULL);
    atomic_store(&s->recovery.flags, 0u);
    /* The sample window above advanced by one frame each; resync expectations. */
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) CHECK(st.last_ring[k] == s->mesh.stations[k].ring_count);

    /* A reader that fell behind by more than the ring sees a flagged gap, not stale data. */
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) s->mesh.stations[k].ring_count += BHUKAMPA_RING_SAMPLES + 10;
    fn = bk_json_frame(&st, s, now + 100000000ull, frame, BK_JSON_FRAME_MAX);
    CHECK(fn > 0 && !bk_json_truncated());
    frame[fn - 1] = '\0';
    CHECK(json_valid(frame) && find_sub(frame, "\"gap\":true") != NULL);

    /* Scenario reset restarts the sample counter: flagged restart from index 0. */
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) s->mesh.stations[k].ring_count = 3;
    fn = bk_json_frame(&st, s, now + 150000000ull, frame, BK_JSON_FRAME_MAX);
    frame[fn - 1] = '\0';
    CHECK(json_valid(frame) && find_sub(frame, "\"restart\":true") != NULL && find_sub(frame, "\"first_index\":0") != NULL);

    /* A tampered ledger is reported by the frame's chain flag after the cache refresh. */
    s->ledger.entries[0].summary[0] ^= 0x20;
    fn = bk_json_frame(&st, s, now + 1000000000ull, frame, BK_JSON_FRAME_MAX);
    frame[fn - 1] = '\0';
    CHECK(json_valid(frame) && find_sub(frame, "\"chain_ok\":false") != NULL);

    /* Too-small buffers fail closed. */
    char tiny[64];
    size_t tn = bk_json_frame(&st, s, now + 2000000000ull, tiny, sizeof(tiny));
    CHECK(tn == 0 || tiny[tn] == '\0');
    CHECK(bk_json_truncated());

    free(hello);
    free(frame);
    free(s);
}

int main(void)
{
    printf("test_snapshot_ctl (runtime: %s)\n", rt_runtime_name());
    test_validator();
    test_documents();
    test_truncation();
    test_ctl_ops();
    test_seqlock_repair();
    test_commands();
    test_bridge_frames();
    printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
