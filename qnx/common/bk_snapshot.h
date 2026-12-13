/*
 * bk_snapshot.h - JSON snapshots of the shared-memory vault and the validated
 * control operations behind DCMD_BHUKAMPA_*.
 *
 * Used by seismorm (QNX resource manager and host fallback) and later by
 * bridged, so every consumer sees identical JSON. Builders never overflow the
 * caller's buffer: output is cut at a field boundary-safe point and the return
 * value reports the bytes written; a truncated document is flagged by
 * bk_json_truncated() so callers can refuse to serve it.
 *
 * BhukampaNet is an engineering prototype, not a certified life-safety system.
 */
#ifndef BHUKAMPA_SNAPSHOT_H
#define BHUKAMPA_SNAPSHOT_H

#include <stddef.h>
#include <stdint.h>

#include "bhukampa_shm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Generous upper bounds for the documents produced below. */
#define BK_JSON_STATUS_MAX   4096
#define BK_JSON_MESH_MAX     24576
#define BK_JSON_STATS_MAX    8192
#define BK_JSON_LEDGER_MAX   65536

/* Each returns strlen(buf); buf is always NUL-terminated (cap >= 1). */
size_t bk_json_status(const bhukampa_shm_t *shm, char *buf, size_t cap);
size_t bk_json_mesh(const bhukampa_shm_t *shm, char *buf, size_t cap);
size_t bk_json_stats(const bhukampa_shm_t *shm, char *buf, size_t cap);
size_t bk_json_ledger(const bhukampa_shm_t *shm, char *buf, size_t cap);

/* ------------------------------------------------------- bridged telemetry */
/*
 * Newline-delimited JSON for the host bridge. The first line to a new client is
 * a "hello" (static topology, histogram bucket edges, the full retained
 * ledger); then a "frame" every 50 ms. Each frame carries ONLY the raw samples
 * produced since the previous frame (5 per station at 100 Hz / 20 Hz), tagged
 * with the absolute sample index, so the receiver rebuilds a seamless 100 Hz
 * trace and can see any gap.
 */
#define BK_JSON_FRAME_MAX 40960
#define BK_JSON_HELLO_MAX 98304
#define BK_LEDGER_TAIL    10

typedef struct {
    uint64_t last_ring[BHUKAMPA_NUM_STATIONS]; /* ring_count already sent */
    uint64_t seq;                              /* frame counter */
    uint64_t cache_ns;                         /* last refresh of the cached block below */
    uint32_t q_p50, q_p95, q_p99, s_p50, s_p95, s_p99;
    int      chain_ok;
} bk_bridge_state_t;

void bk_bridge_init(bk_bridge_state_t *st);
size_t bk_json_hello(const bhukampa_shm_t *shm, char *buf, size_t cap);
size_t bk_json_frame(bk_bridge_state_t *st, const bhukampa_shm_t *shm, uint64_t now_ns,
                     char *buf, size_t cap);

/* Control commands from the host: one flat JSON object per line. */
typedef enum { BK_CMD_NONE = 0, BK_CMD_SCENARIO, BK_CMD_RESET, BK_CMD_STORM, BK_CMD_KILL } bk_cmd_kind_t;

typedef struct {
    bk_cmd_kind_t kind;
    uint32_t      arg;        /* scenario id / fault code to send via bk_remote_ctl */
    uint32_t      ctl_cmd;    /* BK_HOST_CMD_* */
} bk_cmd_t;

/* Strictly parse and validate one line. 0 on success, else an errno (EINVAL). */
int bk_parse_command(const char *line, size_t len, bk_cmd_t *out);

/*
 * Parse + execute through `ctl` (bk_remote_ctl in production) and write an
 * acknowledgement line {"type":"ack","ok":bool,...}\n into `reply`.
 * Returns the reply length.
 */
size_t bk_run_command(const char *line, size_t len, int (*ctl)(uint32_t, uint32_t),
                      char *reply, size_t cap);

/* 1 if the last builder call on this thread ran out of space. */
int bk_json_truncated(void);

const char *bk_tier_name(uint32_t tier);
const char *bk_event_name(uint32_t code);
const char *bk_fault_name(uint32_t fault);

/* Name <-> code helpers for the CLI (accept the short names in the usage). */
int bk_parse_scenario(const char *name);   /* -1 if unknown */
int bk_parse_fault(const char *name);      /* -1 if unknown */

/*
 * Control operations (the only writer of the control section is seismorm).
 * All return 0 on success or an errno value (EINVAL) for rejected input.
 */
int bk_ctl_reset(bhukampa_shm_t *shm);
int bk_ctl_scenario(bhukampa_shm_t *shm, uint32_t magic, uint32_t scenario);
int bk_ctl_fault(bhukampa_shm_t *shm, uint32_t magic, uint32_t fault);

/*
 * Operator-side client for the control path: devctl() on /dev/bhukampa/ctl on
 * QNX, the Unix control socket on the host. cmd is BK_HOST_CMD_*, arg the
 * scenario / fault code. Returns 0 or an errno value. Shared by bhukampa_ctl and
 * bridged, which holds no privilege of its own.
 */
int bk_remote_ctl(uint32_t cmd, uint32_t arg);

/* Fill the reply for DCMD_BHUKAMPA_GET_STATS (detection-to-quorum latency). */
void bk_get_stats(const bhukampa_shm_t *shm, bhukampa_stats_reply_t *out);

/*
 * Host POSIX fallback for the /dev/bhukampa nodes: seismorm mirrors every JSON document
 * as <dir>/{status,mesh,ledger,stats}.json and accepts control requests on the
 * Unix stream socket <dir>/ctl.sock. dir = $BHUKAMPA_DEV_DIR or /tmp/bhukampa_dev.
 * Simulation only: on QNX the real resource manager is used instead.
 */
#define BK_HOST_DIR_DEFAULT "/tmp/bhukampa_dev"

#define BK_HOST_CMD_RESET    1u
#define BK_HOST_CMD_SCENARIO 2u
#define BK_HOST_CMD_FAULT    3u

typedef struct {
    uint32_t magic;                /* BHUKAMPA_CTL_MAGIC */
    uint32_t cmd;                  /* BK_HOST_CMD_* */
    uint32_t arg;                  /* scenario or fault code */
} bk_host_req_t;

typedef struct {
    uint32_t magic;                /* BHUKAMPA_CTL_MAGIC */
    int32_t  status;               /* 0 or an errno value */
} bk_host_rep_t;

/* Returns dir (never NULL); copies into `out` of `cap` bytes. */
const char *bk_host_dir(char *out, size_t cap);

/* Apply a decoded host control request; returns 0 or an errno value. */
int bk_host_apply(bhukampa_shm_t *shm, const bk_host_req_t *req);

#ifdef __cplusplus
}
#endif

#endif /* BHUKAMPA_SNAPSHOT_H */
