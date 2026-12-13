/*
 * bridged - hardened telemetry streamer (SCHED_FIFO 12, below every worker).
 *
 * Reads the vault READ-ONLY and serves newline-delimited JSON to the host over a
 * non-blocking TCP socket (default port 9100): a "hello" on connect, then a
 * "frame" every 50 ms (20 Hz) carrying the 5 new raw samples per station since
 * the previous frame, the alert, the latency statistics and the ledger tail.
 * Control commands arrive as one-line JSON and are forwarded through
 * bk_remote_ctl() (devctl on /dev/bhukampa/ctl, or the host control socket).
 * This process never signals, spawns or reprioritises anything.
 *
 * Least privilege (QNX): once the socket is bound and the priority is set,
 * procmgr_ability() denies and locks PROCMGR_AID_PRIORITY, _SPAWN and _SIGNAL
 * for the rest of the process lifetime.
 *
 * It can never delay detection: every write is non-blocking, a slow client only
 * loses telemetry frames (counted) and is dropped if it stalls for 5 s.
 *
 * Usage: bridged [-p port] [-b bind_addr] [--serial] [-N] [-v]
 *   --serial   additionally write the JSONL stream to stdout (serial console)
 *   -N         no SCHED_FIFO (host development)
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "bhukampa_proto.h"
#include "bhukampa_shm.h"
#include "bk_snapshot.h"
#include "rt_util.h"

#ifdef __QNX__
#ifndef EOK
#define EOK 0
#endif
#include <sys/procmgr.h>
#endif

#define BRIDGE_PORT_DEFAULT 9100
#define MAX_CLIENTS         4
#define OUT_QUEUE_BYTES     (256u * 1024u)
#define IN_LINE_MAX         512
#define STALL_DROP_NS       5000000000ULL
#define TICK_NS             50000000ULL
#define CMD_MIN_GAP_NS      200000000ULL   /* at most 5 commands per second per client */

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

typedef struct {
    int      fd;                  /* -1 = free */
    char    *out;                 /* pending bytes [off, len) */
    size_t   out_len, out_off;
    char     in[IN_LINE_MAX];
    size_t   in_len;
    int      discarding;          /* skipping an over-long line */
    uint64_t stalled_since_ns;    /* 0 = draining normally */
    uint64_t last_cmd_ns;
    uint64_t frames_dropped;
} client_t;

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static int queue(client_t *c, const char *data, size_t n)
{
    if (c->out_off == c->out_len) {
        c->out_off = c->out_len = 0;
    }
    if (c->out_len - c->out_off + n > OUT_QUEUE_BYTES) {
        return -1;
    }
    if (c->out_len + n > OUT_QUEUE_BYTES) {   /* compact */
        memmove(c->out, c->out + c->out_off, c->out_len - c->out_off);
        c->out_len -= c->out_off;
        c->out_off = 0;
    }
    memcpy(c->out + c->out_len, data, n);
    c->out_len += n;
    return 0;
}

static void flush(client_t *c, uint64_t now)
{
    while (c->out_off < c->out_len) {
        ssize_t n = send(c->fd, c->out + c->out_off, c->out_len - c->out_off, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            c->out_off += (size_t)n;
            c->stalled_since_ns = 0;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            if (c->stalled_since_ns == 0) {
                c->stalled_since_ns = now;
            }
            return;
        }
        c->stalled_since_ns = now - STALL_DROP_NS - 1;   /* hard error: drop */
        return;
    }
    c->stalled_since_ns = 0;
}

static void drop_client(client_t *c)
{
    if (c->fd >= 0) {
        close(c->fd);
    }
    free(c->out);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

#ifdef __QNX__
/* Deny and lock everything a network-facing telemetry process must never need. */
static int drop_privileges(void)
{
    int rc = procmgr_ability(0,
        PROCMGR_ADN_ROOT    | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PRIORITY,
        PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PRIORITY,
        PROCMGR_ADN_ROOT    | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
        PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
        PROCMGR_ADN_ROOT    | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SIGNAL,
        PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SIGNAL,
        PROCMGR_AID_EOL);
    return rc == EOK ? 0 : -1;
}
#endif

static int open_listener(const char *addr, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, addr, &sa.sin_addr) != 1) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 4) != 0 || set_nonblock(fd) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static void accept_client(int lfd, client_t *cl, const bhukampa_shm_t *shm, char *hello, int verbose)
{
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) {
        return;
    }
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (cl[i].fd < 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0 || set_nonblock(fd) != 0) {
        close(fd);
        return;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    client_t *c = &cl[slot];
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->out = malloc(OUT_QUEUE_BYTES);
    if (!c->out) {
        drop_client(c);
        return;
    }
    size_t n = bk_json_hello(shm, hello, BK_JSON_HELLO_MAX);
    if (bk_json_truncated() || queue(c, hello, n) != 0) {
        drop_client(c);
        return;
    }
    if (verbose) {
        rt_log(RT_LOG_INFO, "bridged: client connected (slot %d)", slot);
    }
}

static void read_commands(client_t *c, uint64_t now)
{
    char buf[256];
    ssize_t n = recv(c->fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        c->stalled_since_ns = now - STALL_DROP_NS - 1;   /* peer closed */
        return;
    }
    for (ssize_t i = 0; i < n; i++) {
        char ch = buf[i];
        if (ch == '\n') {
            if (!c->discarding && c->in_len > 0) {
                char reply[256];
                size_t rl;
                if (now - c->last_cmd_ns < CMD_MIN_GAP_NS && c->last_cmd_ns != 0) {
                    rl = (size_t)snprintf(reply, sizeof(reply),
                                          "{\"type\":\"ack\",\"ok\":false,\"error_code\":%d,"
                                          "\"message\":\"rate limited\"}\n", EBUSY);
                } else {
                    c->last_cmd_ns = now;
                    rl = bk_run_command(c->in, c->in_len, bk_remote_ctl, reply, sizeof(reply));
                }
                if (rl > 0) {
                    queue(c, reply, rl);
                }
            }
            c->in_len = 0;
            c->discarding = 0;
        } else if (!c->discarding) {
            if (c->in_len < sizeof(c->in)) {
                c->in[c->in_len++] = ch;
            } else {
                c->discarding = 1;   /* over-long line: ignore up to the newline */
                c->in_len = 0;
            }
        }
    }
}

int main(int argc, char **argv)
{
    int port = BRIDGE_PORT_DEFAULT, use_rt = 1, verbose = 0, serial = 0;
#ifdef __QNX__
    const char *bind_addr = "0.0.0.0";   /* QEMU hostfwd reaches the guest NIC, not loopback */
#else
    const char *bind_addr = "127.0.0.1";
#endif

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "-b") && i + 1 < argc) {
            bind_addr = argv[++i];
        } else if (!strcmp(argv[i], "--serial")) {
            serial = 1;
        } else if (!strcmp(argv[i], "-N")) {
            use_rt = 0;
        } else if (!strcmp(argv[i], "-v")) {
            verbose = 1;
        } else {
            fprintf(stderr, "usage: bridged [-p port] [-b bind_addr] [--serial] [-N] [-v]\n");
            return 2;
        }
    }
    if (port < 1 || port > 65535) {
        fprintf(stderr, "bridged: bad port\n");
        return 2;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    const bhukampa_shm_t *shm = NULL;
    for (int tries = 0; tries < 100 && !g_stop && !(shm = rt_shm_map_ro()); tries++) {
        struct timespec ts = { 0, 50000000L };
        nanosleep(&ts, NULL);
    }
    if (!shm) {
        rt_log(RT_LOG_ERROR, "bridged: cannot map %s read-only: %s", BHUKAMPA_SHM_NAME, strerror(errno));
        return 1;
    }
    int lfd = open_listener(bind_addr, port);
    if (lfd < 0) {
        rt_log(RT_LOG_ERROR, "bridged: cannot listen on %s:%d: %s", bind_addr, port, strerror(errno));
        return 1;
    }
    if (serial) {
        set_nonblock(STDOUT_FILENO);
    }
    if (use_rt && rt_set_fifo_priority(BHUKAMPA_PRIO_BRIDGED) != 0) {
        rt_log(RT_LOG_WARN, "bridged: SCHED_FIFO %d not granted: %s", BHUKAMPA_PRIO_BRIDGED, strerror(errno));
    }

#ifdef __QNX__
    if (drop_privileges() != 0) {
        rt_log(RT_LOG_ERROR, "bridged: procmgr_ability() failed: %s - refusing to run unhardened",
               strerror(errno));
        return 1;
    }
    rt_log(RT_LOG_INFO, "bridged: hardened: PRIORITY, SPAWN and SIGNAL abilities denied and locked");
#else
    rt_log(RT_LOG_WARN, "bridged: host build: procmgr_ability() hardening is QNX-only and NOT applied");
#endif
    rt_log(RT_LOG_INFO, "bridged: runtime=%s listening on %s:%d (vault read-only)%s", rt_runtime_name(),
           bind_addr, port, serial ? ", serial JSONL on stdout" : "");

    client_t cl[MAX_CLIENTS];
    memset(cl, 0, sizeof(cl));
    for (int i = 0; i < MAX_CLIENTS; i++) {
        cl[i].fd = -1;
    }
    char *frame = malloc(BK_JSON_FRAME_MAX);
    char *hello = malloc(BK_JSON_HELLO_MAX);
    if (!frame || !hello) {
        return 1;
    }
    bk_bridge_state_t bst;
    bk_bridge_init(&bst);

    uint64_t next = rt_mono_ns() + TICK_NS;
    uint64_t frames = 0, build_fail = 0, dropped_total = 0, serial_drops = 0;

    while (!g_stop) {
        struct pollfd p[1 + MAX_CLIENTS];
        int owner[1 + MAX_CLIENTS];
        int np = 0;
        p[np].fd = lfd;
        p[np].events = POLLIN;
        owner[np++] = -1;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (cl[i].fd >= 0) {
                p[np].fd = cl[i].fd;
                p[np].events = POLLIN | (cl[i].out_off < cl[i].out_len ? POLLOUT : 0);
                owner[np++] = i;
            }
        }
        uint64_t now = rt_mono_ns();
        int wait_ms = next > now ? (int)((next - now + 999999ULL) / 1000000ULL) : 0;
        int r = poll(p, (nfds_t)np, wait_ms);
        now = rt_mono_ns();
        if (r > 0) {
            for (int k = 0; k < np; k++) {
                if (!p[k].revents) {
                    continue;
                }
                if (owner[k] < 0) {
                    accept_client(lfd, cl, shm, hello, verbose);
                    continue;
                }
                client_t *c = &cl[owner[k]];
                if (p[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    c->stalled_since_ns = now - STALL_DROP_NS - 1;
                } else {
                    if (p[k].revents & POLLIN) {
                        read_commands(c, now);
                    }
                    if (p[k].revents & POLLOUT) {
                        flush(c, now);
                    }
                }
            }
        }

        if (now >= next) {
            next += TICK_NS;
            if (next < now) {
                next = now + TICK_NS;   /* fell behind: do not burst */
            }
            size_t n = bk_json_frame(&bst, shm, now, frame, BK_JSON_FRAME_MAX);
            if (bk_json_truncated() || n == 0) {
                build_fail++;
            } else {
                frames++;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (cl[i].fd < 0) {
                        continue;
                    }
                    if (queue(&cl[i], frame, n) != 0) {
                        cl[i].frames_dropped++;   /* slow client: lose the frame, never block */
                        dropped_total++;
                    }
                    flush(&cl[i], now);
                }
                if (serial && write(STDOUT_FILENO, frame, n) < 0 && errno == EAGAIN) {
                    serial_drops++;
                }
            }
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (cl[i].fd >= 0 && cl[i].stalled_since_ns != 0 && now - cl[i].stalled_since_ns > STALL_DROP_NS) {
                if (verbose) {
                    rt_log(RT_LOG_INFO, "bridged: dropping stalled/closed client %d (%llu frames lost)", i,
                           (unsigned long long)cl[i].frames_dropped);
                }
                drop_client(&cl[i]);
            }
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (cl[i].fd >= 0) {
            drop_client(&cl[i]);
        }
    }
    close(lfd);
    rt_log(RT_LOG_INFO, "bridged: stop. frames=%llu build_failures=%llu client_frames_dropped=%llu "
           "serial_drops=%llu (%s)", (unsigned long long)frames, (unsigned long long)build_fail,
           (unsigned long long)dropped_total, (unsigned long long)serial_drops, rt_runtime_name());
    return 0;
}
