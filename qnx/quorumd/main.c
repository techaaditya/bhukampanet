/*
 * quorumd - causal quorum, TDOA epicenter and tamper-evident ledger
 * (SCHED_FIFO 55, mlockall).
 *
 * Receives trigger events from detectd over a fixed-priority synchronous
 * channel, runs the causal vp-cone quorum and the TDOA solver (quorum.c),
 * publishes the result in the shared-memory alert section, appends every state
 * transition to the SHA-256 hash-chained ledger and records detection-to-quorum
 * latency.
 *
 * Crash recovery: the alert section carries the full event record, so a
 * respawned quorumd adopts the vault, rebuilds the identical state (including
 * the epicenter fit) and carries on. Latches are persisted BEFORE the reply to
 * detectd, so an alert is neither lost nor dispatched twice.
 *
 * Usage: quorumd [-p prio] [-N] [-v]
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
#include "ipc.h"
#include "quorum.h"
#include "rt_util.h"
#include "sha256.h"

#define POLL_MS            20
#define PUBLISH_LATCHED_NS 50000000ULL   /* refresh countdown at 20 Hz */
#define PUBLISH_IDLE_NS    250000000ULL  /* heartbeat when nothing happens */

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

typedef struct {
    bhukampa_shm_t *shm;
    quorum_t        q;
    uint32_t        last_reset_gen, last_scn_gen;
    double          last_mesh_t;
    uint64_t        last_publish_ns;
    uint64_t        msgs, bad_msgs, ledger_events, resets;
    int             verbose;
} qd_t;

static double read_mesh_time(const bhukampa_shm_t *shm)
{
    uint64_t s;
    double t;
    do {
        s = shm_read_begin(&shm->mesh.seq);
        t = shm->mesh.scenario_time_s;
    } while (shm_read_retry(&shm->mesh.seq, s));
    return t;
}

static void ledger_log(qd_t *d, uint32_t code, const char *summary)
{
    bhukampa_ledger_append(&d->shm->ledger, rt_now_ns(), code, summary);
    d->ledger_events++;
    if (d->verbose) {
        rt_log(RT_LOG_INFO, "quorumd: ledger #%u %s", code, summary);
    }
}

static void ledger_drain(qd_t *d, const quorum_events_t *ev)
{
    for (int i = 0; i < ev->n; i++) {
        ledger_log(d, ev->ev[i].code, ev->ev[i].summary);
    }
}

static void publish(qd_t *d, double now_s)
{
    bhukampa_alert_state_t *a = &d->shm->alert;
    uint64_t t = rt_now_ns();
    shm_write_begin(&a->seq);
    quorum_export(&d->q, a, now_s);
    a->last_update_ns = t;
    shm_write_end(&a->seq);
    shm_bump_generation(d->shm);
    d->last_publish_ns = t;
}

static int valid_trigger(const bhukampa_trigger_msg_t *m)
{
    return m->station_idx < BHUKAMPA_NUM_STATIONS &&
           m->flags != 0 && (m->flags & ~0x7u) == 0 &&
           isfinite(m->trigger_time_s) && m->trigger_time_s >= 0.0 &&
           m->trigger_time_s < 86400.0 &&
           isfinite(m->pd_cm) && isfinite(m->tau_c_s) && isfinite(m->peak_g) &&
           isfinite(m->sta_lta);
}

/* New run: wipe the quorum, the latch and the published alert. */
static void new_run(qd_t *d, uint32_t scenario, uint32_t code, const char *what)
{
    char buf[BHUKAMPA_SUMMARY_LEN];
    quorum_reset(&d->q, scenario);
    d->resets++;
    snprintf(buf, sizeof(buf), "%s scenario=%s", what, bhukampa_scenario_label((int)scenario));
    ledger_log(d, code, buf);
    publish(d, d->last_mesh_t);
}

/* Move supervisord's recovery records into the hash-chained ledger. */
static int drain_recovery(qd_t *d)
{
    bhukampa_recovery_entry_t e;
    char buf[BHUKAMPA_SUMMARY_LEN];
    int n = 0;
    while (shm_recovery_take(&d->shm->recovery, &e)) {
        char name[sizeof(e.name) + 1];
        memcpy(name, e.name, sizeof(e.name));
        name[sizeof(e.name)] = '\0';
        char how[24];
        if (e.term_signal > 0) {
            snprintf(how, sizeof(how), "signal %d", e.term_signal);
        } else {
            snprintf(how, sizeof(how), "exit %d", e.exit_code);
        }
        if (e.ready_us != 0) {
            snprintf(buf, sizeof(buf), "RECOVERED %s (%s) pid=%u spawn=%.2fms ready=%.2fms restart#%u",
                     name, how, e.new_pid, e.spawn_us / 1000.0, e.ready_us / 1000.0, e.restart_no);
        } else {
            snprintf(buf, sizeof(buf), "RECOVERED %s (%s) pid=%u spawn=%.2fms restart#%u", name, how,
                     e.new_pid, e.spawn_us / 1000.0, e.restart_no);
        }
        ledger_log(d, EVT_PROCESS_RECOVERY, buf);
        n++;
    }
    return n;
}

/* Watch the control section written by seismorm. */
static void poll_control(qd_t *d)
{
    bhukampa_control_t c;
    shm_snapshot(&c, &d->shm->control, sizeof(c), &d->shm->control.seq);
    uint32_t scn = c.scenario < SCENARIO_COUNT ? c.scenario : SCENARIO_GORKHA_2015;

    if (c.scenario_generation != d->last_scn_gen) {
        d->last_scn_gen = c.scenario_generation;
        d->last_reset_gen = c.reset_generation;
        new_run(d, scn, EVT_SCENARIO_START, "scenario change");
    } else if (c.reset_generation != d->last_reset_gen) {
        d->last_reset_gen = c.reset_generation;
        new_run(d, scn, EVT_RESET, "operator reset");
    }
}

static void poll_clock(qd_t *d)
{
    double t = read_mesh_time(d->shm);
    /*
     * Scenario time running backwards means sensord restarted the replay:
     * that is a new run. Only worth a ledger entry if there was state to clear.
     */
    if (t + 1.0 < d->last_mesh_t) {
        if (d->q.mask != 0 || d->q.latched || d->q.false_alarm_rejections != 0) {
            new_run(d, d->q.scenario, EVT_RESET, "replay restarted");
        }
        d->q.now_s = t;
    }
    d->last_mesh_t = t;
}

static int handle_trigger(qd_t *d, const bhukampa_trigger_msg_t *m, uint32_t *tier_out)
{
    double mesh_t = read_mesh_time(d->shm);
    double now_s = mesh_t > m->trigger_time_s ? mesh_t : m->trigger_time_s;
    quorum_events_t ev;
    ev.n = 0;

    quorum_on_trigger(&d->q, m->station_idx, m->flags, m->trigger_time_s, now_s,
                      (double)m->peak_g, (double)m->pd_cm, (double)m->tau_c_s, &ev);
    ledger_drain(d, &ev);
    publish(d, now_s);              /* persist the latch BEFORE replying */
    *tier_out = d->q.tier;

    /* Detection-to-quorum latency: detectd decision -> state published. */
    uint64_t t_done = rt_now_ns();
    uint32_t us = (t_done > m->t_detect_ns && m->t_detect_ns != 0)
                      ? rt_ns_to_us(t_done - m->t_detect_ns) : 0;
    bhukampa_stats_block_t *sb = &d->shm->stats;
    shm_write_begin(&sb->seq);
    rt_record_latency_us(&sb->v, us);
    shm_write_end(&sb->seq);
    return 0;
}

int main(int argc, char **argv)
{
    int prio = BHUKAMPA_PRIO_QUORUMD, use_rt = 1, verbose = 0, opt;

    while ((opt = getopt(argc, argv, "p:Nvh")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'N': use_rt = 0; break;
        case 'v': verbose = 1; break;
        default:
            fprintf(stderr, "usage: quorumd [-p prio] [-N] [-v]\n");
            return 2;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    qd_t d;
    memset(&d, 0, sizeof(d));
    d.verbose = verbose;
    int adopted = 0;
    d.shm = rt_shm_map(1, &adopted);
    if (!d.shm) {
        rt_log(RT_LOG_ERROR, "quorumd: cannot map %s: %s", BHUKAMPA_SHM_NAME, strerror(errno));
        return 1;
    }

    ipc_server_t srv;
    if (ipc_server_create(&srv, d.shm, BHUKAMPA_IPC_SLOT_QUORUMD) != 0) {
        rt_log(RT_LOG_ERROR, "quorumd: cannot create channel: %s", strerror(errno));
        return 1;
    }
    if (use_rt) {
        if (rt_lock_memory() != 0) {
            rt_log(RT_LOG_WARN, "quorumd: mlockall failed: %s", strerror(errno));
        }
        if (rt_set_fifo_priority(prio) != 0) {
            rt_log(RT_LOG_WARN, "quorumd: SCHED_FIFO %d not granted: %s", prio, strerror(errno));
        }
    }

    /* A predecessor killed mid-write leaves a section counter odd: repair our own sections. */
    int rep_alert = shm_repair_seq(&d.shm->alert.seq);
    int rep_stats = shm_repair_seq(&d.shm->stats.seq);
    int rep_ledger = shm_repair_seq(&d.shm->ledger.seq);
    if (rep_ledger) {
        /* The interrupted append may have half-overwritten the oldest slot of a wrapped ring. */
        bhukampa_ledger_ring_t *lc = malloc(sizeof(*lc));
        if (lc) {
            bhukampa_ledger_snapshot(&d.shm->ledger, lc);
            if (bhukampa_ledger_verify(lc) == 1 && d.shm->ledger.count > 0) {
                shm_write_begin(&d.shm->ledger.seq);
                d.shm->ledger.count--;
                shm_write_end(&d.shm->ledger.seq);
            }
            free(lc);
        }
    }

    bhukampa_control_t c;
    shm_snapshot(&c, &d.shm->control, sizeof(c), &d.shm->control.seq);
    d.last_reset_gen = c.reset_generation;
    d.last_scn_gen = c.scenario_generation;
    d.last_mesh_t = read_mesh_time(d.shm);

    char buf[BHUKAMPA_SUMMARY_LEN];
    /* A sibling daemon may have created the vault a moment ago: that is not a respawn. */
    int has_history = d.shm->ledger.next_seq_no != 0 || d.shm->alert.tier != 0 ||
                      d.shm->alert.latched != 0 || d.shm->alert.event_mask != 0;
    if (adopted && has_history) {
        /* Respawn: rebuild the exact in-memory state from the vault. */
        bhukampa_alert_state_t a;
        shm_snapshot(&a, &d.shm->alert, sizeof(a), &d.shm->alert.seq);
        quorum_restore(&d.q, &a, d.last_mesh_t);
        snprintf(buf, sizeof(buf), "quorumd respawn: restored tier=%u alert_id=%u dispatched=%u n=%u",
                 d.q.tier, d.q.alert_id, d.q.dispatch_count, d.q.cluster_n);
        ledger_log(&d, EVT_PROCESS_RECOVERY, buf);
        publish(&d, d.last_mesh_t);
    } else {
        quorum_reset(&d.q, c.scenario < SCENARIO_COUNT ? c.scenario : SCENARIO_GORKHA_2015);
        snprintf(buf, sizeof(buf), "vault created scenario=%s runtime=%s",
                 bhukampa_scenario_label((int)d.q.scenario), rt_runtime_name());
        ledger_log(&d, EVT_SCENARIO_START, buf);
        publish(&d, 0.0);
    }
    if (rep_alert || rep_stats || rep_ledger) {
        snprintf(buf, sizeof(buf), "seqlock repaired after unclean death (alert=%d stats=%d ledger=%d)",
                 rep_alert, rep_stats, rep_ledger);
        ledger_log(&d, EVT_PROCESS_RECOVERY, buf);
        rt_log(RT_LOG_WARN, "quorumd: %s", buf);
    }
    if (drain_recovery(&d) > 0) {
        publish(&d, d.last_mesh_t);
    }
    rt_log(RT_LOG_INFO, "quorumd: runtime=%s prio=%d shm=%s tier=%u alert_id=%u latched=%u",
           rt_runtime_name(), prio, adopted ? "adopted" : "created", d.q.tier, d.q.alert_id,
           d.q.latched);

    while (!g_stop) {
        bhukampa_trigger_msg_t msg;
        int32_t token = 0;
        int n = ipc_server_recv(&srv, &msg, sizeof(msg), POLL_MS, &token);
        if (n < 0) {
            rt_log(RT_LOG_ERROR, "quorumd: receive failed: %s", strerror(errno));
            break;
        }

        poll_control(&d);
        poll_clock(&d);
        if (drain_recovery(&d) > 0) {
            publish(&d, d.last_mesh_t);
        }

        if (n > 0) {
            bhukampa_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            rep.magic = BHUKAMPA_MSG_MAGIC;
            rep.echo = (size_t)n == sizeof(msg) ? msg.station_idx : 0;
            if ((size_t)n != sizeof(msg)) {
                rep.status = BHUKAMPA_E_SIZE;
            } else if (msg.magic != BHUKAMPA_MSG_MAGIC) {
                rep.status = BHUKAMPA_E_MAGIC;
            } else if (msg.type != BHUKAMPA_MSG_TRIGGER) {
                rep.status = BHUKAMPA_E_TYPE;
            } else if (!valid_trigger(&msg)) {
                rep.status = BHUKAMPA_E_RANGE;
            }
            if (rep.status == 0) {
                uint32_t tier = 0;
                handle_trigger(&d, &msg, &tier);
                rep.tier = tier;
                d.msgs++;
            } else {
                rep.tier = d.q.tier;
                d.bad_msgs++;
            }
            ipc_server_reply(&srv, token, rep.status, &rep, sizeof(rep));
        }

        /* False-alarm timer runs on the mesh clock, not on message arrival. */
        quorum_events_t ev;
        ev.n = 0;
        quorum_tick(&d.q, d.last_mesh_t, &ev);
        uint64_t now = rt_now_ns();
        uint64_t period = d.q.latched ? PUBLISH_LATCHED_NS : PUBLISH_IDLE_NS;
        if (ev.n > 0 || now - d.last_publish_ns >= period) {
            ledger_drain(&d, &ev);
            publish(&d, d.last_mesh_t);
        }
    }

    uint32_t p50 = 0, p99 = 0;
    bhukampa_latency_stats_t snap;
    shm_snapshot(&snap, &d.shm->stats.v, sizeof(snap), &d.shm->stats.seq);
    rt_latency_percentiles(&snap, &p50, &p99);
    rt_log(RT_LOG_INFO,
           "quorumd: stop. msgs=%llu bad=%llu ledger=%llu resets=%llu tier=%u alert_id=%u "
           "dispatch=%u false_alarms=%u detect-to-quorum n=%llu p50=%uus p99=%uus max=%uus "
           "misses=%llu (%s)",
           (unsigned long long)d.msgs, (unsigned long long)d.bad_msgs,
           (unsigned long long)d.ledger_events, (unsigned long long)d.resets, d.q.tier,
           d.q.alert_id, d.q.dispatch_count, d.q.false_alarm_rejections,
           (unsigned long long)snap.sample_count, p50, p99, snap.max_us,
           (unsigned long long)snap.deadline_misses, rt_runtime_name());
    ipc_server_close(&srv);
    return 0;
}
