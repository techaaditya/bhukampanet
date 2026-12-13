/*
 * ipc.c - QNX MsgSend/MsgReceive backend and POSIX socket host backend.
 */
#include "ipc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rt_util.h"

#ifdef __QNX__
#include <sys/neutrino.h>
#include <sys/netmgr.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#endif

static void sleep_ms(long ms)
{
    struct timespec ts = { 0, ms * 1000000L };
    nanosleep(&ts, NULL);
}

/* Errors that mean "the server I was attached to is gone or restarted". */
static int is_stale_peer(int err)
{
    return err == EBADF || err == ESRCH || err == ECONNRESET || err == EPIPE ||
           err == ENOTCONN || err == ECONNREFUSED || err == ENOENT || err == ENXIO;
}

#ifdef __QNX__
/* =================================================================== QNX */

int ipc_server_create(ipc_server_t *srv, bhukampa_shm_t *shm, int slot)
{
    memset(srv, 0, sizeof(*srv));
    srv->shm = shm;
    srv->slot = slot;
    srv->listen_fd = srv->conn_fd = -1;

    srv->chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY | _NTO_CHF_COID_DISCONNECT);
    if (srv->chid < 0) {
        return -1;
    }
    uint64_t word = ((uint64_t)(uint32_t)getpid() << 32) | (uint32_t)srv->chid;
    atomic_store_explicit(&shm->ipc.slot[slot], word, memory_order_release);
    return 0;
}

int ipc_server_recv(ipc_server_t *srv, void *buf, size_t cap, int timeout_ms,
                    int32_t *token)
{
    struct _msg_info info;

    if (timeout_ms >= 0) {
        uint64_t ns = (uint64_t)timeout_ms * 1000000ULL;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &ns, NULL);
    }
    int rcvid = MsgReceive(srv->chid, buf, cap, &info);
    if (rcvid < 0) {
        return (errno == ETIMEDOUT || errno == EINTR) ? 0 : -1;
    }
    if (rcvid == 0) {
        return 0; /* pulse (e.g. client disconnect): nothing to handle */
    }
    *token = rcvid;
    return (int)info.srcmsglen;
}

int ipc_server_reply(ipc_server_t *srv, int32_t token, int32_t status,
                     const void *reply, size_t reply_len)
{
    (void)srv;
    return MsgReply(token, status, reply, reply_len) == -1 ? -1 : 0;
}

void ipc_server_close(ipc_server_t *srv)
{
    atomic_store_explicit(&srv->shm->ipc.slot[srv->slot], 0, memory_order_release);
    if (srv->chid >= 0) {
        ChannelDestroy(srv->chid);
        srv->chid = -1;
    }
}

void ipc_client_init(ipc_client_t *cl, bhukampa_shm_t *shm, int slot)
{
    memset(cl, 0, sizeof(*cl));
    cl->shm = shm;
    cl->slot = slot;
    cl->coid = -1;
    cl->fd = -1;
}

static int client_attach(ipc_client_t *cl)
{
    uint64_t word = atomic_load_explicit(&cl->shm->ipc.slot[cl->slot],
                                         memory_order_acquire);
    if (word == 0) {
        errno = ENOENT;
        return -1;
    }
    pid_t pid = (pid_t)(word >> 32);
    int chid = (int)(word & 0xFFFFFFFFu);
    int coid = ConnectAttach(ND_LOCAL_NODE, pid, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid < 0) {
        return -1;
    }
    cl->coid = coid;
    return 0;
}

static void client_detach(ipc_client_t *cl)
{
    if (cl->coid >= 0) {
        ConnectDetach(cl->coid);
        cl->coid = -1;
    }
}

void ipc_client_close(ipc_client_t *cl)
{
    client_detach(cl);
}

static int client_send_once(ipc_client_t *cl, const void *msg, size_t n,
                            void *reply, size_t cap)
{
    uint64_t ns = (uint64_t)IPC_CALL_TIMEOUT_MS * 1000000ULL;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
    return MsgSend(cl->coid, msg, n, reply, cap); /* server status, or -1 */
}

#else
/* ================================================================== host */

static void host_sock_path(char *out, size_t cap, int slot)
{
    const char *dir = getenv("BHUKAMPA_SOCK_DIR");
    snprintf(out, cap, "%s/%s", (dir && *dir) ? dir : "/tmp",
             slot == BHUKAMPA_IPC_SLOT_DETECTD ? "bhukampa_detect.sock"
                                               : "bhukampa_quorum.sock");
}

/* Fill a sockaddr_un; fails (ENAMETOOLONG) rather than truncating a path. */
static int fill_sockaddr(struct sockaddr_un *sa, const char *path)
{
    size_t n = strlen(path);
    memset(sa, 0, sizeof(*sa));
    sa->sun_family = AF_UNIX;
    if (n >= sizeof(sa->sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(sa->sun_path, path, n);
    return 0;
}

int ipc_server_create(ipc_server_t *srv, bhukampa_shm_t *shm, int slot)
{
    memset(srv, 0, sizeof(*srv));
    srv->shm = shm;
    srv->slot = slot;
    srv->chid = -1;
    srv->conn_fd = -1;
    signal(SIGPIPE, SIG_IGN);

    host_sock_path(srv->path, sizeof(srv->path), slot);
    srv->listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (srv->listen_fd < 0) {
        return -1;
    }
    struct sockaddr_un sa;
    if (fill_sockaddr(&sa, srv->path) != 0) {
        int e = errno;
        close(srv->listen_fd);
        srv->listen_fd = -1;
        errno = e;
        return -1;
    }
    unlink(srv->path);
    if (bind(srv->listen_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        listen(srv->listen_fd, 4) != 0) {
        int e = errno;
        close(srv->listen_fd);
        srv->listen_fd = -1;
        errno = e;
        return -1;
    }
    atomic_store_explicit(&shm->ipc.slot[slot],
                          ((uint64_t)(uint32_t)getpid() << 32) | 1u,
                          memory_order_release);
    return 0;
}

int ipc_server_recv(ipc_server_t *srv, void *buf, size_t cap, int timeout_ms,
                    int32_t *token)
{
    struct pollfd p[2];
    p[0].fd = srv->listen_fd;
    p[0].events = POLLIN;
    p[0].revents = 0;
    p[1].fd = srv->conn_fd; /* negative fd is ignored by poll() */
    p[1].events = POLLIN;
    p[1].revents = 0;

    int r = poll(p, 2, timeout_ms);
    if (r <= 0) {
        return (r < 0 && errno != EINTR) ? -1 : 0;
    }
    if (p[0].revents & POLLIN) {
        int fd = accept(srv->listen_fd, NULL, NULL);
        if (fd >= 0) {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            if (srv->conn_fd >= 0) {
                close(srv->conn_fd); /* a restarted client replaces the old one */
            }
            srv->conn_fd = fd;
        }
        return 0;
    }
    if (srv->conn_fd >= 0 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
        ssize_t n = recv(srv->conn_fd, buf, cap, MSG_TRUNC);
        if (n <= 0) {
            close(srv->conn_fd);
            srv->conn_fd = -1;
            return 0;
        }
        *token = srv->conn_fd;
        return (int)n;
    }
    return 0;
}

int ipc_server_reply(ipc_server_t *srv, int32_t token, int32_t status,
                     const void *reply, size_t reply_len)
{
    if (token != srv->conn_fd || reply_len > 1024) {
        errno = EBADF;
        return -1;
    }
    uint8_t pkt[4 + 1024];
    memcpy(pkt, &status, 4);
    if (reply_len) {
        memcpy(pkt + 4, reply, reply_len);
    }
    return send(srv->conn_fd, pkt, 4 + reply_len, MSG_NOSIGNAL) < 0 ? -1 : 0;
}

void ipc_server_close(ipc_server_t *srv)
{
    atomic_store_explicit(&srv->shm->ipc.slot[srv->slot], 0, memory_order_release);
    if (srv->conn_fd >= 0) {
        close(srv->conn_fd);
        srv->conn_fd = -1;
    }
    if (srv->listen_fd >= 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
        unlink(srv->path);
    }
}

void ipc_client_init(ipc_client_t *cl, bhukampa_shm_t *shm, int slot)
{
    memset(cl, 0, sizeof(*cl));
    cl->shm = shm;
    cl->slot = slot;
    cl->coid = -1;
    cl->fd = -1;
    signal(SIGPIPE, SIG_IGN);
}

static int client_attach(ipc_client_t *cl)
{
    char path[108];
    host_sock_path(path, sizeof(path), cl->slot);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un sa;
    if (fill_sockaddr(&sa, path) != 0 ||
        connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    cl->fd = fd;
    return 0;
}

static void client_detach(ipc_client_t *cl)
{
    if (cl->fd >= 0) {
        close(cl->fd);
        cl->fd = -1;
    }
}

void ipc_client_close(ipc_client_t *cl)
{
    client_detach(cl);
}

static int client_send_once(ipc_client_t *cl, const void *msg, size_t n,
                            void *reply, size_t cap)
{
    if (send(cl->fd, msg, n, MSG_NOSIGNAL) < 0) {
        return -1;
    }
    struct pollfd p = { cl->fd, POLLIN, 0 };
    int r = poll(&p, 1, IPC_CALL_TIMEOUT_MS);
    if (r == 0) {
        errno = ETIMEDOUT;
        return -1;
    }
    if (r < 0) {
        return -1;
    }
    uint8_t pkt[4 + 1024];
    ssize_t got = recv(cl->fd, pkt, sizeof(pkt), 0);
    if (got < 4) {
        errno = ECONNRESET;
        return -1;
    }
    int32_t status;
    memcpy(&status, pkt, 4);
    size_t payload = (size_t)got - 4;
    if (payload > cap) {
        payload = cap;
    }
    if (payload && reply) {
        memcpy(reply, pkt + 4, payload);
    }
    return status;
}
#endif /* __QNX__ */

/* ============================================================ shared logic */
static int client_is_attached(const ipc_client_t *cl)
{
#ifdef __QNX__
    return cl->coid >= 0;
#else
    return cl->fd >= 0;
#endif
}

int ipc_client_call(ipc_client_t *cl, const void *msg, size_t msg_len,
                    void *reply, size_t reply_cap)
{
    uint64_t now = rt_mono_ns();

    if (!client_is_attached(cl)) {
        if (now < cl->retry_after_ns) {
            errno = EAGAIN; /* cooling down after a failed reconnect */
            cl->failures++;
            return -1;
        }
        if (client_attach(cl) != 0) {
            cl->retry_after_ns = now + IPC_RECONNECT_COOLDOWN_NS;
            cl->failures++;
            return -1;
        }
        cl->reconnects++;
    }

    int rc = client_send_once(cl, msg, msg_len, reply, reply_cap);
    if (rc >= 0) {
        return rc;
    }

    /* Stale channel (server killed / restarted) or timeout: re-attach once. */
    int err = errno;
    if (!is_stale_peer(err) && err != ETIMEDOUT) {
        cl->failures++;
        return -1;
    }
    client_detach(cl);
    sleep_ms(1);
    if (client_attach(cl) != 0) {
        cl->retry_after_ns = rt_mono_ns() + IPC_RECONNECT_COOLDOWN_NS;
        cl->failures++;
        return -1;
    }
    cl->reconnects++;
    rc = client_send_once(cl, msg, msg_len, reply, reply_cap);
    if (rc < 0) {
        client_detach(cl);
        cl->retry_after_ns = rt_mono_ns() + IPC_RECONNECT_COOLDOWN_NS;
        cl->failures++;
        return -1;
    }
    return rc;
}
