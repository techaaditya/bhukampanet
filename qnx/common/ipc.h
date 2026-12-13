/*
 * ipc.h - synchronous request/reply IPC between BhukampaNet daemons.
 *
 * QNX Neutrino 8.0 backend (#ifdef __QNX__):
 *   server  ChannelCreate(_NTO_CHF_FIXED_PRIORITY | _NTO_CHF_COID_DISCONNECT),
 *           publishes (pid, chid) in the shared-memory vault, MsgReceive /
 *           MsgReply. FIXED_PRIORITY stops the server inheriting the priority
 *           of a low-priority client.
 *   client  ConnectAttach() to the published channel, MsgSend() with a
 *           TimerTimeout() guard. EBADF / ESRCH / ECONNRESET after a server
 *           restart => close the stale coid, wait 1 ms, re-read the
 *           rendezvous slot, reconnect and retry once.
 *
 * POSIX host backend (simulation only): AF_UNIX SOCK_SEQPACKET sockets in
 * $BHUKAMPA_SOCK_DIR (default /tmp), same request/reply semantics.
 *
 * Neither side ever blocks forever: clients use a bounded timeout and a
 * reconnect cooldown, so a dead peer cannot stall the real-time tick.
 */
#ifndef BHUKAMPA_IPC_H
#define BHUKAMPA_IPC_H

#include <stddef.h>
#include <stdint.h>

#include "bhukampa_shm.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IPC_CALL_TIMEOUT_MS   100
#define IPC_RECONNECT_COOLDOWN_NS  (20ULL * 1000000ULL)

typedef struct {
    bhukampa_shm_t *shm;
    int             slot;          /* BHUKAMPA_IPC_SLOT_* */
    int             chid;          /* QNX channel id */
    int             listen_fd;     /* host: listening socket */
    int             conn_fd;       /* host: current client connection */
    char            path[108];     /* host: socket path */
} ipc_server_t;

typedef struct {
    bhukampa_shm_t *shm;
    int             slot;
    int             coid;          /* QNX connection id, -1 if detached */
    int             fd;            /* host socket, -1 if closed */
    uint64_t        retry_after_ns;
    uint64_t        reconnects;    /* statistics: successful re-attaches */
    uint64_t        failures;      /* calls that returned -1 */
} ipc_client_t;

/* Create the server endpoint and publish it. 0 on success, -1 on error. */
int ipc_server_create(ipc_server_t *srv, bhukampa_shm_t *shm, int slot);

/*
 * Wait up to `timeout_ms` (-1 = forever) for one request. Returns the request
 * length (> 0) and fills `*token` for ipc_server_reply(), 0 on timeout /
 * interruption / pulse (caller re-checks its stop flag), -1 on fatal error.
 */
int ipc_server_recv(ipc_server_t *srv, void *buf, size_t cap, int timeout_ms,
                    int32_t *token);

/* Reply to the request identified by `token`. 0 on success, -1 on error. */
int ipc_server_reply(ipc_server_t *srv, int32_t token, int32_t status,
                     const void *reply, size_t reply_len);

void ipc_server_close(ipc_server_t *srv);

void ipc_client_init(ipc_client_t *cl, bhukampa_shm_t *shm, int slot);

/*
 * Send one request and wait for the reply (copied into `reply`, up to
 * `reply_cap` bytes). Returns the server's status (0 = OK) or -1 with errno
 * set when the peer is unreachable. Handles restarted servers transparently.
 */
int ipc_client_call(ipc_client_t *cl, const void *msg, size_t msg_len,
                    void *reply, size_t reply_cap);

void ipc_client_close(ipc_client_t *cl);

#ifdef __cplusplus
}
#endif

#endif /* BHUKAMPA_IPC_H */
