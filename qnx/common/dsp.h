/*
 * dsp.h - deterministic 100 Hz seismic DSP for one station channel.
 *
 * Pipeline per sample (all O(1), no heap, no libm calls in the hot path
 * except sqrt at window close):
 *   raw g -> 2x biquad Butterworth bandpass (0.5-12 Hz)
 *         -> recursive STA/LTA trigger with confirmation + amplitude gate
 *         -> leaky trapezoidal integration to velocity / displacement
 *         -> Pd / tau_c over the first 1.5 s after trigger onset.
 */
#ifndef BHUKAMPA_DSP_H
#define BHUKAMPA_DSP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DSP_SAMPLE_RATE_HZ     100
#define DSP_STA_SAMPLES        50      /* T_STA = 0.5 s */
#define DSP_LTA_SAMPLES        1000    /* T_LTA = 10 s  */
#define DSP_TRIGGER_RATIO      4.5
#define DSP_DETRIGGER_RATIO    1.8
#define DSP_CONFIRM_SAMPLES    20      /* 200 ms sustained */
#define DSP_MIN_AMPLITUDE_G    0.004
#define DSP_WARMUP_SAMPLES     150     /* 1.5 s: no triggers while starting */
#define DSP_PD_WINDOW_SAMPLES  150     /* 1.5 s Pd / tau_c window */
#define DSP_LTA_FREEZE_MAX     2000    /* never freeze LTA longer than 20 s */
#define DSP_HIST_LEN           32      /* replay ring, must be a power of two */

/* Event bits reported by dsp_process_sample(). */
#define DSP_EVT_NONE       0u
#define DSP_EVT_TRIGGER    0x1u  /* onset confirmed on this sample */
#define DSP_EVT_PD_UPDATE  0x2u  /* Pd / tau_c window completed (or cut short) */
#define DSP_EVT_DETRIGGER  0x4u  /* STA/LTA fell below the detrigger ratio */

typedef struct {
    uint32_t events;        /* DSP_EVT_* bits */
    double   filtered_g;    /* bandpassed acceleration */
    double   sta_lta;
    double   peak_g;        /* peak |filtered| since onset (0 if idle) */
    double   pd_cm;         /* valid once triggered; final after PD_UPDATE */
    double   tau_c_s;
    uint32_t onset_sample;  /* sample index at which STA/LTA first crossed */
} dsp_result_t;

typedef struct {
    double   z[2][2];       /* DF2T state of the two biquads */
    double   sta, lta;
    uint32_t n;             /* samples processed */
    uint32_t freeze_n;      /* consecutive samples LTA has been frozen */
    uint32_t run;           /* consecutive samples with ratio > trigger */
    uint32_t run_start;
    double   run_peak;
    int      triggered;
    uint32_t onset;
    uint32_t window_n;      /* samples accumulated in the Pd window */
    int      window_done;
    double   peak_g;
    double   prev_a, prev_v, vel, disp;   /* integrator state (SI units) */
    double   hist_v[DSP_HIST_LEN];
    double   hist_d[DSP_HIST_LEN];
    double   sum_v2, sum_d2, max_d;
    double   ratio;
} dsp_station_t;

void dsp_init(dsp_station_t *s);

/* Feed one sample (g). Fills `out`; returns out->events. */
uint32_t dsp_process_sample(dsp_station_t *s, double accel_g, dsp_result_t *out);

/*
 * Early magnitude from Pd (cm) at epicentral distance (km), using the
 * log10(Pd) = a + b*M + c*log10(R) form of Wu & Kanamori-type P-wave scaling.
 * The coefficients are ILLUSTRATIVE and uncalibrated for Himalayan crust or
 * for the synthetic scenarios; tau_c_s only gates non-physical windows.
 * Returns 0.0 for invalid input, otherwise Mw clamped to [2.0, 9.0].
 */
double dsp_estimate_mw(double pd_cm, double dist_km, double tau_c_s);

/* Exposed for tests: the coefficient table and a magnitude-squared response. */
extern const double DSP_SOS[2][5];  /* {b0, b1, b2, a1, a2} per section */
double dsp_response_mag(double freq_hz);

#ifdef __cplusplus
}
#endif

#endif /* BHUKAMPA_DSP_H */
