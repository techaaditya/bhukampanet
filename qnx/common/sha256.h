/*
 * sha256.h - dependency-free FIPS 180-4 SHA-256 and the BhukampaNet
 * tamper-evident, hash-chained event ledger.
 *
 * Ledger entry hash (canonical serialisation, also implemented by
 * host/verify_ledger.py):
 *
 *   hash = SHA256( prev_hash_hex[64 ASCII bytes]
 *               || seq_no     (uint64, little-endian)
 *               || ts_ns      (uint64, little-endian)
 *               || event_code (uint32, little-endian)
 *               || summary    (strlen bytes, no NUL) )
 *
 * The first entry (seq_no 0) chains from 64 ASCII '0' characters. The ledger
 * is a 128-entry ring: once it wraps, the oldest retained entry's prev_hash is
 * an unverifiable anchor, but every retained entry's own hash and every
 * retained link is still checked.
 */
#ifndef BHUKAMPA_SHA256_H
#define BHUKAMPA_SHA256_H

#include <stddef.h>
#include <stdint.h>

#include "bhukampa_shm.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SHA256_DIGEST_LEN 32

typedef struct {
    uint32_t state[8];
    uint64_t total_len;     /* bytes processed so far */
    uint8_t  block[64];
    uint32_t block_len;
} sha256_ctx_t;

void sha256_init(sha256_ctx_t *ctx);
void sha256_update(sha256_ctx_t *ctx, const void *data, size_t len);
void sha256_final(sha256_ctx_t *ctx, uint8_t out[SHA256_DIGEST_LEN]);
void sha256(const void *data, size_t len, uint8_t out[SHA256_DIGEST_LEN]);

/* Lowercase hex of a digest; `out` must hold 65 bytes (64 digits + NUL). */
void sha256_to_hex(const uint8_t digest[SHA256_DIGEST_LEN], char out[65]);

/* Compute the canonical ledger hash of `e` (uses e->prev_hash). */
void bhukampa_ledger_entry_hash(const bhukampa_ledger_entry_t *e, char out_hex[65]);

/*
 * Append one event. Takes the ledger seqlock internally (single writer).
 * `summary` is truncated to BHUKAMPA_SUMMARY_LEN - 1 bytes. Returns 0 on
 * success, -1 on bad arguments.
 */
int bhukampa_ledger_append(bhukampa_ledger_ring_t *ledger, uint64_t ts_ns,
                           uint32_t event_code, const char *summary);

/*
 * Verify every retained entry's hash and every retained chain link.
 * Returns 0 if intact, otherwise the 1-based position (oldest = 1) of the
 * first corrupt entry, or -1 on invalid arguments / impossible counters.
 * Call on a private copy (see bhukampa_ledger_snapshot) when the ledger is
 * live in shared memory.
 */
int bhukampa_ledger_verify(const bhukampa_ledger_ring_t *ledger);

/* Seqlock-consistent copy of a live ledger into `out`. */
void bhukampa_ledger_snapshot(const bhukampa_ledger_ring_t *live,
                              bhukampa_ledger_ring_t *out);

#ifdef __cplusplus
}
#endif

#endif /* BHUKAMPA_SHA256_H */
