/*
 * detectd - 5-channel seismic detector (SCHED_FIFO 50).
 *
 * Receives one 5-station frame per 10 ms from sensord over fixed-priority
 * synchronous IPC, runs the Butterworth / STA-LTA / Pd-tau_c pipeline for each
 * station, publishes live station state into the shared-memory vault, replies
 * to sensord immediately, and only THEN forwards trigger events to quorumd so
 * the sensor tick is never held up by downstream work.
 *
 * Restart behaviour: DSP filters are cheap to re-warm (1.5 s); everything that
 * must survive (alert latches, ledger) lives in quorumd's sections of the
 * vault, which this process does not own.
 *
 * Usage: detectd [-p prio] [-N] [-v]
 */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bhukampa_proto.h"
#include "bhukampa_shm.h"
#include "dsp.h"
#include "ipc.h"
#include "rt_util.h"

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

typedef struct {
    bhukampa_shm_t *shm;
    dsp_station_t   dsp[BHUKAMPA_NUM_STATIONS];
    ipc_client_t    quorum;
    uint32_t        last_frame;
    uint32_t        last_scenario;
    int             have_last;
    uint64_t        frames, bad_msgs, resets;
    uint64_t        trig_sent, trig_dropped;
} detect_t;

/*
 * Re-arm the DSP. The live mesh is wiped only for a genuinely new run; after a
 * mid-run restart it is left intact so the display keeps the stations'
 * trigger times and Pd values while the filters re-warm.
 */
static void reset_run(detect_t *d, const char *why, int clear_mesh)
{
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        dsp_init(&d->dsp[k]);
    }
    if (clear_mesh) {
        bhukampa_mesh_t *m = &d->shm->mesh;
        shm_write_begin(&m->seq);
        for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
            memset(&m->stations[k], 0, sizeof(m->stations[k]));
        }
        m->frame_idx = 0;
        m->scenario_time_s = 0.0;
        shm_write_end(&m->seq);
        shm_bump_generation(d->shm);
    }
    d->resets++;
    rt_log(RT_LOG_INFO, "detectd: DSP reset (%s)", why);
}

static void forward_trigger(detect_t *d, uint32_t stn, uint32_t flags,
                            const dsp_result_t *r, const dsp_station_t *st,
                            const bhukampa_sample_msg_t *in, uint64_t t_detect)
{
    bhukampa_trigger_msg_t t;
    bhukampa_reply_t rep;
    memset(&t, 0, sizeof(t));
    t.magic = BHUKAMPA_MSG_MAGIC;
    t.type = BHUKAMPA_MSG_TRIGGER;
    t.version = BHUKAMPA_MSG_VERSION;
    t.station_idx = stn;
    t.flags = flags;
    t.t_sensor_ns = in->t_sensor_ns;
    t.t_detect_ns = t_detect;
    /* Onset time in scenario seconds, robust to any dropped frames. */
    uint32_t since = (st->n - 1u) - r->onset_sample;
    int64_t onset_frame = (int64_t)in->frame_idx - (int64_t)since;
    t.trigger_time_s = (double)(onset_frame < 0 ? 0 : onset_frame) / BHUKAMPA_SAMPLE_RATE_HZ;
    t.sta_lta = (float)r->sta_lta;
    t.peak_g = (float)r->peak_g;
    t.pd_cm = (float)r->pd_cm;
    t.tau_c_s = (float)r->tau_c_s;

    if (ipc_client_call(&d->quorum, &t, sizeof(t), &rep, sizeof(rep)) == 0) {
        d->trig_sent++;
    } else {
        d->trig_dropped++; /* quorumd down: latched state lives in SHM, keep going */
    }
}

static void handle_frame(detect_t *d, ipc_server_t *srv, int32_t token,
                         const bhukampa_sample_msg_t *in)
{
    if (!d->have_last || in->frame_idx <= d->last_frame ||
        in->scenario != d->last_scenario) {
        int restarted_mid_run = !d->have_last && in->frame_idx != 0;
        reset_run(d, restarted_mid_run ? "restart mid-run, mesh kept"
                  : !d->have_last ? "first frame"
                  : in->scenario != d->last_scenario ? "scenario change"
                                                      : "frame counter restarted",
                  !restarted_mid_run);
    }
    d->have_last = 1;
    d->last_frame = in->frame_idx;
    d->last_scenario = in->scenario;

    dsp_result_t res[BHUKAMPA_NUM_STATIONS];
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        dsp_process_sample(&d->dsp[k], (double)in->accel_g[k], &res[k]);
    }

    /* Publish live mesh state (single seqlock bracket per frame). */
    uint64_t t_done = rt_now_ns();
    bhukampa_mesh_t *m = &d->shm->mesh;
    shm_write_begin(&m->seq);
    m->frame_idx = in->frame_idx;
    m->scenario_time_s = (double)in->frame_idx / BHUKAMPA_SAMPLE_RATE_HZ;
    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        bhukampa_station_state_t *s = &m->stations[k];
        const dsp_station_t *ds = &d->dsp[k];
        s->accel_g = in->accel_g[k];
        s->filtered_g = (float)res[k].filtered_g;
        s->sta_lta_ratio = (float)res[k].sta_lta;
        s->triggered = (uint32_t)ds->triggered;
        s->last_heartbeat_ns = t_done;
        s->ring_g[s->ring_count % BHUKAMPA_RING_SAMPLES] = in->accel_g[k];
        s->ring_count++;
        if (ds->triggered || (res[k].events & DSP_EVT_DETRIGGER)) {
            s->peak_g = (float)res[k].peak_g;
            s->pd_cm = (float)res[k].pd_cm;
            s->tau_c_s = (float)res[k].tau_c_s;
        }
        if (res[k].events & DSP_EVT_TRIGGER) {
            uint32_t since = (ds->n - 1u) - res[k].onset_sample;
            int64_t of = (int64_t)in->frame_idx - (int64_t)since;
            s->trigger_time_s = (double)(of < 0 ? 0 : of) / BHUKAMPA_SAMPLE_RATE_HZ;
        }
    }
    shm_write_end(&m->seq);

    /* Sample-to-detect latency (sensor tick -> DSP + SHM publish done). */
    bhukampa_stats_block_t *ds = &d->shm->detect_stats;
    uint32_t us = t_done > in->t_sensor_ns ? rt_ns_to_us(t_done - in->t_sensor_ns) : 0;
    shm_write_begin(&ds->seq);
    rt_record_latency_us(&ds->v, us);
    shm_write_end(&ds->seq);
    d->frames++;

    /* Reply to sensord FIRST: its tick must not wait on quorumd. */
    bhukampa_reply_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.magic = BHUKAMPA_MSG_MAGIC;
    rep.status = BHUKAMPA_OK;
    rep.echo = in->frame_idx;
    rep.tier = d->shm->alert.tier;
    ipc_server_reply(srv, token, 0, &rep, sizeof(rep));

    for (int k = 0; k < BHUKAMPA_NUM_STATIONS; k++) {
        uint32_t flags = 0;
        if (res[k].events & DSP_EVT_TRIGGER)   flags |= BHUKAMPA_TRIG_ONSET;
        if (res[k].events & DSP_EVT_PD_UPDATE) flags |= BHUKAMPA_TRIG_PD_UPDATE;
        if (res[k].events & DSP_EVT_DETRIGGER) flags |= BHUKAMPA_TRIG_DETRIGGER;
        if (flags) {
            forward_trigger(d, (uint32_t)k, flags, &res[k], &d->dsp[k], in, rt_now_ns());
        }
    }
    shm_bump_generation(d->shm);
}

int main(int argc, char **argv)
{
    int prio = BHUKAMPA_PRIO_DETECTD, use_rt = 1, verbose = 0, opt;

    while ((opt = getopt(argc, argv, "p:Nvh")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'N': use_rt = 0; break;
        case 'v': verbose = 1; break;
        default:
            fprintf(stderr, "usage: detectd [-p prio] [-N] [-v]\n");
            return 2;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    detect_t d;
    memset(&d, 0, sizeof(d));
    int adopted = 0;
    d.shm = rt_shm_map(1, &adopted);
    if (!d.shm) {
        rt_log(RT_LOG_ERROR, "detectd: cannot map %s: %s", BHUKAMPA_SHM_NAME, strerror(errno));
        return 1;
    }

    ipc_server_t srv;
    if (ipc_server_create(&srv, d.shm, BHUKAMPA_IPC_SLOT_DETECTD) != 0) {
        rt_log(RT_LOG_ERROR, "detectd: cannot create channel: %s", strerror(errno));
        return 1;
    }
    ipc_client_init(&d.quorum, d.shm, BHUKAMPA_IPC_SLOT_QUORUMD);
    if (shm_repair_seq(&d.shm->mesh.seq) | shm_repair_seq(&d.shm->detect_stats.seq)) {
        rt_log(RT_LOG_WARN, "detectd: repaired a section left odd by an unclean death");
    }

    if (use_rt) {
        if (rt_lock_memory() != 0) {
            rt_log(RT_LOG_WARN, "detectd: mlockall failed: %s", strerror(errno));
        }
        if (rt_set_fifo_priority(prio) != 0) {
            rt_log(RT_LOG_WARN, "detectd: SCHED_FIFO %d not granted: %s", prio, strerror(errno));
        }
    }
    rt_log(RT_LOG_INFO, "detectd: runtime=%s prio=%d shm=%s",
           rt_runtime_name(), prio, adopted ? "adopted" : "created");

    while (!g_stop) {
        bhukampa_sample_msg_t msg;
        int32_t token = 0;
        int n = ipc_server_recv(&srv, &msg, sizeof(msg), 200, &token);
        if (n < 0) {
            rt_log(RT_LOG_ERROR, "detectd: receive failed: %s", strerror(errno));
            break;
        }
        if (n == 0) {
            continue;
        }
        bhukampa_reply_t bad = { BHUKAMPA_MSG_MAGIC, 0, 0, 0 };
        if ((size_t)n != sizeof(msg)) {
            bad.status = BHUKAMPA_E_SIZE;
        } else if (msg.magic != BHUKAMPA_MSG_MAGIC) {
            bad.status = BHUKAMPA_E_MAGIC;
        } else if (msg.type != BHUKAMPA_MSG_SAMPLE) {
            bad.status = BHUKAMPA_E_TYPE;
        } else if (msg.scenario >= SCENARIO_COUNT) {
            bad.status = BHUKAMPA_E_RANGE;
        }
        if (bad.status != 0) {
            d.bad_msgs++;
            ipc_server_reply(&srv, token, bad.status, &bad, sizeof(bad));
            continue;
        }
        handle_frame(&d, &srv, token, &msg);
        if (verbose && (d.frames % 1000u) == 0) {
            rt_log(RT_LOG_INFO, "detectd: frames=%llu triggers sent=%llu dropped=%llu",
                   (unsigned long long)d.frames, (unsigned long long)d.trig_sent,
                   (unsigned long long)d.trig_dropped);
        }
    }

    uint32_t p50 = 0, p99 = 0;
    bhukampa_latency_stats_t snap;
    shm_snapshot(&snap, &d.shm->detect_stats.v, sizeof(snap), &d.shm->detect_stats.seq);
    rt_latency_percentiles(&snap, &p50, &p99);
    rt_log(RT_LOG_INFO,
           "detectd: stop. frames=%llu bad=%llu resets=%llu triggers sent=%llu dropped=%llu "
           "sample-to-detect min=%uus p50=%uus p99=%uus max=%uus (%s)",
           (unsigned long long)d.frames, (unsigned long long)d.bad_msgs,
           (unsigned long long)d.resets, (unsigned long long)d.trig_sent,
           (unsigned long long)d.trig_dropped, snap.min_us, p50, p99, snap.max_us,
           rt_runtime_name());
    ipc_server_close(&srv);
    ipc_client_close(&d.quorum);
    return 0;
}
