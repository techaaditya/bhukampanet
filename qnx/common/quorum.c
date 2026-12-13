/*
 * quorum.c - causal vp-cone quorum, false-alarm timer and 2-D TDOA solver.
 * See quorum.h for the rules. Deterministic: no clocks, no heap, no globals.
 */
#include "quorum.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsp.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define NS BHUKAMPA_NUM_STATIONS
#define NF BHUKAMPA_NUM_FACILITIES

/* ------------------------------------------------------------------- geometry */
static inline uint32_t popcount32(uint32_t v)
{
    return (uint32_t)__builtin_popcount(v);
}

double quorum_station_dist_km(int i, int j)
{
    double dx = BHUKAMPA_STATIONS[i].x_km - BHUKAMPA_STATIONS[j].x_km;
    double dy = BHUKAMPA_STATIONS[i].y_km - BHUKAMPA_STATIONS[j].y_km;
    return sqrt(dx * dx + dy * dy);
}

double quorum_haversine_km(double lat1, double lon1, double lat2, double lon2)
{
    const double r = 6371.0088;
    double p1 = lat1 * M_PI / 180.0, p2 = lat2 * M_PI / 180.0;
    double dp = p2 - p1, dl = (lon2 - lon1) * M_PI / 180.0;
    double a = sin(dp / 2) * sin(dp / 2) + cos(p1) * cos(p2) * sin(dl / 2) * sin(dl / 2);
    return 2.0 * r * asin(sqrt(a));
}

double quorum_cone_window_s(int i, int j)
{
    return quorum_station_dist_km(i, j) / BHUKAMPA_VP_MIN_KMS + QUORUM_CONE_SLACK_S;
}

/*
 * A lone trigger is only noise once no real P wave could still reach another
 * station inside the causal cone. A flat 6.0 s would discard a genuine event
 * that is 55 km from its nearest neighbour (Gorkha -> Nuwakot needs ~9.2 s at
 * 6 km/s), so the timeout is max(6.0 s, cone window to the nearest station).
 */
double quorum_noise_timeout_s(int i)
{
    double w = 1.0e30;
    for (int j = 0; j < NS; j++) {
        if (j != i) {
            double c = quorum_cone_window_s(i, j);
            if (c < w) {
                w = c;
            }
        }
    }
    return w > QUORUM_NOISE_TIMEOUT_S ? w : QUORUM_NOISE_TIMEOUT_S;
}

/* -------------------------------------------------------------- causal cluster */
static int pair_consistent(const double *t, int i, int j)
{
    return fabs(t[i] - t[j]) <= quorum_cone_window_s(i, j);
}

/*
 * Brute force over the (at most 31) subsets: largest mutually consistent set;
 * ties go to the earlier summed arrival time, then the lower mask, so the
 * answer never depends on message order.
 */
uint32_t quorum_best_cluster(const double *trig_s, uint32_t mask, uint32_t *out_mask)
{
    uint32_t best = 0, best_n = 0;
    double best_sum = 0.0;

    for (uint32_t sub = 1; sub < (1u << NS); sub++) {
        if ((sub & ~mask) != 0u) {
            continue;
        }
        int ok = 1;
        double sum = 0.0;
        for (int i = 0; i < NS && ok; i++) {
            if (!(sub & (1u << i))) {
                continue;
            }
            sum += trig_s[i];
            for (int j = i + 1; j < NS; j++) {
                if ((sub & (1u << j)) && !pair_consistent(trig_s, i, j)) {
                    ok = 0;
                    break;
                }
            }
        }
        if (!ok) {
            continue;
        }
        uint32_t n = popcount32(sub);
        if (n > best_n || (n == best_n && sum < best_sum)) {
            best = sub;
            best_n = n;
            best_sum = sum;
        }
    }
    if (out_mask) {
        *out_mask = best;
    }
    return best_n;
}

/* ---------------------------------------------------------------- TDOA solver */
typedef struct {
    int      n;
    double   sx[NS], sy[NS], t[NS];
    int      have_prior;
    double   px, py;
} fit_ctx_t;

static inline double lat_to_y(double lat) { return (lat - BHUKAMPA_REF_LAT_DEG) * BHUKAMPA_KM_PER_DEG_LAT; }
static inline double lon_to_x(double lon) { return (lon - BHUKAMPA_REF_LON_DEG) * BHUKAMPA_KM_PER_DEG_LON; }

/* Cost at (x, y): closed-form best t0 = mean residual; returns sum of squares. */
static double fit_cost(const fit_ctx_t *c, double x, double y, double *t0_out)
{
    double r[NS], mean = 0.0;
    for (int k = 0; k < c->n; k++) {
        double dx = x - c->sx[k], dy = y - c->sy[k];
        double tt = sqrt(dx * dx + dy * dy + BHUKAMPA_FOCAL_DEPTH_KM * BHUKAMPA_FOCAL_DEPTH_KM)
                    / BHUKAMPA_VP_KMS;
        r[k] = c->t[k] - tt;
        mean += r[k];
    }
    mean /= c->n;
    double cost = 0.0;
    for (int k = 0; k < c->n; k++) {
        double d = r[k] - mean;
        cost += d * d;
    }
    if (c->have_prior) {
        double dx = x - c->px, dy = y - c->py;
        cost += TDOA_PRIOR_WEIGHT * (dx * dx + dy * dy);
    }
    if (t0_out) {
        *t0_out = mean;
    }
    return cost;
}

typedef struct { double lat, lon, cost; } grid_best_t;

static void grid_scan(const fit_ctx_t *c, double lat0, double lat1, double lon0,
                      double lon1, int n, grid_best_t *b)
{
    b->cost = 1.0e300;
    b->lat = lat0;
    b->lon = lon0;
    for (int i = 0; i < n; i++) {
        double lat = lat0 + (lat1 - lat0) * i / (n - 1);
        double y = lat_to_y(lat);
        for (int j = 0; j < n; j++) {
            double lon = lon0 + (lon1 - lon0) * j / (n - 1);
            double cost = fit_cost(c, lon_to_x(lon), y, NULL);
            if (cost < b->cost) {   /* strict: first minimum wins, deterministic */
                b->cost = cost;
                b->lat = lat;
                b->lon = lon;
            }
        }
    }
}

int quorum_solve_tdoa(const uint32_t *stn, const double *t_s, int n, quorum_fix_t *out)
{
    if (!stn || !t_s || !out || n < 2 || n > NS) {
        return -1;
    }
    fit_ctx_t c;
    memset(&c, 0, sizeof(c));
    c.n = n;
    int first = 0;
    for (int k = 0; k < n; k++) {
        if (stn[k] >= NS) {
            return -1;
        }
        c.sx[k] = BHUKAMPA_STATIONS[stn[k]].x_km;
        c.sy[k] = BHUKAMPA_STATIONS[stn[k]].y_km;
        c.t[k] = t_s[k];
        if (t_s[k] < t_s[first]) {
            first = k;
        }
    }
    /*
     * 2 stations leave a whole hyperbola of solutions; 3 stations give an
     * exactly-determined system whose two hyperbola intersections are
     * near-mirror images when the stations are close to collinear (Gorkha,
     * Nuwakot, Kathmandu are). Timing noise can then make the ghost fit better
     * than the truth. A weak prior toward the first-triggering station picks the
     * physically sensible branch; with >= 4 stations the fit is overdetermined
     * and stays plain least squares.
     */
    if (n <= 3) {
        c.have_prior = 1;
        c.px = c.sx[first];
        c.py = c.sy[first];
    }

    grid_best_t coarse, fine;
    grid_scan(&c, TDOA_LAT_MIN, TDOA_LAT_MAX, TDOA_LON_MIN, TDOA_LON_MAX, TDOA_COARSE_N, &coarse);
    grid_scan(&c, coarse.lat - TDOA_FINE_HALF_DEG, coarse.lat + TDOA_FINE_HALF_DEG,
              coarse.lon - TDOA_FINE_HALF_DEG, coarse.lon + TDOA_FINE_HALF_DEG,
              TDOA_FINE_N, &fine);
    if (coarse.cost < fine.cost) {   /* the fine grid may not contain the coarse node */
        fine = coarse;
    }

    double t0 = 0.0;
    double x = lon_to_x(fine.lon), y = lat_to_y(fine.lat);
    (void)fit_cost(&c, x, y, &t0);

    /* RMS residual of the pure timing fit (prior excluded). */
    double ss = 0.0;
    for (int k = 0; k < n; k++) {
        double dx = x - c.sx[k], dy = y - c.sy[k];
        double tt = sqrt(dx * dx + dy * dy + BHUKAMPA_FOCAL_DEPTH_KM * BHUKAMPA_FOCAL_DEPTH_KM)
                    / BHUKAMPA_VP_KMS;
        double r = c.t[k] - t0 - tt;
        ss += r * r;
    }
    out->lat_deg = fine.lat;
    out->lon_deg = fine.lon;
    out->x_km = x;
    out->y_km = y;
    out->t0_s = t0;
    out->rms_s = sqrt(ss / n);
    out->n = n;
    return 0;
}

/* ------------------------------------------------------------------- helpers */
static void ev_add(quorum_events_t *ev, uint32_t code, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void ev_add(quorum_events_t *ev, uint32_t code, const char *fmt, ...)
{
    if (!ev || ev->n >= QUORUM_MAX_EVENTS) {
        return;
    }
    quorum_event_t *e = &ev->ev[ev->n++];
    e->code = code;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->summary, sizeof(e->summary), fmt, ap);
    va_end(ap);
}

double quorum_facility_eta_s(const quorum_t *q, int f, double now_s)
{
    if (!q->have_fix || f < 0 || f >= NF) {
        return -1.0;
    }
    double eta = q->s_arrival_s[f] - now_s;
    return eta > 0.0 ? eta : 0.0;
}

static void compute_s_arrivals(quorum_t *q)
{
    for (int f = 0; f < NF; f++) {
        double dx = BHUKAMPA_FACILITIES[f].x_km - q->fix.x_km;
        double dy = BHUKAMPA_FACILITIES[f].y_km - q->fix.y_km;
        double d3 = sqrt(dx * dx + dy * dy + BHUKAMPA_FOCAL_DEPTH_KM * BHUKAMPA_FOCAL_DEPTH_KM);
        q->s_arrival_s[f] = q->fix.t0_s + d3 / BHUKAMPA_VS_KMS;
    }
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void estimate_mw(quorum_t *q)
{
    double m[NS];
    int n = 0;
    q->est_mw = 0.0f;
    if (!q->have_fix) {
        return;
    }
    for (int k = 0; k < NS; k++) {
        if (!(q->cluster_mask & (1u << k)) || !(q->pd_mask & (1u << k))) {
            continue;
        }
        double dx = BHUKAMPA_STATIONS[k].x_km - q->fix.x_km;
        double dy = BHUKAMPA_STATIONS[k].y_km - q->fix.y_km;
        double r = sqrt(dx * dx + dy * dy + BHUKAMPA_FOCAL_DEPTH_KM * BHUKAMPA_FOCAL_DEPTH_KM);
        double v = dsp_estimate_mw(q->pd_cm[k], r, q->tau_c_s[k]);
        if (v > 0.0) {
            m[n++] = v;
        }
    }
    if (n > 0) {
        qsort(m, (size_t)n, sizeof(m[0]), cmp_double);
        q->est_mw = (float)((n & 1) ? m[n / 2] : 0.5 * (m[n / 2 - 1] + m[n / 2]));
    }
}

/* Re-solve the epicenter from the current cluster. */
static void refit(quorum_t *q)
{
    uint32_t stn[NS];
    double t[NS];
    int n = 0;
    q->have_fix = 0;
    if (q->cluster_n < QUORUM_MIN_REGIONAL) {
        q->est_mw = 0.0f;
        return;
    }
    for (int k = 0; k < NS; k++) {
        if (q->cluster_mask & (1u << k)) {
            stn[n] = (uint32_t)k;
            t[n] = q->trig_s[k];
            n++;
        }
    }
    if (quorum_solve_tdoa(stn, t, n, &q->fix) == 0) {
        q->have_fix = 1;
        compute_s_arrivals(q);
    }
    estimate_mw(q);
}

static void recluster(quorum_t *q)
{
    q->cluster_n = quorum_best_cluster(q->trig_s, q->mask, &q->cluster_mask);
}

/* Promote the tier and emit ledger events for each transition. */
static void promote(quorum_t *q, double now_s, quorum_events_t *ev)
{
    uint32_t want = TIER_NOMINAL;
    if (q->cluster_n >= QUORUM_MIN_CONFIRMED)      want = TIER_CONFIRMED_QUAKE;
    else if (q->cluster_n >= QUORUM_MIN_REGIONAL)  want = TIER_REGIONAL_ALERT;
    else if (q->mask != 0)                         want = TIER_LOCAL_WATCH;

    if (want > q->tier) {
        q->tier = want;
    }
    if (want >= TIER_REGIONAL_ALERT && !q->latched) {
        q->latched = 1;
        q->alert_id++;
        q->dispatch_count++;
    }
    refit(q);

    if (want >= TIER_REGIONAL_ALERT && q->confirmed_n < q->cluster_n) {
        uint32_t prev = q->confirmed_n;
        q->confirmed_n = q->cluster_n;
        double eta = q->have_fix ? quorum_facility_eta_s(q, 0, now_s) : -1.0;
        if (prev == 0) {
            ev_add(ev, EVT_ALERT_DISPATCHED,
                   "ALERT #%u REGIONAL n=%u %.2fN %.2fE t0=%.2fs eta[%s]=%.1fs",
                   q->alert_id, q->cluster_n, q->fix.lat_deg, q->fix.lon_deg,
                   q->fix.t0_s, BHUKAMPA_FACILITIES[0].id, eta);
        }
        if (q->cluster_n >= QUORUM_MIN_CONFIRMED) {
            ev_add(ev, EVT_QUORUM_LOCK,
                   "QUORUM LOCK n=%u %.3fN %.3fE t0=%.2fs rms=%.2fs",
                   q->cluster_n, q->fix.lat_deg, q->fix.lon_deg, q->fix.t0_s,
                   q->fix.rms_s);
        }
    }
}

/* -------------------------------------------------------------- state machine */
void quorum_init(quorum_t *q)
{
    memset(q, 0, sizeof(*q));
    q->tier = TIER_NOMINAL;
}

void quorum_reset(quorum_t *q, uint32_t scenario)
{
    quorum_init(q);
    q->scenario = scenario;
}

void quorum_on_trigger(quorum_t *q, uint32_t stn, uint32_t flags, double trig_s,
                       double now_s, double peak_g, double pd_cm, double tau_c_s,
                       quorum_events_t *ev)
{
    if (stn >= NS) {
        return;
    }
    if (now_s > q->now_s) {
        q->now_s = now_s;
    }

    if (flags & BHUKAMPA_TRIG_ONSET) {
        if (q->mask & (1u << stn)) {
            return;                       /* first onset per station wins */
        }
        q->mask |= 1u << stn;
        q->trig_s[stn] = trig_s;
        q->peak_g[stn] = (float)peak_g;
        ev_add(ev, EVT_TRIGGER, "TRIGGER %s t=%.2fs peak=%.4fg", BHUKAMPA_STATIONS[stn].id,
               trig_s, peak_g);
        recluster(q);
        promote(q, now_s, ev);
    }

    if ((flags & BHUKAMPA_TRIG_PD_UPDATE) && (q->mask & (1u << stn)) &&
        pd_cm > 0.0 && tau_c_s > 0.0) {
        q->pd_cm[stn] = (float)pd_cm;
        q->tau_c_s[stn] = (float)tau_c_s;
        q->pd_mask |= 1u << stn;
        if (peak_g > q->peak_g[stn]) {
            q->peak_g[stn] = (float)peak_g;
        }
        estimate_mw(q);
    }
}

void quorum_tick(quorum_t *q, double now_s, quorum_events_t *ev)
{
    if (now_s > q->now_s) {
        q->now_s = now_s;
    }
    if (q->latched || q->mask == 0 || q->cluster_n >= QUORUM_MIN_REGIONAL) {
        return;
    }
    /* No consistent partner: reject every lone trigger whose timer has run out. */
    int changed = 0;
    for (int k = 0; k < NS; k++) {
        if ((q->mask & (1u << k)) && q->now_s - q->trig_s[k] >= quorum_noise_timeout_s(k)) {
            q->mask &= ~(1u << k);
            q->pd_mask &= ~(1u << k);
            q->pd_cm[k] = q->tau_c_s[k] = q->peak_g[k] = 0.0f;
            q->trig_s[k] = 0.0;
            q->false_alarm_rejections++;
            ev_add(ev, EVT_NOISE_REJECTED,
                   "LOCAL_NOISE_REJECTED %s: no causal partner in %.1fs (total %u)",
                   BHUKAMPA_STATIONS[k].id, quorum_noise_timeout_s(k),
                   q->false_alarm_rejections);
            changed = 1;
        }
    }
    if (changed) {
        recluster(q);
        q->confirmed_n = 0;
        q->tier = q->mask ? TIER_LOCAL_WATCH : TIER_NOMINAL;
        q->have_fix = 0;
        q->est_mw = 0.0f;
    }
}

/* ------------------------------------------------------------ shm persistence */
void quorum_export(const quorum_t *q, bhukampa_alert_state_t *a, double now_s)
{
    a->tier = q->tier;
    a->quorum_count = q->cluster_n;
    a->latched = q->latched;
    a->alert_id = q->alert_id;
    a->dispatch_count = q->dispatch_count;
    a->scenario = q->scenario;
    a->false_alarm_rejections = q->false_alarm_rejections;
    a->triangulated_lat = q->have_fix ? q->fix.lat_deg : 0.0;
    a->triangulated_lon = q->have_fix ? q->fix.lon_deg : 0.0;
    a->origin_time_s = q->have_fix ? q->fix.t0_s : 0.0;
    a->est_mw = q->est_mw;
    a->epicenter_err_km = q->have_fix ? (float)(q->fix.rms_s * BHUKAMPA_VP_KMS) : 0.0f;
    for (int f = 0; f < NF; f++) {
        double e = quorum_facility_eta_s(q, f, now_s);
        a->facility_eta_s[f] = e < 0.0 ? 0.0f : (float)e;
    }
    a->event_mask = q->mask;
    a->pd_mask = q->pd_mask;
    for (int k = 0; k < NS; k++) {
        a->station_trig_s[k] = q->trig_s[k];
        a->station_pd_cm[k] = q->pd_cm[k];
        a->station_tau_c_s[k] = q->tau_c_s[k];
        a->station_peak_g[k] = q->peak_g[k];
    }
    a->confirmed_n = q->confirmed_n;
}

void quorum_restore(quorum_t *q, const bhukampa_alert_state_t *a, double now_s)
{
    quorum_init(q);
    q->tier = a->tier <= TIER_CONFIRMED_QUAKE ? a->tier : TIER_NOMINAL;
    q->latched = a->latched;
    q->alert_id = a->alert_id;
    q->dispatch_count = a->dispatch_count;
    q->false_alarm_rejections = a->false_alarm_rejections;
    q->scenario = a->scenario;
    q->mask = a->event_mask & ((1u << NS) - 1u);
    q->pd_mask = a->pd_mask & q->mask;
    for (int k = 0; k < NS; k++) {
        q->trig_s[k] = a->station_trig_s[k];
        q->pd_cm[k] = a->station_pd_cm[k];
        q->tau_c_s[k] = a->station_tau_c_s[k];
        q->peak_g[k] = a->station_peak_g[k];
    }
    q->confirmed_n = a->confirmed_n;
    q->now_s = now_s;
    recluster(q);
    refit(q);
}
