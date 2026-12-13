/*
 * quorum.h - causal P-wave quorum, false-alarm rejection and TDOA epicenter.
 *
 * Pure deterministic logic: no I/O, no clocks, no heap. The caller feeds
 * per-station trigger events together with the current scenario time and
 * drains ledger events from the returned list, which makes the whole state
 * machine unit-testable on a host and identical on QNX.
 *
 * Rules implemented (PHASE_03 spec):
 *  - Causal cone: stations i and j are consistent when
 *        |t_i - t_j| <= dist_km(i, j) / 5.2 + 1.5      (5.2 km/s = slowest Vp)
 *    and a quorum is the largest set of mutually consistent triggers.
 *  - 1 station  -> LOCAL_WATCH; 2 -> REGIONAL_ALERT (latched, dispatched once);
 *    >= 3 -> CONFIRMED_QUAKE with a full TDOA fix.
 *  - A lone trigger with no consistent partner is rejected as local noise
 *    (back to NOMINAL, ledger event, no regional alarm).
 *  - 40x40 coarse + 20x20 fine grid search for (x, y, t0) at Vp 6.0 km/s and
 *    15 km depth; S-wave countdown for the five protected facilities.
 *
 * BhukampaNet is an engineering prototype, not a certified life-safety system.
 */
#ifndef BHUKAMPA_QUORUM_H
#define BHUKAMPA_QUORUM_H

#include <stdint.h>

#include "bhukampa_proto.h"
#include "bhukampa_shm.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QUORUM_CONE_SLACK_S      1.5    /* timing slack added to every pair window */
#define QUORUM_NOISE_TIMEOUT_S   6.0    /* floor of the lone-trigger rejection timer */
#define QUORUM_MIN_REGIONAL      2
#define QUORUM_MIN_CONFIRMED     3

/* Search domain over Central Nepal (spec). */
#define TDOA_LAT_MIN  27.0
#define TDOA_LAT_MAX  28.8
#define TDOA_LON_MIN  84.2
#define TDOA_LON_MAX  86.2
#define TDOA_COARSE_N 40
#define TDOA_FINE_N   20
#define TDOA_FINE_HALF_DEG 0.15
/* Fits with <= 3 stations are under- or exactly-determined (hyperbola / mirror
 * ghost); a tiny prior picks the solution nearest the first-triggered station
 * (s^2 per km^2). With >= 4 stations it is not applied. */
#define TDOA_PRIOR_WEIGHT 1.0e-4

#define QUORUM_MAX_EVENTS 8

typedef struct {
    uint32_t code;                            /* bhukampa_event_code_t */
    char     summary[BHUKAMPA_SUMMARY_LEN];   /* NUL-terminated, <= 95 chars */
} quorum_event_t;

typedef struct {
    int            n;
    quorum_event_t ev[QUORUM_MAX_EVENTS];
} quorum_events_t;

typedef struct {
    double lat_deg, lon_deg;   /* epicenter */
    double x_km, y_km;         /* local tangent plane, Kathmandu origin */
    double t0_s;               /* estimated origin time (scenario seconds) */
    double rms_s;              /* RMS residual of the fit, seconds */
    int    n;                  /* stations used */
} quorum_fix_t;

typedef struct {
    /* current event (cleared by reset / noise rejection) */
    uint32_t mask;                          /* stations with an accepted onset */
    uint32_t pd_mask;                       /* stations with a valid Pd / tau_c */
    double   trig_s[BHUKAMPA_NUM_STATIONS];
    float    pd_cm[BHUKAMPA_NUM_STATIONS];
    float    tau_c_s[BHUKAMPA_NUM_STATIONS];
    float    peak_g[BHUKAMPA_NUM_STATIONS];

    /* derived */
    uint32_t cluster_mask;                  /* largest causally consistent set */
    uint32_t cluster_n;
    int      have_fix;
    quorum_fix_t fix;
    float    est_mw;                        /* 0 until a Pd is available */
    double   s_arrival_s[BHUKAMPA_NUM_FACILITIES]; /* absolute S arrival */
    uint32_t confirmed_n;                   /* cluster size at last QUORUM_LOCK */

    /* alert bookkeeping (mirrors the shm alert section) */
    uint32_t tier;
    uint32_t latched;
    uint32_t alert_id;
    uint32_t dispatch_count;
    uint32_t false_alarm_rejections;
    uint32_t scenario;
    double   now_s;                         /* newest scenario time seen */
} quorum_t;

/* ------------------------------------------------------------------- geometry */
/* Horizontal distance between two stations, km. */
double quorum_station_dist_km(int i, int j);
/* Great-circle distance between two lat/lon points, km (haversine). */
double quorum_haversine_km(double lat1, double lon1, double lat2, double lon2);
/* Cone window for a station pair: dist/5.2 + 1.5 seconds. */
double quorum_cone_window_s(int i, int j);
/* Lone-trigger rejection timeout for station i (>= 6.0 s, see quorum.c). */
double quorum_noise_timeout_s(int i);

/* Largest mutually consistent subset of `mask`; returns its size. */
uint32_t quorum_best_cluster(const double *trig_s, uint32_t mask, uint32_t *out_mask);

/* ----------------------------------------------------------------- TDOA solver */
/*
 * Fit (lat, lon, t0) to `n` >= 2 arrival times (stn[k] -> t_s[k]). Returns 0 on
 * success, -1 on invalid input. Deterministic: fixed grids, fixed tie-breaks.
 */
int quorum_solve_tdoa(const uint32_t *stn, const double *t_s, int n, quorum_fix_t *out);

/* ---------------------------------------------------------------- state machine */
void quorum_init(quorum_t *q);
/* New run: clears the event, the latch and every counter. */
void quorum_reset(quorum_t *q, uint32_t scenario);

/*
 * Feed one detectd message. `flags` are BHUKAMPA_TRIG_* bits, `trig_s` the
 * scenario time of the onset, `now_s` the scenario time at which the message is
 * being processed. A second ONSET for a station already in the event is ignored
 * (a restarted detector can re-trigger on the S wave).
 */
void quorum_on_trigger(quorum_t *q, uint32_t stn, uint32_t flags, double trig_s,
                       double now_s, double peak_g, double pd_cm, double tau_c_s,
                       quorum_events_t *ev);

/* Advance the clock: runs the false-alarm timer. Cheap; call every poll. */
void quorum_tick(quorum_t *q, double now_s, quorum_events_t *ev);

/* S-wave countdown for facility f: max(0, t_s - now). -1 if there is no fix. */
double quorum_facility_eta_s(const quorum_t *q, int f, double now_s);

/* ------------------------------------------------------------ shm persistence */
/* Copy state into / out of the alert section. `seq` and last_update_ns are the
 * caller's business; restoring recomputes the fix so it is bit-identical. */
void quorum_export(const quorum_t *q, bhukampa_alert_state_t *a, double now_s);
void quorum_restore(quorum_t *q, const bhukampa_alert_state_t *a, double now_s);

#ifdef __cplusplus
}
#endif

#endif /* BHUKAMPA_QUORUM_H */
