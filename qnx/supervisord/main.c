/*
 * supervisord - kernel-reaped self-healing supervisor (SCHED_FIFO 62).
 *
 * Creates a clean vault, starts the workers in dependency order with
 * posix_spawn(), then blocks in waitid(P_ALL, WEXITED): the kernel wakes it the
 * instant any worker dies (no polling). The dead worker is respawned
 * immediately; the death-to-spawn and death-to-ready times are stamped with
 * rt_now_ns(), counted in stats.supervisor_restarts / last_restart_ms and
 * posted to the vault's recovery mailbox, from which quorumd appends a
 * hash-chained ledger entry (the ledger has a single writer by design).
 *
 * Worker start order: quorumd -> detectd -> seismorm -> bridged (optional,
 * skipped if the binary is absent) -> sensord. A worker that dies 8 times
 * within 5 s is given up on (logged) instead of fork-bombing the target.
 *
 * Requests: a hardened bridged cannot signal or spawn, so operator requests
 * (kill detectd/quorumd as a fault injection, start/stop stormd) arrive as a word
 * in the vault plus SIGUSR1 from seismorm, and only this process acts on them.
 *
 * Shutdown: a dedicated thread owns SIGINT/SIGTERM, sends SIGTERM to every
 * worker (SIGKILL after a grace period) and the reaper loop drains the exits;
 * the vault is unlinked unless -k was given.
 *
 * Usage: supervisord [-N] [--best-effort] [-b bindir] [-k] [-v] [-- sensord-args...]
 *   -N            workers run without SCHED_FIFO / mlockall (host development)
 *   --best-effort comparison baseline: workers get no real-time priority
 *   -k            keep (adopt) an existing vault instead of starting clean
 */
#include <errno.h>
#include <libgen.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bhukampa_proto.h"
#include "bhukampa_shm.h"
#include "rt_util.h"

extern char **environ;

#define MAX_EXTRA_ARGS    24
#define LOOP_WINDOW_NS    5000000000ULL
#define LOOP_MAX_RESTARTS 8
#define READY_TIMEOUT_NS  1000000000ULL
#define TERM_GRACE_MS     2500
#define STORM_DURATION_S  600

typedef struct {
    const char *name;
    int         optional;      /* skip silently if the binary is missing */
    int         ipc_slot;      /* published channel to wait for, -1 if none */
    pid_t       pid;           /* 0 = not running */
    uint32_t    restarts;
    uint64_t    recent[LOOP_MAX_RESTARTS];
    uint32_t    recent_n;
    int         given_up;
} worker_t;

static worker_t g_w[] = {
    { "quorumd",  0, BHUKAMPA_IPC_SLOT_QUORUMD, 0, 0, {0}, 0, 0 },
    { "detectd",  0, BHUKAMPA_IPC_SLOT_DETECTD, 0, 0, {0}, 0, 0 },
    { "seismorm", 0, -1,                        0, 0, {0}, 0, 0 },
    { "bridged",  1, -1,                        0, 0, {0}, 0, 0 },
    { "sensord",  0, -1,                        0, 0, {0}, 0, 0 },
};
#define NWORKERS ((int)(sizeof(g_w) / sizeof(g_w[0])))

static bhukampa_shm_t *g_shm;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_stop;
static volatile int g_all_dead;
static pid_t g_storm_pid;
static uint32_t g_storm_pending;   /* BHUKAMPA_REQ_STORM_* to start once the running storm exits */
static char g_bindir[256];
static int g_no_rt, g_verbose;
static char *g_extra[MAX_EXTRA_ARGS];
static int g_extra_n;

static void sleep_us(long us)
{
    struct timespec ts = { us / 1000000L, (us % 1000000L) * 1000L };
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------- spawn */
/*
 * posix_spawn() children inherit the caller's scheduling policy, and this
 * process runs SCHED_FIFO 62: reset every child to SCHED_OTHER so a worker that
 * fails to obtain its own real-time priority (or stormd) can never run at 62.
 * Also clear the signal mask: the supervisor blocks SIGINT/SIGTERM/SIGUSR1 (its
 * signal thread owns them) and the mask is inherited, so children would never
 * see the shutdown SIGTERM.
 */
static int spawn_path(pid_t *pid_out, const char *path, char *const argv[])
{
    posix_spawnattr_t attr;
    sigset_t none;
    struct sched_param sp;
    sigemptyset(&none);
    memset(&sp, 0, sizeof(sp));
#ifdef __QNX__
    sp.sched_priority = 10;     /* QNX SCHED_OTHER default priority */
#endif
    posix_spawnattr_init(&attr);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setschedpolicy(&attr, SCHED_OTHER);
    posix_spawnattr_setschedparam(&attr, &sp);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSCHEDULER |
                                        POSIX_SPAWN_SETSCHEDPARAM);
    int rc = posix_spawn(pid_out, path, NULL, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    return 0;
}

static int spawn_worker(worker_t *w)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", g_bindir, w->name);
    if (access(path, X_OK) != 0) {
        return -1;
    }
    char *argv[MAX_EXTRA_ARGS + 4];
    int n = 0;
    argv[n++] = (char *)w->name;
    if (g_no_rt) {
        argv[n++] = (char *)"-N";
    }
    if (g_verbose && strcmp(w->name, "seismorm") != 0) {
        argv[n++] = (char *)"-v";
    }
    if (!strcmp(w->name, "sensord")) {
        for (int i = 0; i < g_extra_n; i++) {
            argv[n++] = g_extra[i];
        }
    }
    argv[n] = NULL;

    pid_t pid = 0;
    if (spawn_path(&pid, path, argv) != 0) {
        return -1;
    }
    w->pid = pid;
    return 0;
}

static void set_flag(uint32_t bit, int on)
{
    if (on) {
        atomic_fetch_or_explicit(&g_shm->recovery.flags, bit, memory_order_acq_rel);
    } else {
        atomic_fetch_and_explicit(&g_shm->recovery.flags, ~bit, memory_order_acq_rel);
    }
    shm_bump_generation(g_shm);
}

/* Wait until the worker's published channel carries its own pid. */
static uint64_t wait_ready(const worker_t *w, uint64_t t_from)
{
    if (w->ipc_slot < 0) {
        return 0;
    }
    for (;;) {
        uint64_t v = atomic_load_explicit(&g_shm->ipc.slot[w->ipc_slot], memory_order_acquire);
        if ((pid_t)(v >> 32) == w->pid && (v & 0xFFFFFFFFu) != 0) {
            return rt_now_ns() - t_from;
        }
        if (rt_now_ns() - t_from > READY_TIMEOUT_NS || g_stop) {
            return 0;
        }
        sleep_us(200);
    }
}

static int loop_guard_tripped(worker_t *w, uint64_t now)
{
    w->recent[w->recent_n % LOOP_MAX_RESTARTS] = now;
    w->recent_n++;
    if (w->recent_n < LOOP_MAX_RESTARTS) {
        return 0;
    }
    uint64_t oldest = w->recent[w->recent_n % LOOP_MAX_RESTARTS];
    return now - oldest < LOOP_WINDOW_NS;
}

static void handle_death(worker_t *w, const siginfo_t *info, uint64_t t_death)
{
    int sig = 0, code = 0;
    if (info->si_code == CLD_KILLED || info->si_code == CLD_DUMPED) {
        sig = info->si_status;
    } else {
        code = info->si_status;
    }
    pid_t old = w->pid;
    w->pid = 0;

    pthread_mutex_lock(&g_lock);
    int stopping = g_stop;
    pthread_mutex_unlock(&g_lock);
    if (stopping) {
        return;
    }
    if (loop_guard_tripped(w, t_death)) {
        w->given_up = 1;
        rt_log(RT_LOG_ERROR, "supervisord: %s died %d times in 5 s: giving up", w->name,
               LOOP_MAX_RESTARTS);
        return;
    }

    pthread_mutex_lock(&g_lock);
    int rc = g_stop ? -2 : spawn_worker(w);
    pthread_mutex_unlock(&g_lock);
    uint64_t t_spawn = rt_now_ns();
    if (rc == -2) {
        return;
    }
    if (rc != 0) {
        rt_log(RT_LOG_ERROR, "supervisord: respawn of %s failed: %s", w->name, strerror(errno));
        return;
    }
    w->restarts++;
    uint64_t ready_ns = wait_ready(w, t_death);
    uint64_t spawn_ns = t_spawn - t_death;
    uint64_t total_ns = ready_ns ? ready_ns : spawn_ns;

    uint32_t total_restarts = __atomic_add_fetch(&g_shm->stats.v.supervisor_restarts, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_shm->stats.v.last_restart_ms, (uint32_t)((total_ns + 500000u) / 1000000u),
                     __ATOMIC_RELAXED);

    bhukampa_recovery_entry_t e;
    memset(&e, 0, sizeof(e));
    snprintf(e.name, sizeof(e.name), "%s", w->name);
    e.restart_no = total_restarts;
    e.new_pid = (uint32_t)w->pid;
    e.term_signal = sig;
    e.exit_code = code;
    e.spawn_us = rt_ns_to_us(spawn_ns);
    e.ready_us = ready_ns ? rt_ns_to_us(ready_ns) : 0;
    shm_recovery_post(&g_shm->recovery, &e);
    shm_bump_generation(g_shm);

    rt_log(RT_LOG_INFO,
           "supervisord: %s pid %d %s %d -> respawned pid %d: death->spawn %.3f ms%s (restart #%u, %s)",
           w->name, (int)old, sig ? "killed by signal" : "exited with", sig ? sig : code, (int)w->pid,
           (double)spawn_ns / 1.0e6, ready_ns ? "" : " (no ready signal)", total_restarts,
           rt_runtime_name());
    if (ready_ns) {
        rt_log(RT_LOG_INFO, "supervisord: %s death->ready %.3f ms", w->name, (double)ready_ns / 1.0e6);
    }
}

/* ----------------------------------------------------------- stop handling */
static void terminate_children(int sig)
{
    if (g_storm_pid > 0) {
        kill(g_storm_pid, sig);
    }
    for (int i = NWORKERS - 1; i >= 0; i--) {     /* reverse start order */
        if (g_w[i].pid > 0) {
            kill(g_w[i].pid, sig);
        }
    }
}

static worker_t *find_by_name(const char *name)
{
    for (int i = 0; i < NWORKERS; i++) {
        if (!strcmp(g_w[i].name, name)) {
            return &g_w[i];
        }
    }
    return NULL;
}

/* Start stormd in the requested mode. Caller holds g_lock and has checked g_storm_pid == 0. */
static void start_storm(uint32_t req)
{
    char path[512], dur[16], thr[16];
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    snprintf(path, sizeof(path), "%s/stormd", g_bindir);
    snprintf(dur, sizeof(dur), "%d", STORM_DURATION_S);
    snprintf(thr, sizeof(thr), "%ld", cpus < 1 ? 2 : cpus > 8 ? 8 : cpus);
    char *argv[] = { (char *)"stormd", (char *)"--mode",
                     (char *)(req == BHUKAMPA_REQ_STORM_PROTECTED ? "protected" : "unprotected"),
                     (char *)"--duration", dur, (char *)"--threads", thr, NULL };
    pid_t pid = 0;
    if (access(path, X_OK) == 0 && spawn_path(&pid, path, argv) == 0) {
        g_storm_pid = pid;
        set_flag(BHUKAMPA_SUP_STORM_UNPROT, req == BHUKAMPA_REQ_STORM_UNPROTECTED);
        set_flag(BHUKAMPA_SUP_STORM_ACTIVE, 1);
        rt_log(RT_LOG_WARN, "supervisord: CPU storm started (pid %d, %s)", (int)pid,
               req == BHUKAMPA_REQ_STORM_PROTECTED ? "protected" : "unprotected");
    } else {
        rt_log(RT_LOG_ERROR, "supervisord: cannot start stormd: %s", strerror(errno));
    }
}

/* Execute one request posted by seismorm (called from the signal thread). */
static void handle_request(void)
{
    uint32_t req = atomic_exchange_explicit(&g_shm->recovery.request, BHUKAMPA_REQ_NONE,
                                            memory_order_acq_rel);
    pthread_mutex_lock(&g_lock);
    if (g_stop || req == BHUKAMPA_REQ_NONE) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    switch (req) {
    case BHUKAMPA_REQ_KILL_DETECTD:
    case BHUKAMPA_REQ_KILL_QUORUMD: {
        worker_t *w = find_by_name(req == BHUKAMPA_REQ_KILL_DETECTD ? "detectd" : "quorumd");
        if (w && w->pid > 0) {
            rt_log(RT_LOG_WARN, "supervisord: FAULT INJECTION: SIGKILL %s pid %d on operator request",
                   w->name, (int)w->pid);
            kill(w->pid, SIGKILL);
        }
        break;
    }
    case BHUKAMPA_REQ_STORM_PROTECTED:
    case BHUKAMPA_REQ_STORM_UNPROTECTED:
        if (g_storm_pid == 0) {
            start_storm(req);
        } else {
            /* Switching mode: stop the running storm, the reaper starts the new one. */
            g_storm_pending = req;
            kill(g_storm_pid, SIGTERM);
        }
        break;
    case BHUKAMPA_REQ_STORM_OFF:
        g_storm_pending = BHUKAMPA_REQ_NONE;
        if (g_storm_pid > 0) {
            kill(g_storm_pid, SIGTERM);
        }
        break;
    default:
        break;
    }
    pthread_mutex_unlock(&g_lock);
}

static void *signal_thread(void *arg)
{
    sigset_t *set = (sigset_t *)arg;
    int sig = 0;
    for (;;) {
        if (sigwait(set, &sig) != 0) {
            sig = SIGTERM;
        }
        if (sig != SIGUSR1) {
            break;
        }
        handle_request();   /* an operator request, not a shutdown */
    }
    pthread_mutex_lock(&g_lock);
    g_stop = 1;
    terminate_children(SIGTERM);
    pthread_mutex_unlock(&g_lock);
    rt_log(RT_LOG_INFO, "supervisord: signal %d: stopping workers", sig);

    for (int waited = 0; waited < TERM_GRACE_MS && !g_all_dead; waited += 10) {
        sleep_us(10000);
    }
    if (!g_all_dead) {
        rt_log(RT_LOG_WARN, "supervisord: grace period over, sending SIGKILL");
        pthread_mutex_lock(&g_lock);
        terminate_children(SIGKILL);
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

static worker_t *find_by_pid(pid_t pid)
{
    for (int i = 0; i < NWORKERS; i++) {
        if (g_w[i].pid == pid) {
            return &g_w[i];
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int keep_vault = 0, best_effort = 0;
    g_bindir[0] = '\0';

    int i = 1;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        } else if (!strcmp(argv[i], "-N")) {
            g_no_rt = 1;
        } else if (!strcmp(argv[i], "--best-effort")) {
            best_effort = 1;
        } else if (!strcmp(argv[i], "-k")) {
            keep_vault = 1;
        } else if (!strcmp(argv[i], "-v")) {
            g_verbose = 1;
        } else if (!strcmp(argv[i], "-b") && i + 1 < argc) {
            snprintf(g_bindir, sizeof(g_bindir), "%s", argv[++i]);
        } else {
            fprintf(stderr,
                    "usage: supervisord [-N] [--best-effort] [-b bindir] [-k] [-v] [-- sensord-args...]\n");
            return 2;
        }
    }
    for (; i < argc && g_extra_n < MAX_EXTRA_ARGS; i++) {
        g_extra[g_extra_n++] = argv[i];
    }
    if (best_effort) {
        g_no_rt = 1;   /* equal, non-real-time scheduling for every worker */
    }
    if (g_bindir[0] == '\0') {
        char self[512];
        snprintf(self, sizeof(self), "%s", argv[0]);
        snprintf(g_bindir, sizeof(g_bindir), "%s", dirname(self));
    }

    /* Own SIGINT/SIGTERM in one thread so the reaper never races a signal. */
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (!keep_vault) {
        rt_shm_unlink();   /* clean boot: no stale latches from an old run */
    }
    int adopted = 0;
    g_shm = rt_shm_map(1, &adopted);
    if (!g_shm) {
        rt_log(RT_LOG_ERROR, "supervisord: cannot map %s: %s", BHUKAMPA_SHM_NAME, strerror(errno));
        return 1;
    }
    if (!g_no_rt) {
        if (rt_lock_memory() != 0) {
            rt_log(RT_LOG_WARN, "supervisord: mlockall failed: %s", strerror(errno));
        }
        if (rt_set_fifo_priority(BHUKAMPA_PRIO_SUPERVISORD) != 0) {
            rt_log(RT_LOG_WARN, "supervisord: SCHED_FIFO %d not granted: %s", BHUKAMPA_PRIO_SUPERVISORD,
                   strerror(errno));
        }
    }
    rt_log(RT_LOG_INFO, "supervisord: runtime=%s vault=%s mode=%s bindir=%s", rt_runtime_name(),
           adopted ? "adopted" : "created",
           best_effort ? "best-effort (no real-time priorities)" : g_no_rt ? "no-rt" : "real-time",
           g_bindir);

    atomic_store_explicit(&g_shm->recovery.request, BHUKAMPA_REQ_NONE, memory_order_release);
    atomic_store_explicit(&g_shm->recovery.flags, best_effort ? BHUKAMPA_SUP_BEST_EFFORT : 0u,
                          memory_order_release);
    atomic_store_explicit(&g_shm->recovery.supervisor_pid, (uint32_t)getpid(), memory_order_release);

    pthread_t th;
    if (pthread_create(&th, NULL, signal_thread, &set) != 0) {
        rt_log(RT_LOG_ERROR, "supervisord: cannot start signal thread");
        return 1;
    }

    /* Strict dependency order; a service must publish its channel before the next starts. */
    for (int k = 0; k < NWORKERS; k++) {
        pthread_mutex_lock(&g_lock);
        int rc = g_stop ? -2 : spawn_worker(&g_w[k]);
        pthread_mutex_unlock(&g_lock);
        if (rc == -2) {
            break;
        }
        if (rc != 0) {
            if (g_w[k].optional) {
                rt_log(RT_LOG_INFO, "supervisord: optional %s not present, skipping", g_w[k].name);
                continue;
            }
            rt_log(RT_LOG_ERROR, "supervisord: cannot start %s: %s", g_w[k].name, strerror(errno));
            kill(getpid(), SIGTERM);   /* process-directed: the signal thread takes it */
            break;
        }
        uint64_t t0 = rt_now_ns();
        uint64_t r = wait_ready(&g_w[k], t0);
        if (g_w[k].ipc_slot >= 0 && r == 0 && !g_stop) {
            rt_log(RT_LOG_WARN, "supervisord: %s did not publish its channel within 1 s", g_w[k].name);
        }
        if (g_w[k].ipc_slot < 0) {
            sleep_us(30000);   /* resource manager / feeder: brief settle */
        }
        rt_log(RT_LOG_INFO, "supervisord: started %s pid %d", g_w[k].name, (int)g_w[k].pid);
    }

    /* Reaper: block in the kernel; wake only when a worker actually dies. */
    for (;;) {
        siginfo_t info;
        memset(&info, 0, sizeof(info));
        if (waitid(P_ALL, 0, &info, WEXITED) != 0) {
            if (errno == EINTR) {
                continue;
            }
            break;   /* ECHILD: nothing left to supervise */
        }
        uint64_t t_death = rt_now_ns();
        worker_t *w = find_by_pid(info.si_pid);
        if (w) {
            handle_death(w, &info, t_death);
        } else if (info.si_pid == g_storm_pid) {
            pthread_mutex_lock(&g_lock);
            g_storm_pid = 0;
            set_flag(BHUKAMPA_SUP_STORM_ACTIVE, 0);
            set_flag(BHUKAMPA_SUP_STORM_UNPROT, 0);
            rt_log(RT_LOG_INFO, "supervisord: CPU storm ended");
            if (g_storm_pending != BHUKAMPA_REQ_NONE && !g_stop) {
                uint32_t next = g_storm_pending;
                g_storm_pending = BHUKAMPA_REQ_NONE;
                start_storm(next);
            }
            pthread_mutex_unlock(&g_lock);
        }
    }

    g_all_dead = 1;
    if (!g_stop) {
        kill(getpid(), SIGTERM);   /* wake the signal thread so it can exit */
    }
    pthread_join(th, NULL);

    atomic_store_explicit(&g_shm->recovery.supervisor_pid, 0u, memory_order_release);
    atomic_store_explicit(&g_shm->recovery.flags, 0u, memory_order_release);
    uint32_t restarts = __atomic_load_n(&g_shm->stats.v.supervisor_restarts, __ATOMIC_RELAXED);
    rt_log(RT_LOG_INFO, "supervisord: all workers stopped, total restarts=%u (%s)", restarts,
           rt_runtime_name());
    if (!keep_vault) {
        rt_shm_unlink();
    }
    return 0;
}
