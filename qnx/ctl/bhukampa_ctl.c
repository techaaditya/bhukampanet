/*
 * bhukampa_ctl - compact operator CLI for BhukampaNet.
 *
 *   bhukampa_ctl status | mesh | ledger | stats     print the JSON document
 *   bhukampa_ctl scenario <gorkha|local|truck|quiet>
 *   bhukampa_ctl reset
 *   bhukampa_ctl fault <none|blackout|storm-protected|storm-besteffort|storm-off|kill-detectd|kill-quorumd>
 *   bhukampa_ctl get-stats                           devctl GET_STATS (text)
 *   bhukampa_ctl verify                              verify the SHA-256 chain
 *
 * On QNX it talks to the /dev/bhukampa nodes (read() and devctl()); on the POSIX host
 * it reads the mirrored files and uses the Unix control socket in
 * $BHUKAMPA_DEV_DIR (default /tmp/bhukampa_dev). `verify` maps the vault
 * directly on both, so it checks the real ledger bytes on the target.
 *
 * Exit codes: 0 ok, 1 runtime error, 2 usage, 3 ledger chain broken.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bhukampa_proto.h"
#include "bhukampa_shm.h"
#include "bk_snapshot.h"
#include "rt_util.h"
#include "sha256.h"

#ifdef __QNX__
#ifndef EOK
#define EOK 0
#endif
#include <stddef.h>
#include <devctl.h>
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#endif

static void usage(void)
{
    fprintf(stderr,
            "usage: bhukampa_ctl status|mesh|ledger|stats|get-stats|verify|reset\n"
            "       bhukampa_ctl scenario <gorkha|local|truck|quiet>\n"
            "       bhukampa_ctl fault <none|blackout|storm-protected|storm-besteffort|storm-off|kill-detectd|kill-quorumd>\n"
            "BhukampaNet is an engineering prototype, not a certified life-safety system.\n");
}

static int cat_fd(int fd)
{
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n) {
            return -1;
        }
    }
    return n < 0 ? -1 : 0;
}

static int show_document(const char *name)
{
    char path[300];
#ifdef __QNX__
    snprintf(path, sizeof(path), "%s/%s", BHUKAMPA_DEV_DIR, name);
#else
    char dir[200];
    bk_host_dir(dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/%s.json", dir, name);
#endif
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "bhukampa_ctl: cannot open %s: %s (is seismorm running?)\n", path,
                strerror(errno));
        return 1;
    }
    int rc = cat_fd(fd) == 0 ? 0 : 1;
    close(fd);
    return rc;
}

static int send_ctl(uint32_t cmd, uint32_t arg)
{
    int rc = bk_remote_ctl(cmd, arg);
    if (rc != 0) {
        fprintf(stderr, "bhukampa_ctl: %s%s\n", rc == EINVAL ? "rejected: " : "", strerror(rc));
        return 1;
    }
    return 0;
}

#ifdef __QNX__
static int get_stats_cmd(void)
{
    int fd = open(BHUKAMPA_DEV_DIR "/ctl", O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "bhukampa_ctl: cannot open %s/ctl: %s\n", BHUKAMPA_DEV_DIR, strerror(errno));
        return 1;
    }
    bhukampa_stats_reply_t s;
    memset(&s, 0, sizeof(s));
    int rc = devctl(fd, DCMD_BHUKAMPA_GET_STATS, &s, sizeof(s), NULL);
    close(fd);
    if (rc != EOK) {
        fprintf(stderr, "bhukampa_ctl: devctl failed: %s\n", strerror(rc));
        return 1;
    }
    printf("detect-to-quorum samples=%llu min=%uus p50=%uus p99=%uus max=%uus misses=%llu "
           "restarts=%u runtime=%s\n",
           (unsigned long long)s.sample_count, s.min_us, s.p50_us, s.p99_us, s.max_us,
           (unsigned long long)s.deadline_misses, s.supervisor_restarts, rt_runtime_name());
    return 0;
}
#else
static int get_stats_cmd(void)
{
    /* Host: derive the same numbers by mapping the vault read-only. */
    bhukampa_shm_t *shm = rt_shm_map(0, NULL);
    if (!shm) {
        fprintf(stderr, "bhukampa_ctl: cannot map %s: %s\n", BHUKAMPA_SHM_NAME, strerror(errno));
        return 1;
    }
    bhukampa_stats_reply_t s;
    bk_get_stats(shm, &s);
    printf("detect-to-quorum samples=%llu min=%uus p50=%uus p99=%uus max=%uus misses=%llu "
           "restarts=%u runtime=%s\n",
           (unsigned long long)s.sample_count, s.min_us, s.p50_us, s.p99_us, s.max_us,
           (unsigned long long)s.deadline_misses, s.supervisor_restarts, rt_runtime_name());
    return 0;
}
#endif

static int verify_cmd(void)
{
    bhukampa_shm_t *shm = rt_shm_map(0, NULL);
    if (!shm) {
        fprintf(stderr, "bhukampa_ctl: cannot map %s: %s\n", BHUKAMPA_SHM_NAME, strerror(errno));
        return 1;
    }
    bhukampa_ledger_ring_t *l = malloc(sizeof(*l));
    if (!l) {
        return 1;
    }
    bhukampa_ledger_snapshot(&shm->ledger, l);
    int bad = bhukampa_ledger_verify(l);
    int rc;
    if (bad == 0) {
        const char *head = l->count ? l->entries[(l->next_seq_no - 1) % BHUKAMPA_LEDGER_ENTRIES].hash : "-";
        printf("LEDGER OK: %u entries retained, next seq %llu, head %.16s... (%s)\n", l->count,
               (unsigned long long)l->next_seq_no, head, rt_runtime_name());
        rc = 0;
    } else {
        printf("LEDGER TAMPERED: first bad entry at position %d of %u (%s)\n", bad, l->count,
               rt_runtime_name());
        rc = 3;
    }
    free(l);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage();
        return 2;
    }
    const char *cmd = argv[1];

    if (!strcmp(cmd, "status") || !strcmp(cmd, "mesh") || !strcmp(cmd, "ledger") ||
        !strcmp(cmd, "stats")) {
        return argc == 2 ? show_document(cmd) : (usage(), 2);
    }
    if (!strcmp(cmd, "verify")) {
        return argc == 2 ? verify_cmd() : (usage(), 2);
    }
    if (!strcmp(cmd, "get-stats")) {
        return argc == 2 ? get_stats_cmd() : (usage(), 2);
    }
    if (!strcmp(cmd, "reset")) {
        return argc == 2 ? send_ctl(1u, 0u) : (usage(), 2);
    }
    if (!strcmp(cmd, "scenario")) {
        int s = argc == 3 ? bk_parse_scenario(argv[2]) : -1;
        if (s < 0) {
            usage();
            return 2;
        }
        return send_ctl(2u, (uint32_t)s);
    }
    if (!strcmp(cmd, "fault")) {
        int f = argc == 3 ? bk_parse_fault(argv[2]) : -1;
        if (f < 0) {
            usage();
            return 2;
        }
        return send_ctl(3u, (uint32_t)f);
    }
    usage();
    return 2;
}
