/*
 * test_sha256_ledger.c - NIST SHA-256 vectors and ledger tamper detection.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sha256.h"

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failed++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                    \
    } while (0)

static void hex_of(const void *data, size_t len, char out[65])
{
    uint8_t d[SHA256_DIGEST_LEN];
    sha256(data, len, d);
    sha256_to_hex(d, out);
}

static void test_nist_vectors(void)
{
    char hex[65];

    hex_of("", 0, hex);
    CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);

    hex_of("abc", 3, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    const char *m448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    hex_of(m448, strlen(m448), hex);
    CHECK(strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0);

    /* One million 'a', fed in uneven chunks to exercise block buffering. */
    sha256_ctx_t ctx;
    uint8_t d[SHA256_DIGEST_LEN];
    char chunk[997];
    memset(chunk, 'a', sizeof(chunk));
    sha256_init(&ctx);
    size_t left = 1000000;
    while (left > 0) {
        size_t n = left < sizeof(chunk) ? left : sizeof(chunk);
        sha256_update(&ctx, chunk, n);
        left -= n;
    }
    sha256_final(&ctx, d);
    sha256_to_hex(d, hex);
    CHECK(strcmp(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0") == 0);

    /* Padding boundaries (55/56/63/64/65 bytes) must agree with one-shot. */
    for (size_t len = 54; len <= 66; len++) {
        char buf[80];
        char a[65], b[65];
        memset(buf, 'x', sizeof(buf));
        hex_of(buf, len, a);
        sha256_init(&ctx);
        for (size_t i = 0; i < len; i++) {
            sha256_update(&ctx, buf + i, 1);
        }
        sha256_final(&ctx, d);
        sha256_to_hex(d, b);
        CHECK(strcmp(a, b) == 0);
    }
}

static bhukampa_ledger_ring_t *fresh_ledger(void)
{
    bhukampa_ledger_ring_t *l = calloc(1, sizeof(*l));
    if (!l) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
    return l;
}

static void fill(bhukampa_ledger_ring_t *l, int n)
{
    for (int i = 0; i < n; i++) {
        char s[64];
        snprintf(s, sizeof(s), "event %d station NP-KTM", i);
        CHECK(bhukampa_ledger_append(l, 1000000ull * (uint64_t)(i + 1),
                                     (i % 7) + 1, s) == 0);
    }
}

static void test_ledger_chain_and_tamper(void)
{
    bhukampa_ledger_ring_t *l = fresh_ledger();

    CHECK(bhukampa_ledger_verify(l) == 0); /* empty ledger is intact */
    fill(l, 20);
    CHECK(l->count == 20 && l->next_seq_no == 20);
    CHECK(bhukampa_ledger_verify(l) == 0);

    /* Genesis entry chains from 64 ASCII zeros. */
    CHECK(memcmp(l->entries[0].prev_hash,
                 "0000000000000000000000000000000000000000000000000000000000000000",
                 64) == 0);
    /* Every entry links to its predecessor. */
    for (int i = 1; i < 20; i++) {
        CHECK(memcmp(l->entries[i].prev_hash, l->entries[i - 1].hash, 64) == 0);
    }

    /* Flip one byte of entry #7 (seq_no 6): caught at exactly position 7. */
    bhukampa_ledger_ring_t *t = fresh_ledger();
    memcpy(t, l, sizeof(*t));
    t->entries[6].summary[3] ^= 0x01;
    CHECK(bhukampa_ledger_verify(t) == 7);

    /* Tamper with the stored hash itself. */
    memcpy(t, l, sizeof(*t));
    t->entries[11].hash[10] = (t->entries[11].hash[10] == 'a') ? 'b' : 'a';
    CHECK(bhukampa_ledger_verify(t) == 12);

    /* Tamper with a timestamp. */
    memcpy(t, l, sizeof(*t));
    t->entries[0].ts_ns += 1;
    CHECK(bhukampa_ledger_verify(t) == 1);

    /* Recompute entry #7's hash to hide the edit: the chain link to #8 breaks. */
    memcpy(t, l, sizeof(*t));
    t->entries[6].summary[3] ^= 0x01;
    bhukampa_ledger_entry_hash(&t->entries[6], t->entries[6].hash);
    CHECK(bhukampa_ledger_verify(t) == 8);

    /* Corrupt event code and sequence number. */
    memcpy(t, l, sizeof(*t));
    t->entries[3].event_code ^= 0x4u;
    CHECK(bhukampa_ledger_verify(t) == 4);
    memcpy(t, l, sizeof(*t));
    t->entries[5].seq_no = 99;
    CHECK(bhukampa_ledger_verify(t) == 6);

    /* The untouched original is still intact. */
    CHECK(bhukampa_ledger_verify(l) == 0);

    /* Invalid arguments and impossible counters. */
    CHECK(bhukampa_ledger_verify(NULL) == -1);
    memcpy(t, l, sizeof(*t));
    t->count = 500;
    CHECK(bhukampa_ledger_verify(t) == -1);
    CHECK(bhukampa_ledger_append(NULL, 0, 1, "x") == -1);
    CHECK(bhukampa_ledger_append(l, 0, 1, NULL) == -1);

    free(t);
    free(l);
}

static void test_ledger_wrap_and_snapshot(void)
{
    bhukampa_ledger_ring_t *l = fresh_ledger();
    bhukampa_ledger_ring_t *snap = fresh_ledger();

    fill(l, 300); /* wraps the 128-entry ring more than twice */
    CHECK(l->count == BHUKAMPA_LEDGER_ENTRIES && l->next_seq_no == 300);
    CHECK(bhukampa_ledger_verify(l) == 0);

    bhukampa_ledger_snapshot(l, snap);
    CHECK(bhukampa_ledger_verify(snap) == 0);

    /* Oldest retained entry is seq 172 (position 1); tamper the newest. */
    snap->entries[299 % BHUKAMPA_LEDGER_ENTRIES].summary[0] ^= 0x20;
    CHECK(bhukampa_ledger_verify(snap) == BHUKAMPA_LEDGER_ENTRIES);

    /* Long summaries are truncated, never overflow, and stay verifiable. */
    char longs[300];
    memset(longs, 'Z', sizeof(longs) - 1);
    longs[sizeof(longs) - 1] = '\0';
    CHECK(bhukampa_ledger_append(l, 5, EVT_TRIGGER, longs) == 0);
    CHECK(strlen(l->entries[300 % BHUKAMPA_LEDGER_ENTRIES].summary) ==
          BHUKAMPA_SUMMARY_LEN - 1);
    CHECK(bhukampa_ledger_verify(l) == 0);

    free(snap);
    free(l);
}

int main(void)
{
    test_nist_vectors();
    test_ledger_chain_and_tamper();
    test_ledger_wrap_and_snapshot();

    printf("test_sha256_ledger: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
