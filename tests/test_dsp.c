/*
 * test_dsp.c - filter response, STA/LTA scenarios, Pd/tau_c and Mw checks.
 * Run from the repository root (needs the data/scenarios files).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bhukampa_proto.h"
#include "dsp.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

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

/* ----------------------------------------------------------------- scenario */
typedef struct {
    bhukampa_scenario_header_t hdr;
    float *samples;                 /* num_frames * 5 */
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

typedef struct {
    int      triggers;          /* TRIGGER events */
    int      detriggers;
    int      pd_updates;
    double   onset_s;           /* first onset, -1 if none */
    double   pd_cm, tau_c_s, peak_g;
    double   max_ratio;
    double   digest;            /* order-sensitive checksum for determinism */
} stn_stats_t;

static void run_station(const scenario_t *sc, int stn, stn_stats_t *st)
{
    dsp_station_t d;
    dsp_result_t r;
    dsp_init(&d);
    memset(st, 0, sizeof(*st));
    st->onset_s = -1.0;

    for (uint32_t i = 0; i < sc->hdr.num_frames; i++) {
        double x = sc->samples[(size_t)i * BHUKAMPA_NUM_STATIONS + (size_t)stn];
        dsp_process_sample(&d, x, &r);
        if (r.sta_lta > st->max_ratio) {
            st->max_ratio = r.sta_lta;
        }
        st->digest = st->digest * 1.0000001 + r.filtered_g + r.sta_lta * 1e-3;
        if (r.events & DSP_EVT_TRIGGER) {
            st->triggers++;
            if (st->onset_s < 0.0) {
                st->onset_s = (double)r.onset_sample / DSP_SAMPLE_RATE_HZ;
            }
        }
        if (r.events & DSP_EVT_DETRIGGER) {
            st->detriggers++;
        }
        if (r.events & DSP_EVT_PD_UPDATE) {
            st->pd_updates++;
            if (st->pd_updates == 1) {
                st->pd_cm = r.pd_cm;
                st->tau_c_s = r.tau_c_s;
                st->peak_g = r.peak_g;
            }
        }
    }
}

/* Physical P arrival at a station for an epicentre/depth (straight ray). */
static double p_arrival_s(double ep_lat, double ep_lon, double depth_km,
                          double t0_s, int stn)
{
    double ex = (ep_lon - BHUKAMPA_REF_LON_DEG) * BHUKAMPA_KM_PER_DEG_LON;
    double ey = (ep_lat - BHUKAMPA_REF_LAT_DEG) * BHUKAMPA_KM_PER_DEG_LAT;
    double dx = BHUKAMPA_STATIONS[stn].x_km - ex;
    double dy = BHUKAMPA_STATIONS[stn].y_km - ey;
    return t0_s + sqrt(dx * dx + dy * dy + depth_km * depth_km) / BHUKAMPA_VP_KMS;
}

/* ------------------------------------------------------------------- tests */
static double analytic_bp(double f)
{
    const double fs = 100.0;
    double wl = tan(M_PI * 0.5 / fs), wu = tan(M_PI * 12.0 / fs);
    double w = tan(M_PI * f / fs);
    double x = (w * w - wl * wu) / ((wu - wl) * w);
    return 1.0 / sqrt(1.0 + x * x * x * x); /* N = 2 -> x^(2N) = x^4 */
}

static void test_filter_response(void)
{
    static const double freqs[] = {0.05, 0.2, 0.5, 1.0, 2.5, 5.0, 8.0, 12.0, 20.0, 35.0, 49.0};
    for (size_t k = 0; k < sizeof(freqs) / sizeof(freqs[0]); k++) {
        double f = freqs[k];
        double table = dsp_response_mag(f);
        CHECK(fabs(table - analytic_bp(f)) < 1e-9);

        /* Time-domain steady-state gain of the actual DF2T implementation. */
        dsp_station_t d;
        dsp_result_t r;
        dsp_init(&d);
        double peak = 0.0;
        int n = 6000; /* 60 s: far past the slowest transient */
        for (int i = 0; i < n; i++) {
            dsp_process_sample(&d, 0.001 * sin(2.0 * M_PI * f * i / 100.0), &r);
            if (i > n - 1000 && fabs(r.filtered_g) > peak) {
                peak = fabs(r.filtered_g);
            }
        }
        double gain = peak / 0.001;
        CHECK(fabs(gain - table) < 0.02 * table + 1e-4);
    }
    CHECK(fabs(dsp_response_mag(0.5) - 0.7071) < 0.005);   /* -3 dB corners */
    CHECK(fabs(dsp_response_mag(12.0) - 0.7071) < 0.005);
    CHECK(dsp_response_mag(2.5) > 0.99);                   /* passband */
    CHECK(dsp_response_mag(0.05) < 0.02);                  /* DC rejection */
    CHECK(dsp_response_mag(40.0) < 0.1);
}

static void test_silence_and_determinism(void)
{
    dsp_station_t d;
    dsp_result_t r;
    dsp_init(&d);
    for (int i = 0; i < 3000; i++) {
        dsp_process_sample(&d, 0.0, &r);
        CHECK(r.events == 0 && isfinite(r.sta_lta) && isfinite(r.filtered_g));
    }
    /* Constant offset (sensor DC) must never trigger. */
    dsp_init(&d);
    int trig = 0;
    for (int i = 0; i < 3000; i++) {
        dsp_process_sample(&d, 0.02, &r);
        trig += (r.events & DSP_EVT_TRIGGER) ? 1 : 0;
    }
    CHECK(trig == 0);
}

static void test_quiet(void)
{
    scenario_t sc;
    CHECK(load_scenario("quiet_baseline.bin", &sc) == 0);
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        stn_stats_t st;
        run_station(&sc, k, &st);
        CHECK(st.triggers == 0);
        CHECK(st.max_ratio < DSP_TRIGGER_RATIO);
        printf("  quiet   %s triggers=%d max STA/LTA=%.2f\n",
               BHUKAMPA_STATIONS[k].id, st.triggers, st.max_ratio);
    }
    free(sc.samples);
}

static void test_truck(void)
{
    scenario_t sc;
    CHECK(load_scenario("truck_false_alarm.bin", &sc) == 0);
    int fired = 0;
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        stn_stats_t st;
        run_station(&sc, k, &st);
        printf("  truck   %s triggers=%d onset=%.2fs max STA/LTA=%.1f\n",
               BHUKAMPA_STATIONS[k].id, st.triggers, st.onset_s, st.max_ratio);
        if (k == BHUKAMPA_STN_KTM) {
            CHECK(st.triggers >= 1);
            CHECK(st.onset_s >= 5.9 && st.onset_s <= 6.6); /* transient at 6.0 s */
            CHECK(st.detriggers >= 1);                     /* it ends again */
        } else {
            CHECK(st.triggers == 0);
        }
        fired += st.triggers > 0;
    }
    CHECK(fired == 1);
    free(sc.samples);
}

typedef struct { int idx; double onset; } order_t;

static int cmp_order(const void *a, const void *b)
{
    double x = ((const order_t *)a)->onset, y = ((const order_t *)b)->onset;
    return (x > y) - (x < y);
}

static void check_propagation(const char *file, double ep_lat, double ep_lon,
                              double depth, double t0, double tol_s,
                              const int expect_order[BHUKAMPA_NUM_STATIONS],
                              const char *label)
{
    scenario_t sc;
    CHECK(load_scenario(file, &sc) == 0);
    order_t ord[BHUKAMPA_NUM_STATIONS];
    stn_stats_t st[BHUKAMPA_NUM_STATIONS];

    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        run_station(&sc, k, &st[k]);
        double truth = p_arrival_s(ep_lat, ep_lon, depth, t0, k);
        double err = st[k].onset_s - truth;
        printf("  %-7s %s onset=%6.2fs  true P=%6.2fs  err=%+.2fs  Pd=%.4f cm  tau_c=%.2fs  peak=%.4f g\n",
               label, BHUKAMPA_STATIONS[k].id, st[k].onset_s, truth, err,
               st[k].pd_cm, st[k].tau_c_s, st[k].peak_g);
        CHECK(st[k].triggers >= 1);
        CHECK(err >= -0.10 && err <= tol_s);
        CHECK(st[k].pd_updates >= 1);
        CHECK(st[k].pd_cm > 0.0 && isfinite(st[k].pd_cm));
        CHECK(st[k].tau_c_s > 0.05 && st[k].tau_c_s < 6.0);
        ord[k].idx = k;
        ord[k].onset = st[k].onset_s;
    }
    qsort(ord, BHUKAMPA_NUM_STATIONS, sizeof(ord[0]), cmp_order);
    for (int i = 0; i < BHUKAMPA_NUM_STATIONS; i++) {
        CHECK(ord[i].idx == expect_order[i]);
    }
    free(sc.samples);
}

static void test_gorkha_and_local(void)
{
    /* Physical arrival order for Barpak: GRK < NWK < KTM < HTD < DHK. */
    static const int gorkha_order[BHUKAMPA_NUM_STATIONS] = {
        BHUKAMPA_STN_GRK, BHUKAMPA_STN_NWK, BHUKAMPA_STN_KTM,
        BHUKAMPA_STN_HTD, BHUKAMPA_STN_DHK };
    check_propagation("gorkha_2015_m78.bin", 28.2305, 84.7314, 15.0, 0.0, 0.60,
                      gorkha_order, "gorkha");

    /* Dhulikhel-side rupture: DHK first, GRK last. Weak far stations get 1 s. */
    static const int local_order[BHUKAMPA_NUM_STATIONS] = {
        BHUKAMPA_STN_DHK, BHUKAMPA_STN_KTM, BHUKAMPA_STN_NWK,
        BHUKAMPA_STN_HTD, BHUKAMPA_STN_GRK };
    check_propagation("kathmandu_local_m62.bin", 27.80, 85.85, 10.0, 3.0, 1.00,
                      local_order, "local");
}

static void test_determinism_and_mw(void)
{
    scenario_t sc;
    CHECK(load_scenario("gorkha_2015_m78.bin", &sc) == 0);
    stn_stats_t a, b;
    run_station(&sc, BHUKAMPA_STN_KTM, &a);
    run_station(&sc, BHUKAMPA_STN_KTM, &b);
    CHECK(a.digest == b.digest && a.onset_s == b.onset_s && a.pd_cm == b.pd_cm);
    free(sc.samples);

    /* Magnitude scaling: monotonic in Pd, decreasing with distance, clamped. */
    double m1 = dsp_estimate_mw(0.01, 80.0, 1.0);
    double m2 = dsp_estimate_mw(0.10, 80.0, 1.0);
    double m3 = dsp_estimate_mw(0.10, 160.0, 1.0);
    CHECK(m2 > m1 && m3 > m2);
    CHECK(fabs((m2 - m1) - 1.0 / 0.722) < 1e-9);          /* slope = 1/b per decade */
    CHECK(dsp_estimate_mw(0.0, 80.0, 1.0) == 0.0);
    CHECK(dsp_estimate_mw(0.1, 0.0, 1.0) == 0.0);
    CHECK(dsp_estimate_mw(0.1, 80.0, 0.0) == 0.0);
    CHECK(dsp_estimate_mw(1e9, 80.0, 1.0) == 9.0);
    CHECK(dsp_estimate_mw(1e-12, 80.0, 1.0) == 2.0);
    CHECK(dsp_estimate_mw(0.1, 3.0, 1.0) == dsp_estimate_mw(0.1, 10.0, 1.0)); /* R floor */
}

int main(void)
{
    printf("test_dsp\n");
    test_filter_response();
    test_silence_and_determinism();
    test_quiet();
    test_truck();
    test_gorkha_and_local();
    test_determinism_and_mw();
    printf("test_dsp: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
