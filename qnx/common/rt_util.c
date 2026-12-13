/*
 * rt_util.c - cross-platform real-time helpers (QNX 8.0 native / POSIX host).
 */
#include "rt_util.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNX__
#include <sys/neutrino.h>
#include <sys/slog2.h>
#include <sys/syspage.h>
#endif

/* ------------------------------------------------------------------ clocks */
const char *rt_runtime_name(void)
{
#ifdef __QNX__
    return "qnx8-qemu";
#else
    return "host-posix-sim";
#endif
}

uint64_t rt_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t rt_now_ns(void)
{
#ifdef __QNX__
    static uint64_t cps = 0;
    if (cps == 0) {
        cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    }
    return (uint64_t)(((unsigned __int128)ClockCycles() * 1000000000ULL) / cps);
#else
    return rt_mono_ns();
#endif
}

/* -------------------------------------------------------- scheduling / mem */
int rt_set_fifo_priority(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    return sched_setscheduler(0, SCHED_FIFO, &sp) == 0 ? 0 : -1;
}

int rt_lock_memory(void)
{
    return mlockall(MCL_CURRENT | MCL_FUTURE) == 0 ? 0 : -1;
}

/* ----------------------------------------------------------------- logging */
void rt_log(int level, const char *fmt, ...)
{
    char buf[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

#ifdef __QNX__
    static slog2_buffer_t slog_buf;
    static int slog_ready = 0;
    if (!slog_ready) {
        slog2_buffer_set_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.buffer_set_name = "bhukampa";
        cfg.num_buffers = 1;
        cfg.verbosity_level = SLOG2_INFO;
        cfg.buffer_config[0].buffer_name = "main";
        cfg.buffer_config[0].num_pages = 4;
        if (slog2_register(&cfg, &slog_buf, 0) == 0) {
            slog2_set_default_buffer(slog_buf);
            slog_ready = 1;
        } else {
            slog_ready = -1; /* do not retry; fall back to stderr only */
        }
    }
    if (slog_ready > 0) {
        uint8_t sev = (level == RT_LOG_ERROR) ? SLOG2_ERROR
                    : (level == RT_LOG_WARN)  ? SLOG2_WARNING
                                              : SLOG2_INFO;
        slog2c(NULL, 0, sev, buf);
    }
#endif
    /* stderr on host, and on QNX so the QEMU serial console shows it too. */
    fprintf(stderr, "[%s] %s\n",
            level == RT_LOG_ERROR ? "ERR" : level == RT_LOG_WARN ? "WRN" : "INF",
            buf);
}

/* -------------------------------------------------------- shared-memory map */
static void sleep_1ms(void)
{
    struct timespec ts = { 0, 1000000L };
    nanosleep(&ts, NULL);
}

/*
 * Several daemons may start at the same instant and all call this with
 * create != 0. O_EXCL elects exactly one initialiser; the others wait (up to
 * ~200 ms) for it to size and stamp the vault, then adopt it. A vault that is
 * valid but from another layout version is re-initialised (create only).
 */
bhukampa_shm_t *rt_shm_map(int create, int *adopted)
{
    int creator = 0;
    int fd = -1;

    if (create) {
        fd = shm_open(BHUKAMPA_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0666);
        if (fd >= 0) {
            creator = 1;
        } else if (errno != EEXIST) {
            return NULL;
        }
    }
    if (fd < 0) {
        fd = shm_open(BHUKAMPA_SHM_NAME, O_RDWR, 0666);
        if (fd < 0) {
            return NULL;
        }
    }
    if (creator && ftruncate(fd, (off_t)sizeof(bhukampa_shm_t)) != 0) {
        int e = errno;
        close(fd);
        shm_unlink(BHUKAMPA_SHM_NAME);
        errno = e;
        return NULL;
    }

    struct stat st;
    for (int tries = 0;; tries++) {
        if (fstat(fd, &st) != 0) {
            int e = errno;
            close(fd);
            errno = e;
            return NULL;
        }
        if ((size_t)st.st_size >= sizeof(bhukampa_shm_t)) {
            break;
        }
        if (tries >= 200) {
            if (!create || ftruncate(fd, (off_t)sizeof(bhukampa_shm_t)) != 0) {
                int e = create ? errno : ENOENT;
                close(fd);
                errno = e;
                return NULL;
            }
            break;
        }
        sleep_1ms(); /* the creator has not sized the object yet */
    }

    void *p = mmap(NULL, sizeof(bhukampa_shm_t), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    int e = errno;
    close(fd);
    if (p == MAP_FAILED) {
        errno = e;
        return NULL;
    }

    bhukampa_shm_t *shm = (bhukampa_shm_t *)p;
    uint32_t magic = __atomic_load_n(&shm->magic, __ATOMIC_ACQUIRE);
    for (int tries = 0; !creator && magic == 0 && tries < 200; tries++) {
        sleep_1ms(); /* another process is initialising the fresh vault */
        magic = __atomic_load_n(&shm->magic, __ATOMIC_ACQUIRE);
    }
    int valid = !creator && magic == BHUKAMPA_SHM_MAGIC && shm->version == BHUKAMPA_SHM_VERSION;

    if (adopted) {
        *adopted = valid ? 1 : 0;
    }
    if (valid) {
        return shm; /* latches from the previous incarnation are preserved */
    }
    if (!create) {
        munmap(p, sizeof(bhukampa_shm_t));
        errno = EINVAL;
        return NULL;
    }

    memset(shm, 0, sizeof(*shm));
    shm->version = BHUKAMPA_SHM_VERSION;
    shm->created_ns = rt_mono_ns();
    shm->control.scenario = SCENARIO_GORKHA_2015;
    shm->alert.scenario = SCENARIO_GORKHA_2015;
    __atomic_store_n(&shm->magic, BHUKAMPA_SHM_MAGIC, __ATOMIC_RELEASE);
    return shm;
}

bhukampa_shm_t *rt_shm_map_ro(void)
{
    int fd = shm_open(BHUKAMPA_SHM_NAME, O_RDONLY, 0);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(bhukampa_shm_t)) {
        close(fd);
        errno = ENOENT;
        return NULL;
    }
    void *p = mmap(NULL, sizeof(bhukampa_shm_t), PROT_READ, MAP_SHARED, fd, 0);
    int e = errno;
    close(fd);
    if (p == MAP_FAILED) {
        errno = e;
        return NULL;
    }
    const bhukampa_shm_t *shm = (const bhukampa_shm_t *)p;
    if (__atomic_load_n(&shm->magic, __ATOMIC_ACQUIRE) != BHUKAMPA_SHM_MAGIC ||
        shm->version != BHUKAMPA_SHM_VERSION) {
        munmap(p, sizeof(bhukampa_shm_t));
        errno = EINVAL;
        return NULL;
    }
    return (bhukampa_shm_t *)p;
}

void rt_shm_unlink(void)
{
    shm_unlink(BHUKAMPA_SHM_NAME);
}

/* ------------------------------------------------------------ latency stats */
/*
 * Upper bounds (exclusive, microseconds) of histogram buckets 0..30; bucket 31
 * collects everything >= 47731 us. Geometric spacing, ratio ~1.35 (e*27/20+1).
 */
static const uint32_t k_bucket_edge_us[BHUKAMPA_HIST_BUCKETS - 1] = {
    4, 6, 9, 13, 18, 25, 34, 46, 63, 86, 117, 158, 214, 289, 391, 528,
    713, 963, 1301, 1757, 2372, 3203, 4325, 5839, 7883, 10643, 14369,
    19399, 26189, 35356, 47731
};

uint32_t rt_latency_bucket_edge_us(int i)
{
    return (i >= 0 && i < BHUKAMPA_HIST_BUCKETS - 1) ? k_bucket_edge_us[i] : 0u;
}

#define BHUKAMPA_DEADLINE_US 10000u /* 10 ms detection-to-quorum budget */

void rt_record_latency_us(bhukampa_latency_stats_t *s, uint32_t us)
{
    unsigned b = 0;
    while (b < BHUKAMPA_HIST_BUCKETS - 1 && us >= k_bucket_edge_us[b]) {
        b++;
    }

    if (s->sample_count == 0 || us < s->min_us) {
        s->min_us = us;
    }
    if (us > s->max_us) {
        s->max_us = us;
    }
    if (us > BHUKAMPA_DEADLINE_US) {
        s->deadline_misses++;
    }
    s->histogram[b]++;
    s->window_us[s->window_head % BHUKAMPA_LATENCY_WINDOW] = us;
    s->window_head++;
    s->sample_count++;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

void rt_latency_percentiles(const bhukampa_latency_stats_t *s,
                            uint32_t *p50_us, uint32_t *p99_us)
{
    uint32_t n = s->window_head < BHUKAMPA_LATENCY_WINDOW
                     ? s->window_head
                     : BHUKAMPA_LATENCY_WINDOW;
    uint32_t tmp[BHUKAMPA_LATENCY_WINDOW];

    if (n == 0) {
        *p50_us = 0;
        *p99_us = 0;
        return;
    }
    memcpy(tmp, s->window_us, n * sizeof(uint32_t));
    qsort(tmp, n, sizeof(uint32_t), cmp_u32);

    /* Nearest-rank percentile: index = ceil(p/100 * n) - 1. */
    uint32_t i50 = (n * 50u + 99u) / 100u;
    uint32_t i99 = (n * 99u + 99u) / 100u;
    *p50_us = tmp[(i50 ? i50 : 1u) - 1u];
    *p99_us = tmp[(i99 ? i99 : 1u) - 1u];
}

uint32_t rt_latency_percentile_us(const bhukampa_latency_stats_t *s, unsigned pct)
{
    uint32_t n = s->window_head < BHUKAMPA_LATENCY_WINDOW ? s->window_head : BHUKAMPA_LATENCY_WINDOW;
    uint32_t tmp[BHUKAMPA_LATENCY_WINDOW];
    if (n == 0 || pct == 0 || pct > 100) {
        return 0;
    }
    memcpy(tmp, s->window_us, n * sizeof(uint32_t));
    qsort(tmp, n, sizeof(uint32_t), cmp_u32);
    uint32_t i = (n * pct + 99u) / 100u;   /* ceil(pct/100 * n) */
    return tmp[(i ? i : 1u) - 1u];
}
