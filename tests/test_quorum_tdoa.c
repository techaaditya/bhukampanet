/*
 * test_quorum_tdoa.c - causal quorum, false-alarm rejection, TDOA accuracy and
 * full DSP -> quorum replays of the synthetic scenarios.
 * Run from the repository root (needs the scenario .bin files).
 *
 * Everything printed here comes from the synthetic scenarios on a host
 * (runtime: host-posix-sim). Timing is scenario time, not wall-clock latency.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bhukampa_proto.h"
#include "dsp.h"
#include "quorum.h"
#include "rt_util.h"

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

enum { GRK = BHUKAMPA_STN_GRK, NWK = BHUKAMPA_STN_NWK, KTM = BHUKAMPA_STN_KTM,
       DHK = BHUKAMPA_STN_DHK, HTD = BHUKAMPA_STN_HTD };

/* ----------------------------------------------------------------- scenarios */
typedef struct {
    bhukampa_scenario_header_t hdr;
    float *samples;
} scenario_t;

static int load_scenario(const char *file, scenario_t *sc)
{
    char path[256];
    snprintf(path, sizeof(path), "data/scenarios/%s", file);
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "cannot open %s (run from the repo root)\n", path);
        return -1;
    }
    if (fread(&sc->hdr, sizeof(sc->hdr), 1, fp) != 1 ||
        sc->hdr.magic != BHUKAMPA_SCENARIO_MAGIC ||
        sc->hdr.num_stations != BHUKAMPA_NUM_STATIONS) {
        fclose(fp);
        return -1;
    }
    size_t n = (size_t)sc->hdr.num_frames * BHUKAMPA_NUM_STATIONS;
    sc->samples = malloc(n * sizeof(float));
    if (!sc->samples || fread(sc->samples, sizeof(float), n, fp) != n) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

/* ------------------------------------------------------------ replay harness */
typedef struct {
    double   t_first_trig, t_regional, t_confirmed;   /* scenario seconds, -1 = never */
    int      first_station;                           /* first ONSET, -1 */
    int      regional_station, confirmed_station;     /* station whose onset caused it */
    double   eta_at_regional[BHUKAMPA_NUM_FACILITIES];
    quorum_fix_t fix_at_confirmed;
    quorum_fix_t fix_final;
    int      have_fix_confirmed;
    int      noise_events, trigger_events, dispatch_events, lock_events;
    int      max_tier;
    quorum_t q;
} replay_t;

typedef void (*replay_hook_t)(void *ctx, const quorum_t *q, double now_s);

static void replay(const scenario_t *sc, replay_t *r, replay_hook_t hook, void *ctx)
{
    dsp_station_t d[BHUKAMPA_NUM_STATIONS];
    memset(r, 0, sizeof(*r));
    r->t_first_trig = r->t_regional = r->t_confirmed = -1.0;
    r->first_station = r->regional_station = r->confirmed_station = -1;
    quorum_reset(&r->q, sc->hdr.scenario_id);
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        dsp_init(&d[k]);
    }

    for (uint32_t i = 0; i < sc->hdr.num_frames; i++) {
        double now = (double)i / BHUKAMPA_SAMPLE_RATE_HZ;
        for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
            dsp_result_t res;
            quorum_events_t ev;
            ev.n = 0;
            dsp_process_sample(&d[k], sc->samples[(size_t)i * BHUKAMPA_NUM_STATIONS + (size_t)k], &res);
            uint32_t flags = 0;
            if (res.events & DSP_EVT_TRIGGER)   flags |= BHUKAMPA_TRIG_ONSET;
            if (res.events & DSP_EVT_PD_UPDATE) flags |= BHUKAMPA_TRIG_PD_UPDATE;
            if (!flags) {
                continue;
            }
            uint32_t prev_tier = r->q.tier;
            double onset = (double)res.onset_sample / BHUKAMPA_SAMPLE_RATE_HZ;
            quorum_on_trigger(&r->q, (uint32_t)k, flags, onset, now, res.peak_g,
                              res.pd_cm, res.tau_c_s, &ev);
            for (int e = 0; e < ev.n; e++) {
                switch (ev.ev[e].code) {
                case EVT_NOISE_REJECTED:   r->noise_events++; break;
                case EVT_TRIGGER:          r->trigger_events++; break;
                case EVT_ALERT_DISPATCHED: r->dispatch_events++; break;
                case EVT_QUORUM_LOCK:      r->lock_events++; break;
                default: break;
                }
            }
            if ((flags & BHUKAMPA_TRIG_ONSET) && r->first_station < 0) {
                r->first_station = k;
                r->t_first_trig = now;
            }
            if (prev_tier < TIER_REGIONAL_ALERT && r->q.tier >= TIER_REGIONAL_ALERT) {
                r->t_regional = now;
                r->regional_station = k;
                for (int f = 0; f < BHUKAMPA_NUM_FACILITIES; f++) {
                    r->eta_at_regional[f] = quorum_facility_eta_s(&r->q, f, now);
                }
            }
            if (prev_tier < TIER_CONFIRMED_QUAKE && r->q.tier >= TIER_CONFIRMED_QUAKE) {
                r->t_confirmed = now;
                r->confirmed_station = k;
                r->fix_at_confirmed = r->q.fix;
                r->have_fix_confirmed = r->q.have_fix;
            }
        }
        quorum_events_t ev;
        ev.n = 0;
        quorum_tick(&r->q, now, &ev);
        for (int e = 0; e < ev.n; e++) {
            if (ev.ev[e].code == EVT_NOISE_REJECTED) {
                r->noise_events++;
            }
        }
        if ((int)r->q.tier > r->max_tier) {
            r->max_tier = (int)r->q.tier;
        }
        if (hook) {
            hook(ctx, &r->q, now);
        }
    }
    r->fix_final = r->q.fix;
}

static double err_km(const quorum_fix_t *f, double lat, double lon)
{
    return quorum_haversine_km(f->lat_deg, f->lon_deg, lat, lon);
}

/* ---------------------------------------------------------- unit-level tests */
static void test_geometry(void)
{
    printf("[geometry] cone windows and noise timeouts\n");
    for (int i = 0; i < BHUKAMPA_NUM_STATIONS; i++) {
        CHECK(quorum_station_dist_km(i, i) == 0.0);
        for (int j = 0; j < BHUKAMPA_NUM_STATIONS; j++) {
            CHECK(fabs(quorum_station_dist_km(i, j) - quorum_station_dist_km(j, i)) < 1e-12);
            CHECK(fabs(quorum_cone_window_s(i, j) -
                       (quorum_station_dist_km(i, j) / 5.2 + 1.5)) < 1e-12);
        }
        CHECK(quorum_noise_timeout_s(i) >= QUORUM_NOISE_TIMEOUT_S);
    }
    /* The station table's local km offsets agree with a haversine of lat/lon. */
    for (int i = 0; i < BHUKAMPA_NUM_STATIONS; i++) {
        double h = quorum_haversine_km(BHUKAMPA_REF_LAT_DEG, BHUKAMPA_REF_LON_DEG,
                                       BHUKAMPA_STATIONS[i].lat_deg, BHUKAMPA_STATIONS[i].lon_deg);
        double p = hypot(BHUKAMPA_STATIONS[i].x_km, BHUKAMPA_STATIONS[i].y_km);
        CHECK(fabs(h - p) < 0.5);
    }
    printf("  KTM lone-trigger timeout = %.2f s (floor %.1f s)\n",
           quorum_noise_timeout_s(KTM), QUORUM_NOISE_TIMEOUT_S);
}

static void test_cluster_logic(void)
{
    printf("[cluster] causal cone\n");
    double t[BHUKAMPA_NUM_STATIONS] = {0};
    uint32_t m;

    /* Physically consistent Gorkha-like arrivals: all five join. */
    t[GRK] = 2.6; t[NWK] = 9.6; t[KTM] = 13.9; t[HTD] = 15.9; t[DHK] = 17.7;
    CHECK(quorum_best_cluster(t, 0x1F, &m) == 5 && m == 0x1F);

    /* An outlier 60 s later is excluded; the consistent pair survives. */
    t[GRK] = 0.0; t[NWK] = 8.0; t[DHK] = 60.0;
    CHECK(quorum_best_cluster(t, (1u << GRK) | (1u << NWK) | (1u << DHK), &m) == 2);
    CHECK(m == ((1u << GRK) | (1u << NWK)));

    /* Two stations 30 s apart can never be one event (KTM-NWK window is 6.6 s). */
    t[KTM] = 5.0; t[NWK] = 35.0;
    CHECK(quorum_best_cluster(t, (1u << KTM) | (1u << NWK), &m) == 1);

    /* Result must not depend on which singleton comes "first". */
    t[KTM] = 5.0; t[NWK] = 35.0; t[HTD] = 80.0;
    uint32_t m1, m2;
    quorum_best_cluster(t, (1u << KTM) | (1u << NWK) | (1u << HTD), &m1);
    quorum_best_cluster(t, (1u << KTM) | (1u << NWK) | (1u << HTD), &m2);
    CHECK(m1 == m2 && m1 == (1u << KTM));   /* earliest singleton wins the tie */

    /* Boundary: exactly at the window is consistent, just beyond is not. */
    double w = quorum_cone_window_s(KTM, NWK);
    t[KTM] = 10.0; t[NWK] = 10.0 + w - 1e-9;
    CHECK(quorum_best_cluster(t, (1u << KTM) | (1u << NWK), &m) == 2);
    t[NWK] = 10.0 + w + 1e-6;
    CHECK(quorum_best_cluster(t, (1u << KTM) | (1u << NWK), &m) == 1);
    CHECK(quorum_best_cluster(t, 0, &m) == 0 && m == 0);
}

static void test_truck_unit(void)
{
    printf("[truck-unit] lone NP-KTM trigger\n");
    quorum_t q;
    quorum_events_t ev;
    quorum_init(&q);
    ev.n = 0;
    quorum_on_trigger(&q, KTM, BHUKAMPA_TRIG_ONSET, 6.04, 6.23, 0.09, 0, 0, &ev);
    CHECK(q.tier == TIER_LOCAL_WATCH);
    CHECK(ev.n == 1 && ev.ev[0].code == EVT_TRIGGER);
    CHECK(q.latched == 0 && q.alert_id == 0 && q.dispatch_count == 0);

    double timeout = quorum_noise_timeout_s(KTM);
    ev.n = 0;
    quorum_tick(&q, 6.04 + 6.0, &ev);           /* the nominal 6 s is not enough for KTM */
    CHECK(timeout > 6.0 && q.tier == TIER_LOCAL_WATCH && q.false_alarm_rejections == 0);

    ev.n = 0;
    quorum_tick(&q, 6.23 + 7.0, &ev);           /* spec: advance 7 s */
    CHECK(q.tier == TIER_NOMINAL);
    CHECK(q.false_alarm_rejections == 1);
    CHECK(q.latched == 0 && q.alert_id == 0 && q.dispatch_count == 0);
    CHECK(ev.n == 1 && ev.ev[0].code == EVT_NOISE_REJECTED);
    CHECK(strstr(ev.ev[0].summary, "LOCAL_NOISE_REJECTED") != NULL);
    CHECK(q.mask == 0 && !q.have_fix);

    ev.n = 0;
    quorum_tick(&q, 100.0, &ev);                /* idempotent: no second rejection */
    CHECK(q.false_alarm_rejections == 1 && ev.n == 0);

    /* A late trigger after the rejection starts a fresh watch. */
    ev.n = 0;
    quorum_on_trigger(&q, KTM, BHUKAMPA_TRIG_ONSET, 120.0, 120.2, 0.05, 0, 0, &ev);
    CHECK(q.tier == TIER_LOCAL_WATCH);
}

static void test_two_stations_and_first_onset(void)
{
    printf("[quorum] 2nd consistent station, first-onset-wins, reset\n");
    quorum_t q;
    quorum_events_t ev;
    quorum_init(&q);

    ev.n = 0;
    quorum_on_trigger(&q, GRK, BHUKAMPA_TRIG_ONSET, 2.6, 2.8, 0.3, 0, 0, &ev);
    CHECK(q.tier == TIER_LOCAL_WATCH);
    /* The lone GRK trigger must survive past 6 s: NWK is 55 km away. */
    quorum_tick(&q, 2.8 + 6.5, &ev);
    CHECK(q.tier == TIER_LOCAL_WATCH && q.false_alarm_rejections == 0);

    ev.n = 0;
    quorum_on_trigger(&q, NWK, BHUKAMPA_TRIG_ONSET, 9.6, 9.8, 0.1, 0, 0, &ev);
    CHECK(q.tier == TIER_REGIONAL_ALERT);
    CHECK(q.latched == 1 && q.alert_id == 1 && q.dispatch_count == 1);
    CHECK(q.have_fix && q.cluster_n == 2);
    int dispatched = 0;
    for (int e = 0; e < ev.n; e++) dispatched += (ev.ev[e].code == EVT_ALERT_DISPATCHED);
    CHECK(dispatched == 1);

    /* Re-trigger of GRK at a later time (S wave): ignored, nothing re-fires. */
    double before = q.trig_s[GRK];
    ev.n = 0;
    quorum_on_trigger(&q, GRK, BHUKAMPA_TRIG_ONSET, 4.4, 4.5, 0.5, 0, 0, &ev);
    CHECK(ev.n == 0 && q.trig_s[GRK] == before && q.alert_id == 1 && q.dispatch_count == 1);

    /* A latched alert is never withdrawn by the false-alarm timer. */
    quorum_tick(&q, 500.0, &ev);
    CHECK(q.tier == TIER_REGIONAL_ALERT && q.false_alarm_rejections == 0);

    quorum_reset(&q, 3);
    CHECK(q.tier == TIER_NOMINAL && q.latched == 0 && q.alert_id == 0 && q.mask == 0);
    CHECK(q.scenario == 3);

    /* Out-of-range station and unknown flags are ignored safely. */
    ev.n = 0;
    quorum_on_trigger(&q, 99, BHUKAMPA_TRIG_ONSET, 1.0, 1.0, 0, 0, 0, &ev);
    quorum_on_trigger(&q, KTM, BHUKAMPA_TRIG_DETRIGGER, 1.0, 1.0, 0, 0, 0, &ev);
    CHECK(q.tier == TIER_NOMINAL && ev.n == 0);
}

/* ------------------------------------------------------------- TDOA accuracy */
static void synth_times(double lat, double lon, double t0, const uint32_t *stn, int n,
                        double *t, double jitter_s)
{
    double x = (lon - BHUKAMPA_REF_LON_DEG) * BHUKAMPA_KM_PER_DEG_LON;
    double y = (lat - BHUKAMPA_REF_LAT_DEG) * BHUKAMPA_KM_PER_DEG_LAT;
    for (int k = 0; k < n; k++) {
        double dx = x - BHUKAMPA_STATIONS[stn[k]].x_km;
        double dy = y - BHUKAMPA_STATIONS[stn[k]].y_km;
        double jit = jitter_s * ((k & 1) ? 1.0 : -1.0) * (1.0 + 0.25 * (double)k);
        t[k] = t0 + sqrt(dx * dx + dy * dy + 225.0) / BHUKAMPA_VP_KMS + jit;
    }
}

static void test_tdoa_synthetic(void)
{
    printf("[tdoa] noiseless and jittered synthetic recovery\n");
    static const double pts[][2] = {
        {28.2305, 84.7314}, {28.0, 85.0}, {27.5, 85.6}, {27.9, 85.9}, {27.3, 84.6}, {28.5, 85.3}
    };
    static const uint32_t all[5] = { GRK, NWK, KTM, DHK, HTD };
    double worst_clean = 0.0, worst_jit = 0.0, worst_t0 = 0.0;

    for (size_t p = 0; p < sizeof(pts) / sizeof(pts[0]); p++) {
        double t[5];
        quorum_fix_t fix;

        synth_times(pts[p][0], pts[p][1], 3.0, all, 5, t, 0.0);
        CHECK(quorum_solve_tdoa(all, t, 5, &fix) == 0);
        double e = err_km(&fix, pts[p][0], pts[p][1]);
        if (e > worst_clean) worst_clean = e;
        if (fabs(fix.t0_s - 3.0) > worst_t0) worst_t0 = fabs(fix.t0_s - 3.0);
        CHECK(e < 3.0);                 /* limited by the 1.7 km fine grid */
        CHECK(fix.rms_s < 0.35);

        synth_times(pts[p][0], pts[p][1], 3.0, all, 5, t, 0.10);
        CHECK(quorum_solve_tdoa(all, t, 5, &fix) == 0);
        e = err_km(&fix, pts[p][0], pts[p][1]);
        if (e > worst_jit) worst_jit = e;
        CHECK(e < 12.0);
    }
    printf("  worst error, 5 stations, noiseless: %.2f km (t0 err %.2f s)\n", worst_clean, worst_t0);
    printf("  worst error, 5 stations, +-0.1..0.35 s jitter: %.2f km\n", worst_jit);

    /* The solver is a pure function: identical inputs, identical bits. */
    double t[5];
    quorum_fix_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    synth_times(27.9, 85.9, 3.0, all, 5, t, 0.05);
    quorum_solve_tdoa(all, t, 5, &a);
    quorum_solve_tdoa(all, t, 5, &b);
    CHECK(memcmp(&a, &b, sizeof(a)) == 0);

    /* Invalid input is rejected, not crashed on. */
    CHECK(quorum_solve_tdoa(all, t, 1, &a) == -1);
    CHECK(quorum_solve_tdoa(NULL, t, 3, &a) == -1);
    uint32_t bad[3] = { 0, 1, 9 };
    CHECK(quorum_solve_tdoa(bad, t, 3, &a) == -1);
}

static void test_two_station_fix(void)
{
    printf("[tdoa] 2-station fix is prior-regularised and near the first station\n");
    static const uint32_t pair[2] = { GRK, NWK };
    double t[2];
    quorum_fix_t fix;
    /* True source at Barpak (= NP-GRK): the hyperbola passes through it. */
    synth_times(28.2305, 84.7314, 0.0, pair, 2, t, 0.0);
    CHECK(quorum_solve_tdoa(pair, t, 2, &fix) == 0);
    double e = err_km(&fix, 28.2305, 84.7314);
    printf("  GRK+NWK, source at GRK: %.2f km off\n", e);
    CHECK(e < 5.0);
    CHECK(fix.rms_s < 0.1);
}

/* --------------------------------------------------------------- replays */
static void test_replay_truck(void)
{
    printf("[replay] truck false alarm (DSP -> quorum)\n");
    scenario_t sc;
    replay_t *r = malloc(sizeof(*r));
    CHECK(load_scenario("truck_false_alarm.bin", &sc) == 0 && r);
    replay(&sc, r, NULL, NULL);
    printf("  first trigger %s at %.2f s, rejections=%u, max tier=%d, latched=%u\n",
           r->first_station >= 0 ? BHUKAMPA_STATIONS[r->first_station].id : "none",
           r->t_first_trig, r->q.false_alarm_rejections, r->max_tier, r->q.latched);
    CHECK(r->first_station == KTM);
    CHECK(r->max_tier == TIER_LOCAL_WATCH);
    CHECK(r->q.tier == TIER_NOMINAL);
    CHECK(r->q.false_alarm_rejections == 1 && r->noise_events == 1);
    CHECK(r->q.latched == 0 && r->q.alert_id == 0 && r->q.dispatch_count == 0);
    CHECK(r->dispatch_events == 0);
    free(sc.samples);
    free(r);
}

static void test_replay_quiet(void)
{
    printf("[replay] quiet baseline\n");
    scenario_t sc;
    replay_t *r = malloc(sizeof(*r));
    CHECK(load_scenario("quiet_baseline.bin", &sc) == 0 && r);
    replay(&sc, r, NULL, NULL);
    CHECK(r->trigger_events == 0 && r->max_tier == TIER_NOMINAL);
    CHECK(r->q.false_alarm_rejections == 0 && r->q.alert_id == 0);
    free(sc.samples);
    free(r);
}

static void test_replay_gorkha(void)
{
    printf("[replay] Gorkha 2015 M7.8 (synthetic)\n");
    scenario_t sc;
    replay_t *r = malloc(sizeof(*r));
    CHECK(load_scenario("gorkha_2015_m78.bin", &sc) == 0 && r);
    replay(&sc, r, NULL, NULL);

    CHECK(r->first_station == GRK);
    CHECK(r->regional_station == NWK);        /* 2nd station raises the regional alert */
    CHECK(r->confirmed_station == KTM);       /* 3rd station locks the quorum */
    CHECK(r->t_regional > r->t_first_trig && r->t_confirmed > r->t_regional);
    CHECK(r->q.false_alarm_rejections == 0 && r->noise_events == 0);
    CHECK(r->q.alert_id == 1 && r->q.dispatch_count == 1 && r->dispatch_events == 1);
    CHECK(r->q.cluster_n == 5);

    double min_eta = 1e9;
    printf("  regional alert on %s at t=%.2f s; S-wave countdown at that moment:\n",
           BHUKAMPA_STATIONS[r->regional_station].id, r->t_regional);
    for (int f = 0; f < BHUKAMPA_NUM_FACILITIES; f++) {
        printf("    %-6s %.1f s\n", BHUKAMPA_FACILITIES[f].id, r->eta_at_regional[f]);
        if (r->eta_at_regional[f] < min_eta) min_eta = r->eta_at_regional[f];
        CHECK(r->eta_at_regional[f] > 10.0);
    }
    printf("  >>> Kathmandu S-wave warning time (minimum over facilities): %.1f s\n", min_eta);

    CHECK(r->have_fix_confirmed);
    double e3 = err_km(&r->fix_at_confirmed, 28.2305, 84.7314);
    double ef = err_km(&r->fix_final, 28.2305, 84.7314);
    printf("  confirmed on %s at t=%.2f s (n=3): %.4fN %.4fE  ->  triangulation error %.2f km\n",
           BHUKAMPA_STATIONS[r->confirmed_station].id, r->t_confirmed,
           r->fix_at_confirmed.lat_deg, r->fix_at_confirmed.lon_deg, e3);
    printf("  final fix (n=%d): %.4fN %.4fE  error %.2f km, t0=%.2f s, rms=%.3f s\n",
           r->fix_final.n, r->fix_final.lat_deg, r->fix_final.lon_deg, ef,
           r->fix_final.t0_s, r->fix_final.rms_s);
    CHECK(e3 < 12.0);
    CHECK(ef < 12.0);
    CHECK(fabs(r->fix_final.t0_s - 0.0) < 1.0);

    printf("  estimated Mw (illustrative uncalibrated Pd scaling, synthetic data): %.2f\n",
           (double)r->q.est_mw);
    CHECK(r->q.est_mw >= 7.0f && r->q.est_mw <= 8.3f);
    printf("  [truth] epicenter 28.2305N 84.7314E, Mw 7.8; S at Kathmandu 24.0 s; runtime=%s\n",
           rt_runtime_name());

    /* Determinism: a second replay is bit-identical. */
    replay_t *r2 = malloc(sizeof(*r2));
    replay(&sc, r2, NULL, NULL);
    CHECK(memcmp(&r->q, &r2->q, sizeof(r->q)) == 0);
    free(r2);
    free(sc.samples);
    free(r);
}

static void test_replay_local(void)
{
    printf("[replay] Kathmandu local M6.2 (synthetic)\n");
    scenario_t sc;
    replay_t *r = malloc(sizeof(*r));
    CHECK(load_scenario("kathmandu_local_m62.bin", &sc) == 0 && r);
    replay(&sc, r, NULL, NULL);

    CHECK(r->first_station == DHK);
    CHECK(r->q.alert_id == 1 && r->q.dispatch_count == 1);
    CHECK(r->max_tier >= TIER_CONFIRMED_QUAKE);
    CHECK(r->fix_final.lon_deg > BHUKAMPA_REF_LON_DEG);   /* east of Kathmandu */
    CHECK(r->have_fix_confirmed && r->fix_at_confirmed.lon_deg > BHUKAMPA_REF_LON_DEG);
    double ef = err_km(&r->fix_final, 27.8, 85.85);
    double e3 = r->have_fix_confirmed ? err_km(&r->fix_at_confirmed, 27.8, 85.85) : -1.0;
    printf("  first=%s regional=%s@%.2fs confirmed=%s@%.2fs\n",
           BHUKAMPA_STATIONS[r->first_station].id,
           r->regional_station >= 0 ? BHUKAMPA_STATIONS[r->regional_station].id : "-",
           r->t_regional,
           r->confirmed_station >= 0 ? BHUKAMPA_STATIONS[r->confirmed_station].id : "-",
           r->t_confirmed);
    printf("  fix at confirm: %.2f km off; final (n=%d) %.3fN %.3fE: %.2f km off truth (27.8N 85.85E)\n",
           e3, r->fix_final.n, r->fix_final.lat_deg, r->fix_final.lon_deg, ef);
    CHECK(ef < 15.0);   /* regression bound for the synthetic scenario, not a claim */
    free(sc.samples);
    free(r);
}

static void test_persistence(void)
{
    printf("[persist] export/restore of a latched alert (quorumd respawn)\n");
    scenario_t sc;
    replay_t *r = malloc(sizeof(*r));
    CHECK(load_scenario("gorkha_2015_m78.bin", &sc) == 0 && r);
    replay(&sc, r, NULL, NULL);

    bhukampa_alert_state_t a;
    memset(&a, 0, sizeof(a));
    double now = (double)sc.hdr.num_frames / BHUKAMPA_SAMPLE_RATE_HZ;
    quorum_export(&r->q, &a, now);
    CHECK(a.tier == TIER_CONFIRMED_QUAKE && a.latched == 1 && a.alert_id == 1);
    CHECK(a.dispatch_count == 1 && a.quorum_count == 5);

    quorum_t q2;
    quorum_restore(&q2, &a, now);
    CHECK(q2.tier == r->q.tier && q2.latched == 1);
    CHECK(q2.alert_id == 1 && q2.dispatch_count == 1);
    CHECK(q2.mask == r->q.mask && q2.cluster_mask == r->q.cluster_mask);
    CHECK(q2.have_fix && memcmp(&q2.fix, &r->q.fix, sizeof(q2.fix)) == 0);
    CHECK(q2.est_mw == r->q.est_mw);

    /* Replaying the same onsets after the respawn must not re-fire anything. */
    quorum_events_t ev;
    ev.n = 0;
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        quorum_on_trigger(&q2, (uint32_t)k, BHUKAMPA_TRIG_ONSET, r->q.trig_s[k] + 5.0,
                          now, 0.1, 0, 0, &ev);
    }
    CHECK(ev.n == 0 && q2.alert_id == 1 && q2.dispatch_count == 1);

    /* Mid-event restore (after the 2nd station) then the 3rd station arrives. */
    quorum_t q;
    quorum_reset(&q, 0);
    ev.n = 0;
    quorum_on_trigger(&q, GRK, BHUKAMPA_TRIG_ONSET, 2.6, 2.8, 0.3, 0, 0, &ev);
    quorum_on_trigger(&q, NWK, BHUKAMPA_TRIG_ONSET, 9.6, 9.8, 0.1, 0, 0, &ev);
    memset(&a, 0, sizeof(a));
    quorum_export(&q, &a, 9.8);
    quorum_t qr;
    quorum_restore(&qr, &a, 9.9);
    CHECK(qr.tier == TIER_REGIONAL_ALERT && qr.alert_id == 1 && qr.dispatch_count == 1);
    ev.n = 0;
    quorum_on_trigger(&qr, NWK, BHUKAMPA_TRIG_ONSET, 9.7, 9.9, 0.1, 0, 0, &ev); /* duplicate */
    CHECK(ev.n == 0);
    quorum_on_trigger(&qr, KTM, BHUKAMPA_TRIG_ONSET, 13.9, 14.0, 0.05, 0, 0, &ev);
    CHECK(qr.tier == TIER_CONFIRMED_QUAKE && qr.alert_id == 1 && qr.dispatch_count == 1);
    int disp = 0, lock = 0;
    for (int e = 0; e < ev.n; e++) {
        disp += (ev.ev[e].code == EVT_ALERT_DISPATCHED);
        lock += (ev.ev[e].code == EVT_QUORUM_LOCK);
    }
    CHECK(disp == 0 && lock == 1);   /* confirmed after respawn, not re-dispatched */

    /* Corrupt tier in shared memory degrades to NOMINAL instead of misbehaving. */
    memset(&a, 0, sizeof(a));
    a.tier = 77;
    quorum_restore(&qr, &a, 0.0);
    CHECK(qr.tier == TIER_NOMINAL);
    free(sc.samples);
    free(r);
}

int main(void)
{
    printf("test_quorum_tdoa (runtime: %s)\n", rt_runtime_name());
    test_geometry();
    test_cluster_logic();
    test_truck_unit();
    test_two_stations_and_first_onset();
    test_tdoa_synthetic();
    test_two_station_fix();
    test_replay_truck();
    test_replay_quiet();
    test_replay_gorkha();
    test_replay_local();
    test_persistence();
    printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
