/*
 * seismorm - /dev/bhukampa resource manager (SCHED_FIFO 25).
 *
 * QNX Neutrino 8.0 (#ifdef __QNX__): a native resource manager built on
 * dispatch_create() / iofunc_func_init() / resmgr_attach(). It registers
 *
 *   /dev/bhukampa/status   JSON: tier, epicenter, facility S-wave ETAs, restarts
 *   /dev/bhukampa/mesh     JSON: all 5 stations (+ last 128 raw samples each)
 *   /dev/bhukampa/ledger   JSON: SHA-256 chained events, chain verification
 *   /dev/bhukampa/stats    JSON: detection-to-quorum / sample-to-detect latency
 *   /dev/bhukampa/ctl      io_devctl: RESET, SCENARIO, FAULT, GET_STATS
 *
 * Each open() of a JSON node takes one coherent snapshot of the vault, so
 * `cat` and multi-chunk reads see a single consistent document. Re-open for a
 * fresh one. devctl input is validated (magic, range, size, write access).
 *
 * POSIX host fallback (simulation only): the same documents are mirrored as
 * files in $BHUKAMPA_DEV_DIR (default /tmp/bhukampa_dev) and control requests
 * arrive on the Unix socket ctl.sock in that directory.
 *
 * seismorm is the only writer of the vault's control section.
 *
 * Usage: seismorm [-p prio] [-N] [-d dev_dir (host)] [-v]
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bhukampa_proto.h"
#include "bhukampa_shm.h"
#include "bk_snapshot.h"
#include "rt_util.h"

#ifdef __QNX__
#ifndef EOK
#define EOK 0
#endif
#include <devctl.h>
/* resmgr handler prototypes take RESMGR_OCB_T; the default is void *, which
 * makes io_funcs.read/devctl assignments incompatible. Found by the first
 * real qcc compile (SDP 8.0). Defined before any resmgr header. */
struct _iofunc_ocb;
#define RESMGR_OCB_T struct _iofunc_ocb
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#endif

static volatile sig_atomic_t g_stop = 0;
static bhukampa_shm_t *g_shm;
static int g_verbose;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;   /* no SA_RESTART: blocking calls must return */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

#ifdef __QNX__
/* =============================================================== QNX native */

typedef enum { NODE_STATUS, NODE_MESH, NODE_LEDGER, NODE_STATS, NODE_CTL, NODE_COUNT } node_kind_t;

typedef struct {
    iofunc_attr_t attr;            /* must be first: resmgr hands us &attr */
    node_kind_t   kind;
} node_t;

typedef struct {
    iofunc_ocb_t ocb;              /* must be first */
    char        *buf;              /* snapshot taken at open() */
    size_t       len;
} snap_ocb_t;

static const char *const k_node_name[NODE_COUNT] = { "status", "mesh", "ledger", "stats", "ctl" };
static const size_t k_node_cap[NODE_COUNT] = {
    BK_JSON_STATUS_MAX, BK_JSON_MESH_MAX, BK_JSON_LEDGER_MAX, BK_JSON_STATS_MAX, 0
};
static node_t g_nodes[NODE_COUNT];
static iofunc_mount_t g_mount;
static iofunc_funcs_t g_ocb_funcs;

static size_t build_json(node_kind_t k, char *buf, size_t cap)
{
    switch (k) {
    case NODE_STATUS: return bk_json_status(g_shm, buf, cap);
    case NODE_MESH:   return bk_json_mesh(g_shm, buf, cap);
    case NODE_LEDGER: return bk_json_ledger(g_shm, buf, cap);
    case NODE_STATS:  return bk_json_stats(g_shm, buf, cap);
    default:          return 0;
    }
}

static iofunc_ocb_t *snap_ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr)
{
    (void)ctp;
    node_t *n = (node_t *)attr;
    snap_ocb_t *o = calloc(1, sizeof(*o));
    if (!o) {
        errno = ENOMEM;
        return NULL;
    }
    if (n->kind != NODE_CTL) {
        o->buf = malloc(k_node_cap[n->kind]);
        if (!o->buf) {
            free(o);
            errno = ENOMEM;
            return NULL;
        }
        o->len = build_json(n->kind, o->buf, k_node_cap[n->kind]);
        if (bk_json_truncated()) {   /* never serve a cut-off document */
            free(o->buf);
            free(o);
            errno = EIO;
            return NULL;
        }
    }
    return &o->ocb;
}

static void snap_ocb_free(iofunc_ocb_t *ocb)
{
    snap_ocb_t *o = (snap_ocb_t *)ocb;
    free(o->buf);
    free(o);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    snap_ocb_t *o = (snap_ocb_t *)ocb;
    size_t off = (size_t)ocb->offset;
    size_t left = off < o->len ? o->len - off : 0;
    size_t n = left < (size_t)msg->i.nbytes ? left : (size_t)msg->i.nbytes;

    _IO_SET_READ_NBYTES(ctp, (int)n);
    if (n > 0) {
        SETIOV(ctp->iov, o->buf + off, n);
        ocb->offset += (off_t)n;
        ocb->attr->flags |= IOFUNC_ATTR_ATIME;
        return _RESMGR_NPARTS(1);
    }
    return _RESMGR_NPARTS(0);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, iofunc_ocb_t *ocb)
{
    node_t *n = (node_t *)ocb->attr;
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }
    if (n->kind != NODE_CTL) {
        return ENOTTY;
    }

    void *data = _DEVCTL_DATA(msg->i);
    int nbytes = 0, rc = EOK;
    int writable = (ocb->ioflag & _IO_FLAG_WR) != 0;

    switch (msg->i.dcmd) {
    case DCMD_BHUKAMPA_RESET:
        rc = writable ? bk_ctl_reset(g_shm) : EBADF;
        break;
    case DCMD_BHUKAMPA_SCENARIO:
        if (!writable) {
            rc = EBADF;
        } else if ((size_t)msg->i.nbytes < sizeof(bhukampa_scenario_ctl_t)) {
            rc = EINVAL;
        } else {
            const bhukampa_scenario_ctl_t *r = (const bhukampa_scenario_ctl_t *)data;
            rc = bk_ctl_scenario(g_shm, r->magic, r->scenario);
        }
        break;
    case DCMD_BHUKAMPA_FAULT:
        if (!writable) {
            rc = EBADF;
        } else if ((size_t)msg->i.nbytes < sizeof(bhukampa_fault_ctl_t)) {
            rc = EINVAL;
        } else {
            const bhukampa_fault_ctl_t *r = (const bhukampa_fault_ctl_t *)data;
            rc = bk_ctl_fault(g_shm, r->magic, r->fault);
        }
        break;
    case DCMD_BHUKAMPA_GET_STATS:
        bk_get_stats(g_shm, (bhukampa_stats_reply_t *)data);
        nbytes = (int)sizeof(bhukampa_stats_reply_t);
        break;
    default:
        return ENOTTY;
    }
    if (rc != EOK) {
        return rc;
    }
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.ret_val = 0;
    msg->o.nbytes = nbytes;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + (size_t)nbytes);
}

static int run_resmgr(void)
{
    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        rt_log(RT_LOG_ERROR, "seismorm: dispatch_create: %s", strerror(errno));
        return 1;
    }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 4096;

    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = io_read;
    io_funcs.devctl = io_devctl;

    memset(&g_ocb_funcs, 0, sizeof(g_ocb_funcs));
    g_ocb_funcs.nfuncs = _IOFUNC_NFUNCS;
    g_ocb_funcs.ocb_calloc = snap_ocb_calloc;
    g_ocb_funcs.ocb_free = snap_ocb_free;
    memset(&g_mount, 0, sizeof(g_mount));
    g_mount.funcs = &g_ocb_funcs;

    for (int i = 0; i < NODE_COUNT; i++) {
        char path[96];
        mode_t mode = (i == NODE_CTL) ? (S_IFCHR | 0660) : (S_IFCHR | 0444);
        g_nodes[i].kind = (node_kind_t)i;
        iofunc_attr_init(&g_nodes[i].attr, mode, NULL, NULL);
        g_nodes[i].attr.mount = &g_mount;
        snprintf(path, sizeof(path), "%s/%s", BHUKAMPA_DEV_DIR, k_node_name[i]);
        if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs, &io_funcs,
                          &g_nodes[i].attr) == -1) {
            rt_log(RT_LOG_ERROR, "seismorm: resmgr_attach(%s): %s", path, strerror(errno));
            return 1;
        }
    }
    rt_log(RT_LOG_INFO, "seismorm: serving %s/{status,mesh,ledger,stats,ctl} (%s)",
           BHUKAMPA_DEV_DIR, rt_runtime_name());

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) {
        rt_log(RT_LOG_ERROR, "seismorm: dispatch_context_alloc: %s", strerror(errno));
        return 1;
    }
    while (!g_stop) {
        dispatch_context_t *next = dispatch_block(ctp);
        if (!next) {
            if (errno == EINTR) {
                continue;
            }
            rt_log(RT_LOG_ERROR, "seismorm: dispatch_block: %s", strerror(errno));
            break;
        }
        ctp = next;
        dispatch_handler(ctp);
    }
    return 0;
}

#else
/* ============================================================ POSIX fallback */

static int write_file_atomic(const char *dir, const char *name, const char *buf, size_t len)
{
    char tmp[256], dst[256];
    snprintf(tmp, sizeof(tmp), "%s/.%s.tmp", dir, name);
    snprintf(dst, sizeof(dst), "%s/%s", dir, name);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        return -1;
    }
    int ok = fwrite(buf, 1, len, f) == len;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, dst) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void mirror_all(const char *dir, char *buf, size_t cap)
{
    static const struct {
        const char *file;
        size_t (*fn)(const bhukampa_shm_t *, char *, size_t);
    } docs[] = {
        { "status.json", bk_json_status }, { "mesh.json", bk_json_mesh },
        { "ledger.json", bk_json_ledger }, { "stats.json", bk_json_stats },
    };
    for (size_t i = 0; i < sizeof(docs) / sizeof(docs[0]); i++) {
        size_t n = docs[i].fn(g_shm, buf, cap);
        if (!bk_json_truncated()) {   /* never publish a cut-off document */
            write_file_atomic(dir, docs[i].file, buf, n);
        }
    }
}

static int serve_ctl(int lfd)
{
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) {
        return 0;
    }
    struct timeval tv = { 0, 200000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    bk_host_req_t req;
    bk_host_rep_t rep = { BHUKAMPA_CTL_MAGIC, EINVAL };
    ssize_t n = recv(fd, &req, sizeof(req), 0);
    if (n == (ssize_t)sizeof(req)) {
        rep.status = bk_host_apply(g_shm, &req);
    }
    if (send(fd, &rep, sizeof(rep), MSG_NOSIGNAL) < 0 && g_verbose) {
        rt_log(RT_LOG_WARN, "seismorm: reply failed: %s", strerror(errno));
    }
    close(fd);
    return 1;
}

static int run_host(const char *dir_opt)
{
    char dir[200];
    if (dir_opt) {
        snprintf(dir, sizeof(dir), "%s", dir_opt);
    } else {
        bk_host_dir(dir, sizeof(dir));
    }
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        rt_log(RT_LOG_ERROR, "seismorm: mkdir %s: %s", dir, strerror(errno));
        return 1;
    }

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/ctl.sock", dir) >= (int)sizeof(sa.sun_path)) {
        rt_log(RT_LOG_ERROR, "seismorm: socket path too long");
        return 1;
    }
    unlink(sa.sun_path);
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(lfd, 4) != 0) {
        rt_log(RT_LOG_ERROR, "seismorm: control socket: %s", strerror(errno));
        return 1;
    }
    chmod(sa.sun_path, 0600);

    size_t cap = BK_JSON_LEDGER_MAX;
    char *buf = malloc(cap);
    if (!buf) {
        return 1;
    }
    rt_log(RT_LOG_INFO, "seismorm: HOST FALLBACK mirroring snapshots into %s (%s)", dir,
           rt_runtime_name());

    uint64_t last = 0;
    while (!g_stop) {
        struct pollfd p = { lfd, POLLIN, 0 };
        int r = poll(&p, 1, 25);
        if (r > 0 && (p.revents & POLLIN)) {
            serve_ctl(lfd);
        }
        uint64_t now = rt_mono_ns();
        if (r > 0 || now - last >= 100000000ULL) {   /* 10 Hz, and right after a command */
            mirror_all(dir, buf, cap);
            last = now;
        }
    }
    close(lfd);
    unlink(sa.sun_path);
    free(buf);
    return 0;
}
#endif

int main(int argc, char **argv)
{
    int prio = BHUKAMPA_PRIO_SEISMORM, use_rt = 1, opt;
    const char *dir_opt = NULL;

    while ((opt = getopt(argc, argv, "p:Nd:vh")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'N': use_rt = 0; break;
        case 'd': dir_opt = optarg; break;
        case 'v': g_verbose = 1; break;
        default:
            fprintf(stderr, "usage: seismorm [-p prio] [-N] [-d dev_dir (host)] [-v]\n");
            return 2;
        }
    }
    (void)dir_opt;
    install_signals();

    int adopted = 0;
    g_shm = rt_shm_map(1, &adopted);
    if (!g_shm) {
        rt_log(RT_LOG_ERROR, "seismorm: cannot map %s: %s", BHUKAMPA_SHM_NAME, strerror(errno));
        return 1;
    }
    if (shm_repair_seq(&g_shm->control.seq)) {
        rt_log(RT_LOG_WARN, "seismorm: repaired the control section left odd by an unclean death");
    }
    if (use_rt) {
        if (rt_lock_memory() != 0) {
            rt_log(RT_LOG_WARN, "seismorm: mlockall failed: %s", strerror(errno));
        }
        if (rt_set_fifo_priority(prio) != 0) {
            rt_log(RT_LOG_WARN, "seismorm: SCHED_FIFO %d not granted: %s", prio, strerror(errno));
        }
    }

#ifdef __QNX__
    int rc = run_resmgr();
#else
    int rc = run_host(dir_opt);
#endif
    rt_log(RT_LOG_INFO, "seismorm: stop (%s)", rt_runtime_name());
    return rc;
}
