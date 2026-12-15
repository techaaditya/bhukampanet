/*
 * sensord - 100 Hz five-station waveform feeder (SCHED_FIFO 45).
 *
 * All scenario files are loaded into RAM at start-up, so the real-time loop
 * never touches the disk: a scenario switch is just a pointer change.
 *
 * QNX 8.0: an absolute-time CLOCK_MONOTONIC timer delivers a pulse every
 *          10 ms (timer_create + SIGEV_PULSE_INIT + TIMER_ABSTIME) to a
 *          private channel; each tick MsgSend()s one frame to detectd.
 * Host:    clock_nanosleep(TIMER_ABSTIME) + AF_UNIX sockets (simulation).
 *
 * Usage: sensord [-d scenario_dir] [-s 0..3] [-l] [-e] [-x speed] [-p prio]
 *                [-N] [-v]
 *   -l loop the scenario   -e exit when it ends   -x host-only speed-up
 *   -N skip SCHED_FIFO / mlockall   -v verbose
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "bhukampa_proto.h"
#include "bhukampa_shm.h"
#include "ipc.h"
#include "rt_util.h"

#ifdef __QNX__
#include <sys/neutrino.h>
#include <sys/netmgr.h>
#endif

typedef struct {
    bhukampa_scenario_header_t hdr;
    float *frames;                 /* num_frames * BHUKAMPA_NUM_STATIONS */
    int    loaded;
} scenario_t;

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int load_scenario(const char *dir, int id, scenario_t *sc)
{
    const char *file = bhukampa_scenario_file(id);
    char path[512];
    memset(sc, 0, sizeof(*sc));
    if (!file) {
        return -1;
    }
    snprintf(path, sizeof(path), "%s/%s", dir, file);

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        rt_log(RT_LOG_WARN, "sensord: cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    if (fread(&sc->hdr, sizeof(sc->hdr), 1, fp) != 1 ||
        sc->hdr.magic != BHUKAMPA_SCENARIO_MAGIC ||
        sc->hdr.version != BHUKAMPA_SCENARIO_VERSION ||
        sc->hdr.num_stations != BHUKAMPA_NUM_STATIONS ||
        sc->hdr.sample_rate_hz != BHUKAMPA_SAMPLE_RATE_HZ ||
        sc->hdr.num_frames == 0 || sc->hdr.num_frames > 600u * 100u) {
        rt_log(RT_LOG_ERROR, "sensord: %s has an invalid header", path);
        fclose(fp);
        return -1;
    }
    size_t n = (size_t)sc->hdr.num_frames * BHUKAMPA_NUM_STATIONS;
    sc->frames = malloc(n * sizeof(float));
    if (!sc->frames || fread(sc->frames, sizeof(float), n, fp) != n) {
        rt_log(RT_LOG_ERROR, "sensord: %s is truncated", path);
        free(sc->frames);
        sc->frames = NULL;
        fclose(fp);
        return -1;
    }
    fclose(fp);
    sc->loaded = 1;
    return 0;
}

typedef struct {
    bhukampa_shm_t *shm;
    ipc_client_t    detect;
    scenario_t      scn[SCENARIO_COUNT];
    int             active;
    uint32_t        frame;
    int             loop, exit_at_end, verbose, done_reported;
    uint32_t        last_scn_gen, last_reset_gen;
    uint64_t        sent, failed, blackout_dropped;
    uint64_t        max_late_ns, sum_late_ns, ticks;
} sensor_t;

static void switch_scenario(sensor_t *s, int id)
{
    if (id < 0 || id >= SCENARIO_COUNT || !s->scn[id].loaded) {
        rt_log(RT_LOG_WARN, "sensord: scenario %d unavailable, keeping %d", id, s->active);
        return;
    }
    s->active = id;
    s->frame = 0;
    s->done_reported = 0;
    rt_log(RT_LOG_INFO, "sensord: scenario -> %s (%u frames)",
           bhukampa_scenario_label(id), s->scn[id].hdr.num_frames);
}

/* One 10 ms tick: poll control section, build the frame, MsgSend to detectd. */
static void tick(sensor_t *s, uint64_t lateness_ns)
{
    bhukampa_control_t c;
    shm_snapshot(&c, &s->shm->control, sizeof(c), &s->shm->control.seq);

    if (c.scenario_generation != s->last_scn_gen) {
        s->last_scn_gen = c.scenario_generation;
        switch_scenario(s, (int)c.scenario);
    }
    if (c.reset_generation != s->last_reset_gen) {
        s->last_reset_gen = c.reset_generation;
        s->frame = 0;
        s->done_reported = 0;
    }

    s->ticks++;
    s->sum_late_ns += lateness_ns;
    if (lateness_ns > s->max_late_ns) {
        s->max_late_ns = lateness_ns;
    }

    const scenario_t *sc = &s->scn[s->active];
    if (s->frame >= sc->hdr.num_frames) {
        if (s->loop) {
            s->frame = 0;
        } else {
            if (!s->done_reported) {
                s->done_reported = 1;
                rt_log(RT_LOG_INFO, "sensord: scenario %s complete",
                       bhukampa_scenario_label(s->active));
            }
            if (s->exit_at_end) {
                g_stop = 1;
            }
            return;
        }
    }

    if (c.fault == BHUKAMPA_FAULT_SENSOR_BLACKOUT) {
        s->blackout_dropped++; /* sensor link lost: the frame never arrives */
        s->frame++;
        return;
    }

    bhukampa_sample_msg_t msg;
    bhukampa_reply_t rep;
    memset(&msg, 0, sizeof(msg));
    msg.magic = BHUKAMPA_MSG_MAGIC;
    msg.type = BHUKAMPA_MSG_SAMPLE;
    msg.version = BHUKAMPA_MSG_VERSION;
    msg.frame_idx = s->frame;
    msg.scenario = (uint32_t)s->active;
    msg.t_sensor_ns = rt_now_ns();
    memcpy(msg.accel_g, &sc->frames[(size_t)s->frame * BHUKAMPA_NUM_STATIONS],
           sizeof(msg.accel_g));

    if (ipc_client_call(&s->detect, &msg, sizeof(msg), &rep, sizeof(rep)) == 0 &&
        rep.magic == BHUKAMPA_MSG_MAGIC) {
        s->sent++;
    } else {
        s->failed++;
    }
    s->frame++;

    if (s->verbose && (s->frame % 1000u) == 0) {
        rt_log(RT_LOG_INFO, "sensord: frame %u sent=%llu failed=%llu max_late=%lluus",
               s->frame, (unsigned long long)s->sent, (unsigned long long)s->failed,
               (unsigned long long)(s->max_late_ns / 1000u));
    }
}

static void usage(void)
{
    fprintf(stderr, "usage: sensord [-d dir] [-s 0..3] [-l] [-e] [-x speed] [-p prio] [-N] [-v]\n");
}

int main(int argc, char **argv)
{
#ifdef __QNX__
    const char *dir = "/tmp/bhukampa/scenarios";
#else
    const char *dir = "data/scenarios";
#endif
    int prio = BHUKAMPA_PRIO_SENSORD, use_rt = 1, cli_scn = -1;
    double speed = 1.0;
    sensor_t s;
    memset(&s, 0, sizeof(s));

    int opt;
    while ((opt = getopt(argc, argv, "d:s:lex:p:Nvh")) != -1) {
        switch (opt) {
        case 'd': dir = optarg; break;
        case 's': cli_scn = atoi(optarg); break;
        case 'l': s.loop = 1; break;
        case 'e': s.exit_at_end = 1; break;
        case 'x': speed = atof(optarg); break;
        case 'p': prio = atoi(optarg); break;
        case 'N': use_rt = 0; break;
        case 'v': s.verbose = 1; break;
        default: usage(); return 2;
        }
    }
    if (speed < 1.0 || speed > 1000.0) {
        usage();
        return 2;
    }
#ifdef __QNX__
    speed = 1.0; /* real 100 Hz only on the target */
#endif

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    int adopted = 0;
    s.shm = rt_shm_map(1, &adopted);
    if (!s.shm) {
        rt_log(RT_LOG_ERROR, "sensord: cannot map %s: %s", BHUKAMPA_SHM_NAME, strerror(errno));
        return 1;
    }

    int loaded = 0;
    for (int i = 0; i < SCENARIO_COUNT; i++) {
        loaded += load_scenario(dir, i, &s.scn[i]) == 0;
    }
    if (loaded == 0) {
        rt_log(RT_LOG_ERROR, "sensord: no scenario files found in %s", dir);
        return 1;
    }

    bhukampa_control_t c;
    shm_snapshot(&c, &s.shm->control, sizeof(c), &s.shm->control.seq);
    s.last_scn_gen = c.scenario_generation;
    s.last_reset_gen = c.reset_generation;
    s.active = cli_scn >= 0 ? cli_scn : (int)c.scenario;
    if (s.active < 0 || s.active >= SCENARIO_COUNT || !s.scn[s.active].loaded) {
        for (s.active = 0; !s.scn[s.active].loaded; s.active++) { }
    }

    ipc_client_init(&s.detect, s.shm, BHUKAMPA_IPC_SLOT_DETECTD);

    if (use_rt) {
        if (rt_lock_memory() != 0) {
            rt_log(RT_LOG_WARN, "sensord: mlockall failed: %s", strerror(errno));
        }
        if (rt_set_fifo_priority(prio) != 0) {
            rt_log(RT_LOG_WARN, "sensord: SCHED_FIFO %d not granted: %s", prio, strerror(errno));
        }
    }
    rt_log(RT_LOG_INFO, "sensord: runtime=%s scenario=%s frames=%u prio=%d speed=%gx%s",
           rt_runtime_name(), bhukampa_scenario_label(s.active),
           s.scn[s.active].hdr.num_frames, prio, speed,
           speed > 1.0 ? " (accelerated: NOT valid timing evidence)" : "");

    const uint64_t period_ns = (uint64_t)((double)BHUKAMPA_TICK_NS / speed);
    uint64_t start_ns = rt_mono_ns();

#ifdef __QNX__
    /* Private channel receives the absolute-deadline timer pulses. FIXED_PRIORITY keeps this
     * thread at its SCHED_FIFO priority instead of adopting the pulse's priority; the first
     * QNX 8.0 pidin run showed sensord at 10 with a plain channel. */
    int chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY);
    int coid = chid >= 0 ? ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0) : -1;
    if (coid < 0) {
        rt_log(RT_LOG_ERROR, "sensord: pulse channel failed: %s", strerror(errno));
        return 1;
    }
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, BHUKAMPA_PULSE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) != 0) {
        rt_log(RT_LOG_ERROR, "sensord: timer_create failed: %s", strerror(errno));
        return 1;
    }
    struct itimerspec its;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    start_ns = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec + period_ns;
    its.it_value.tv_sec = (time_t)(start_ns / 1000000000ULL);
    its.it_value.tv_nsec = (long)(start_ns % 1000000000ULL);
    its.it_interval.tv_sec = 0;
    its.it_interval.tv_nsec = (long)period_ns;
    if (timer_settime(tid, TIMER_ABSTIME, &its, NULL) != 0) {
        rt_log(RT_LOG_ERROR, "sensord: timer_settime failed: %s", strerror(errno));
        return 1;
    }

    uint64_t k = 0;
    while (!g_stop) {
        struct _pulse pulse;
        int rcvid = MsgReceive(chid, &pulse, sizeof(pulse), NULL);
        if (rcvid < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (rcvid == 0 && pulse.code == BHUKAMPA_PULSE_TICK) {
            uint64_t due = start_ns + k * period_ns;
            uint64_t t = rt_mono_ns();
            tick(&s, t > due ? t - due : 0);
            k++;
        }
    }
    timer_delete(tid);
#else
    uint64_t due = start_ns + period_ns;
    while (!g_stop) {
        struct timespec ts;
        ts.tv_sec = (time_t)(due / 1000000000ULL);
        ts.tv_nsec = (long)(due % 1000000000ULL);
        int rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        if (rc == EINTR) {
            continue;
        }
        uint64_t t = rt_mono_ns();
        tick(&s, t > due ? t - due : 0);
        due += period_ns;
    }
#endif

    rt_log(RT_LOG_INFO,
           "sensord: stop. ticks=%llu sent=%llu failed=%llu blackout_dropped=%llu "
           "lateness avg=%lluus max=%lluus reconnects=%llu",
           (unsigned long long)s.ticks, (unsigned long long)s.sent,
           (unsigned long long)s.failed, (unsigned long long)s.blackout_dropped,
           (unsigned long long)(s.ticks ? s.sum_late_ns / s.ticks / 1000u : 0),
           (unsigned long long)(s.max_late_ns / 1000u),
           (unsigned long long)s.detect.reconnects);
    ipc_client_close(&s.detect);
    for (int i = 0; i < SCENARIO_COUNT; i++) {
        free(s.scn[i].frames);
    }
    return 0;
}
