/*
 * stormd - CPU and memory contention generator for the scheduling experiment.
 *
 *   stormd --mode <protected|unprotected> [--duration 20] [--threads 2] [-v]
 *
 * Each thread runs tight floating-point loops plus a strided read-modify-write
 * sweep over an 8 MiB buffer (defeats the caches), for --duration seconds.
 *
 *   protected    stormd runs at low priority (QNX SCHED_OTHER prio 10; on a POSIX
 *                host nice +10). With the workers on SCHED_FIFO 45..62 the
 *                kernel preempts the storm deterministically.
 *   unprotected  stormd keeps the default priority: with the workers started
 *                `supervisord --best-effort` everything competes on equal terms.
 *
 * On exit it prints ONE JSON line with the wall time and the CPU time each
 * thread really received, so an experiment can show how much CPU the storm got
 * instead of assuming it. It never touches the shared-memory vault.
 */
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "bhukampa_proto.h"
#include "rt_util.h"

#define BUF_BYTES    (8u * 1024u * 1024u)
#define MAX_THREADS  16
#define MAX_DURATION 600

static volatile sig_atomic_t g_stop = 0;
static volatile double g_sink;          /* defeats dead-code elimination */

typedef struct {
    pthread_t thread;
    int       index;
    double    deadline_s;               /* CLOCK_MONOTONIC seconds */
    double    cpu_s;                    /* result: thread CPU time */
    uint64_t  iterations;               /* result */
    int       ok;
} worker_t;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double thread_cpu_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void *storm_thread(void *arg)
{
    worker_t *w = (worker_t *)arg;
    uint8_t *buf = malloc(BUF_BYTES);
    if (!buf) {
        return NULL;
    }
    memset(buf, w->index + 1, BUF_BYTES);

    double x = 0.5 + 0.1 * w->index, acc = 0.0;
    uint64_t it = 0;
    size_t pos = (size_t)w->index * 4099u;
    double t0 = thread_cpu_s();

    while (!g_stop) {
        for (int k = 0; k < 4000; k++) {                  /* floating-point burn */
            x = sin(x) * cos(x + 1.0) + sqrt(fabs(x) + 1.0);
            acc += x * 1e-9;
        }
        for (int k = 0; k < 2000; k++) {                  /* cache-thrashing sweep */
            pos = (pos + 64u * 129u + 7u) % BUF_BYTES;
            buf[pos] = (uint8_t)(buf[pos] + (uint8_t)k + 1u);
        }
        it++;
        if ((it & 0x3Fu) == 0 && mono_s() >= w->deadline_s) {
            break;
        }
    }
    w->cpu_s = thread_cpu_s() - t0;
    w->iterations = it;
    w->ok = 1;
    g_sink = acc + (double)buf[pos];
    free(buf);
    return NULL;
}

static int apply_low_priority(void)
{
#ifdef __QNX__
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = BHUKAMPA_PRIO_STORMD;            /* 10 */
    return pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp) == 0 ? 0 : -1;
#else
    errno = 0;
    return setpriority(PRIO_PROCESS, 0, 10) == 0 ? 0 : -1;   /* new threads inherit */
#endif
}

int main(int argc, char **argv)
{
    int protected_mode = 1, threads = 2, duration = 20, verbose = 0, opt;
    static const struct option longopts[] = {
        { "mode", required_argument, NULL, 'm' },
        { "duration", required_argument, NULL, 'd' },
        { "threads", required_argument, NULL, 't' },
        { "verbose", no_argument, NULL, 'v' },
        { NULL, 0, NULL, 0 }
    };

    while ((opt = getopt_long(argc, argv, "m:d:t:v", longopts, NULL)) != -1) {
        switch (opt) {
        case 'm':
            if (!strcmp(optarg, "protected")) protected_mode = 1;
            else if (!strcmp(optarg, "unprotected")) protected_mode = 0;
            else goto usage;
            break;
        case 'd': duration = atoi(optarg); break;
        case 't': threads = atoi(optarg); break;
        case 'v': verbose = 1; break;
        default: goto usage;
        }
    }
    if (duration < 1 || duration > MAX_DURATION || threads < 1 || threads > MAX_THREADS) {
        goto usage;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int prio_ok = 1;
    if (protected_mode && apply_low_priority() != 0) {
        prio_ok = 0;
        rt_log(RT_LOG_WARN, "stormd: could not lower priority: %s", strerror(errno));
    }
    rt_log(RT_LOG_INFO, "stormd: mode=%s threads=%d duration=%ds runtime=%s", protected_mode ? "protected" : "unprotected",
           threads, duration, rt_runtime_name());

    worker_t w[MAX_THREADS];
    memset(w, 0, sizeof(w));
    double start = mono_s();
    int started = 0;
    for (int i = 0; i < threads; i++) {
        w[i].index = i;
        w[i].deadline_s = start + duration;
        if (pthread_create(&w[i].thread, NULL, storm_thread, &w[i]) != 0) {
            rt_log(RT_LOG_ERROR, "stormd: pthread_create failed");
            break;
        }
        started++;
    }
    for (int i = 0; i < started; i++) {
        pthread_join(w[i].thread, NULL);
    }
    double wall = mono_s() - start;

    printf("{\"tool\":\"stormd\",\"runtime\":\"%s\",\"mode\":\"%s\",\"priority_lowered\":%s,"
           "\"threads\":%d,\"duration_requested_s\":%d,\"wall_s\":%.3f,\"cpu_s_per_thread\":[",
           rt_runtime_name(), protected_mode ? "protected" : "unprotected",
           (protected_mode && prio_ok) ? "true" : "false",
           started, duration, wall);
    uint64_t total_it = 0;
    for (int i = 0; i < started; i++) {
        printf("%s%.3f", i ? "," : "", w[i].cpu_s);
        total_it += w[i].iterations;
    }
    printf("],\"iterations\":%llu,\"completed\":%s}\n", (unsigned long long)total_it,
           (started == threads && !g_stop) ? "true" : "false");
    if (verbose) {
        for (int i = 0; i < started; i++) {
            rt_log(RT_LOG_INFO, "stormd: thread %d cpu %.3f s of %.3f s wall (%.0f%%), %llu iterations", i,
                   w[i].cpu_s, wall, wall > 0 ? 100.0 * w[i].cpu_s / wall : 0.0,
                   (unsigned long long)w[i].iterations);
        }
    }
    return started == threads ? 0 : 1;

usage:
    fprintf(stderr, "usage: stormd --mode <protected|unprotected> [--duration 1..%d] [--threads 1..%d] [-v]\n",
            MAX_DURATION, MAX_THREADS);
    return 2;
}
