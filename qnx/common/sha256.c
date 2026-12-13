/*
 * sha256.c - FIPS 180-4 SHA-256 and the BhukampaNet hash-chained ledger.
 * Pure C11, no heap allocation, no external libraries.
 */
#include "sha256.h"

#include <string.h>

/* ------------------------------------------------------------------ SHA-256 */
static const uint32_t K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#define ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define CH(x, y, z)  (((x) & (y)) ^ (~(x) & (z)))
#define MAJ(x, y, z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define BSIG0(x) (ROTR(x, 2) ^ ROTR(x, 13) ^ ROTR(x, 22))
#define BSIG1(x) (ROTR(x, 6) ^ ROTR(x, 11) ^ ROTR(x, 25))
#define SSIG0(x) (ROTR(x, 7) ^ ROTR(x, 18) ^ ((x) >> 3))
#define SSIG1(x) (ROTR(x, 17) ^ ROTR(x, 19) ^ ((x) >> 10))

static void sha256_compress(uint32_t st[8], const uint8_t blk[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;

    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[4 * i] << 24) | ((uint32_t)blk[4 * i + 1] << 16) |
               ((uint32_t)blk[4 * i + 2] << 8) | (uint32_t)blk[4 * i + 3];
    }
    for (int i = 16; i < 64; i++) {
        w[i] = SSIG1(w[i - 2]) + w[i - 7] + SSIG0(w[i - 15]) + w[i - 16];
    }

    a = st[0]; b = st[1]; c = st[2]; d = st[3];
    e = st[4]; f = st[5]; g = st[6]; h = st[7];

    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + BSIG1(e) + CH(e, f, g) + K[i] + w[i];
        uint32_t t2 = BSIG0(a) + MAJ(a, b, c);
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

void sha256_init(sha256_ctx_t *ctx)
{
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->total_len = 0;
    ctx->block_len = 0;
}

void sha256_update(sha256_ctx_t *ctx, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;

    ctx->total_len += len;
    while (len > 0) {
        size_t room = 64u - ctx->block_len;
        size_t n = len < room ? len : room;
        memcpy(ctx->block + ctx->block_len, p, n);
        ctx->block_len += (uint32_t)n;
        p += n;
        len -= n;
        if (ctx->block_len == 64u) {
            sha256_compress(ctx->state, ctx->block);
            ctx->block_len = 0;
        }
    }
}

void sha256_final(sha256_ctx_t *ctx, uint8_t out[SHA256_DIGEST_LEN])
{
    uint64_t bit_len = ctx->total_len * 8u;
    uint8_t pad = 0x80u;
    uint8_t zero = 0x00u;
    uint8_t len_be[8];

    sha256_update(ctx, &pad, 1);
    while (ctx->block_len != 56u) {
        sha256_update(ctx, &zero, 1);
    }
    for (int i = 0; i < 8; i++) {
        len_be[i] = (uint8_t)(bit_len >> (56 - 8 * i));
    }
    sha256_update(ctx, len_be, 8);

    for (int i = 0; i < 8; i++) {
        out[4 * i]     = (uint8_t)(ctx->state[i] >> 24);
        out[4 * i + 1] = (uint8_t)(ctx->state[i] >> 16);
        out[4 * i + 2] = (uint8_t)(ctx->state[i] >> 8);
        out[4 * i + 3] = (uint8_t)(ctx->state[i]);
    }
}

void sha256(const void *data, size_t len, uint8_t out[SHA256_DIGEST_LEN])
{
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

void sha256_to_hex(const uint8_t digest[SHA256_DIGEST_LEN], char out[65])
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < SHA256_DIGEST_LEN; i++) {
        out[2 * i]     = hex[digest[i] >> 4];
        out[2 * i + 1] = hex[digest[i] & 0x0Fu];
    }
    out[64] = '\0';
}

/* ------------------------------------------------------------------- ledger */
static void put_le(uint8_t *dst, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) {
        dst[i] = (uint8_t)(v >> (8 * i));
    }
}

void bhukampa_ledger_entry_hash(const bhukampa_ledger_entry_t *e, char out_hex[65])
{
    sha256_ctx_t ctx;
    uint8_t num[20];
    uint8_t digest[SHA256_DIGEST_LEN];
    char prev[64];
    size_t slen;

    /* Copy prev_hash defensively: a corrupt entry may lack its NUL. */
    memcpy(prev, e->prev_hash, 64);

    put_le(num, e->seq_no, 8);
    put_le(num + 8, e->ts_ns, 8);
    put_le(num + 16, e->event_code, 4);

    slen = strnlen(e->summary, BHUKAMPA_SUMMARY_LEN);

    sha256_init(&ctx);
    sha256_update(&ctx, prev, 64);
    sha256_update(&ctx, num, sizeof(num));
    sha256_update(&ctx, e->summary, slen);
    sha256_final(&ctx, digest);
    sha256_to_hex(digest, out_hex);
}

int bhukampa_ledger_append(bhukampa_ledger_ring_t *ledger, uint64_t ts_ns,
                           uint32_t event_code, const char *summary)
{
    if (ledger == NULL || summary == NULL) {
        return -1;
    }

    uint64_t seq_no = ledger->next_seq_no;
    bhukampa_ledger_entry_t e;
    memset(&e, 0, sizeof(e));

    e.seq_no = seq_no;
    e.ts_ns = ts_ns;
    e.event_code = event_code;
    strncpy(e.summary, summary, BHUKAMPA_SUMMARY_LEN - 1);

    if (seq_no == 0) {
        memset(e.prev_hash, '0', 64);
    } else {
        memcpy(e.prev_hash,
               ledger->entries[(seq_no - 1) % BHUKAMPA_LEDGER_ENTRIES].hash, 64);
    }
    e.prev_hash[64] = '\0';
    bhukampa_ledger_entry_hash(&e, e.hash);

    shm_write_begin(&ledger->seq);
    ledger->entries[seq_no % BHUKAMPA_LEDGER_ENTRIES] = e;
    ledger->next_seq_no = seq_no + 1;
    ledger->count = (seq_no + 1 < BHUKAMPA_LEDGER_ENTRIES)
                        ? (uint32_t)(seq_no + 1)
                        : BHUKAMPA_LEDGER_ENTRIES;
    shm_write_end(&ledger->seq);
    return 0;
}

int bhukampa_ledger_verify(const bhukampa_ledger_ring_t *ledger)
{
    if (ledger == NULL || ledger->count > BHUKAMPA_LEDGER_ENTRIES ||
        ledger->count > ledger->next_seq_no) {
        return -1;
    }

    uint64_t oldest = ledger->next_seq_no - ledger->count;

    for (uint32_t p = 0; p < ledger->count; p++) {
        uint64_t seq_no = oldest + p;
        const bhukampa_ledger_entry_t *e =
            &ledger->entries[seq_no % BHUKAMPA_LEDGER_ENTRIES];
        char want[65];

        if (e->seq_no != seq_no) {
            return (int)(p + 1);
        }
        bhukampa_ledger_entry_hash(e, want);
        if (memcmp(want, e->hash, 64) != 0 || e->hash[64] != '\0') {
            return (int)(p + 1);
        }
        if (p > 0) {
            const bhukampa_ledger_entry_t *prev =
                &ledger->entries[(seq_no - 1) % BHUKAMPA_LEDGER_ENTRIES];
            if (memcmp(e->prev_hash, prev->hash, 64) != 0) {
                return (int)(p + 1);
            }
        } else if (seq_no == 0) {
            for (int i = 0; i < 64; i++) {
                if (e->prev_hash[i] != '0') {
                    return 1;
                }
            }
        }
    }
    return 0;
}

void bhukampa_ledger_snapshot(const bhukampa_ledger_ring_t *live,
                              bhukampa_ledger_ring_t *out)
{
    shm_snapshot(out, live, sizeof(*out), &live->seq);
}
