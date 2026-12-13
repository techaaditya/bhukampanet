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
