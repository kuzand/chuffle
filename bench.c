// Disk benchmark and integrity check for chuffle.
//
// Creates a temporary file of 64-byte tagged records, times write/read passes
// and chuffle, verifies with a bitmap that every record is intact and unique
// (plus a neighbour heuristic that the original order is gone, not a uniformity
// test), and deletes the temporary file on exit, SIGINT, or SIGTERM.
//
// Build:  make bench
// Run:    ./bench [FILE_MIB [MEM_MIB [BLK_KIB [DIR]]]]
//         Defaults: 1024 MiB file, 64 MiB memory, 1024 KiB blocks, current dir.

#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REC_SIZE  64
#define BUF_BYTES (16 * 1024 * 1024)
#define BUF_RECS  (BUF_BYTES / REC_SIZE)
#define TAG_SALT  0x9e3779b97f4a7c15ULL

static char tmp_path[1024];
static volatile sig_atomic_t tmp_owned = 0;
static volatile sig_atomic_t child_pid = 0;

static void cleanup(void) {
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, &old);
    if (tmp_owned) {
        tmp_owned = 0;
        unlink(tmp_path);
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
}

static void on_signal(int sig) {
    pid_t pid = (pid_t)child_pid;
    if (pid > 0) kill(pid, sig);
    if (tmp_owned) unlink(tmp_path);
    _exit(128 + sig);
}

static void fail(const char *msg) {
    fprintf(stderr, "bench: %s\n", msg);
    exit(1);
}

static void fail_sys(const char *what, const char *detail) {
    if (detail)
        fprintf(stderr, "bench: %s '%s': %s\n", what, detail, strerror(errno));
    else
        fprintf(stderr, "bench: %s: %s\n", what, strerror(errno));
    exit(1);
}

static double now_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) fail_sys("clock_gettime failed", NULL);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double rate_gibs(double gib, double dt) {
    return dt > 0.0 ? gib / dt : 0.0;
}

static uint64_t parse_pos_u64(const char *s, const char *name) {
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno == ERANGE) {
        fprintf(stderr, "bench: %s is out of range, got '%s'\n", name, s);
        exit(1);
    }
    if (errno || end == s || *end != '\0' || s[0] < '0' || s[0] > '9' || v == 0) {
        fprintf(stderr, "bench: %s must be a positive whole number, got '%s'\n", name, s);
        exit(1);
    }
    return (uint64_t)v;
}

static void pwrite_all(int fd, const void *buf, size_t n, off_t off) {
    const uint8_t *p = buf;
    while (n > 0) {
        ssize_t w = pwrite(fd, p, n, off);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) fail_sys("write failed", NULL);
        if (w == 0) fail("short write");
        p += w; off += w; n -= (size_t)w;
    }
}

static void pread_all(int fd, void *buf, size_t n, off_t off) {
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t r = pread(fd, p, n, off);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) fail_sys("read failed", NULL);
        if (r == 0) fail("unexpected end of file");
        p += r; off += r; n -= (size_t)r;
    }
}

static void sync_and_evict_fd(int fd) {
    while (fsync(fd) < 0) {
        if (errno == EINTR) continue;
        fail_sys("fsync failed", NULL);
    }
#ifdef POSIX_FADV_DONTNEED
    (void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#endif
}

static void generate_file(int fd, uint64_t total_recs, uint8_t *buf) {
    for (uint64_t idx = 0; idx < total_recs; ) {
        size_t n = (total_recs - idx < BUF_RECS) ? (size_t)(total_recs - idx) : BUF_RECS;
        for (size_t i = 0; i < n; i++) {
            uint64_t id = idx + i;
            uint64_t tag = ~id ^ TAG_SALT;
            uint8_t *r = buf + i * REC_SIZE;
            memcpy(r, &id, 8);
            memcpy(r + 8, &tag, 8);
            memset(r + 16, (int)(id & 0xff), REC_SIZE - 16);
        }
        pwrite_all(fd, buf, n * REC_SIZE, (off_t)(idx * REC_SIZE));
        idx += n;
    }
    sync_and_evict_fd(fd);
}

static uint64_t verify_fd(int fd, uint64_t total_recs, uint8_t *buf, int expect_shuffled) {
    struct stat st;
    if (fstat(fd, &st) < 0) fail_sys("fstat failed", NULL);
    if (st.st_size < 0 || (uint64_t)st.st_size != total_recs * REC_SIZE)
        fail("VERIFY FAILED: unexpected file size");

    uint64_t bitmap_bytes = (total_recs + 7) / 8;
    if (bitmap_bytes > SIZE_MAX) fail("bitmap is too large for memory");
    uint8_t *seen = calloc((size_t)bitmap_bytes, 1);
    if (!seen) fail("out of memory");

    uint64_t adj_inc = 0, prev = UINT64_MAX;
    for (uint64_t idx = 0; idx < total_recs; ) {
        size_t n = (total_recs - idx < BUF_RECS) ? (size_t)(total_recs - idx) : BUF_RECS;
        pread_all(fd, buf, n * REC_SIZE, (off_t)(idx * REC_SIZE));
        for (size_t i = 0; i < n; i++) {
            uint64_t id, tag;
            const uint8_t *r = buf + i * REC_SIZE;
            memcpy(&id, r, 8);
            memcpy(&tag, r + 8, 8);
            if (id >= total_recs || tag != (~id ^ TAG_SALT))
                fail("VERIFY FAILED: corrupted record header");
            uint8_t fill = (uint8_t)(id & 0xff);
            for (size_t b = 16; b < REC_SIZE; b++)
                if (r[b] != fill) fail("VERIFY FAILED: corrupted record payload");
            uint8_t mask = (uint8_t)(1U << (id & 7));
            if (seen[id >> 3] & mask) fail("VERIFY FAILED: duplicate record");
            seen[id >> 3] |= mask;
            if (prev != UINT64_MAX && id == prev + 1) adj_inc++;
            prev = id;
        }
        idx += n;
    }

    free(seen);

    if (expect_shuffled && total_recs >= 1000 && adj_inc > 20) {
        fprintf(stderr, "bench: VERIFY FAILED: file does not look shuffled "
                "(adjacent pairs left: %llu, about 1 expected)\n",
                (unsigned long long)adj_inc);
        exit(1);
    }
    return adj_inc;
}

static void resolve_chuffle(const char *argv0, char *out, size_t out_size) {
    const char *slash = strrchr(argv0, '/');
    int n = slash
        ? snprintf(out, out_size, "%.*s/chuffle", (int)(slash - argv0), argv0)
        : snprintf(out, out_size, "./chuffle");
    if (n < 0 || (size_t)n >= out_size) fail("executable path is too long");
}

static void run_chuffle(const char *chuffle_bin, const char *path,
                        uint64_t chunk_items, uint64_t blk_items) {
    char s_rec[32], s_chunk[32], s_blk[32];
    snprintf(s_rec, sizeof(s_rec), "%d", REC_SIZE);
    snprintf(s_chunk, sizeof(s_chunk), "%llu", (unsigned long long)chunk_items);
    snprintf(s_blk, sizeof(s_blk), "%llu", (unsigned long long)blk_items);

    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, &old);

    pid_t pid = fork();
    if (pid < 0) {
        sigprocmask(SIG_SETMASK, &old, NULL);
        fail_sys("fork failed", NULL);
    }
    if (pid == 0) {
        sigprocmask(SIG_SETMASK, &old, NULL);
        char *argv[] = { (char *)chuffle_bin, (char *)path, s_rec, s_chunk, s_blk, "42", NULL };
        execv(chuffle_bin, argv);
        fprintf(stderr, "bench: cannot execute '%s': %s\n", chuffle_bin, strerror(errno));
        _exit(127);
    }
    child_pid = pid;
    sigprocmask(SIG_SETMASK, &old, NULL);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) fail_sys("waitpid failed", NULL);
    }
    sigprocmask(SIG_BLOCK, &mask, &old);
    child_pid = 0;
    sigprocmask(SIG_SETMASK, &old, NULL);

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        fail("chuffle failed");
}

static void usage(FILE *out) {
    fprintf(out,
            "Usage: ./bench [FILE_MIB [MEM_MIB [BLK_KIB [DIR]]]]\n"
            "\n"
            "Benchmark chuffle on a temporary file of 64-byte records.\n"
            "  FILE_MIB  file size in MiB (default: 1024)\n"
            "  MEM_MIB   chunk memory in MiB (default: 64)\n"
            "  BLK_KIB   disk block size in KiB (default: 1024)\n"
            "  DIR       directory for temporary file (default: .)\n"
            "\n"
            "Use FILE_MIB larger than RAM to measure disk rather than page cache.\n");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);

    if (argc == 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        usage(stdout);
        return 0;
    }
    if (argc > 5) { usage(stderr); return 1; }

    uint64_t file_mib = argc > 1 ? parse_pos_u64(argv[1], "FILE_MIB") : 1024;
    uint64_t mem_mib  = argc > 2 ? parse_pos_u64(argv[2], "MEM_MIB")  : 64;
    uint64_t blk_kib  = argc > 3 ? parse_pos_u64(argv[3], "BLK_KIB")  : 1024;
    const char *dir   = argc > 4 ? argv[4] : ".";
    if (dir[0] == '\0') fail("DIR must not be empty");

    if (file_mib > (uint64_t)LLONG_MAX / (1024ULL * 1024ULL)) fail("FILE_MIB is too large");
    if (mem_mib > SIZE_MAX / (1024ULL * 1024ULL)) fail("MEM_MIB is too large");
    if (blk_kib > SIZE_MAX / 1024ULL) fail("BLK_KIB is too large");

    uint64_t total_bytes = file_mib * 1024ULL * 1024ULL;
    uint64_t mem_bytes   = mem_mib  * 1024ULL * 1024ULL;
    uint64_t blk_bytes   = blk_kib  * 1024ULL;
    if (mem_bytes % blk_bytes != 0)
        fail("MEM_MIB must be a multiple of BLK_KIB");
    if (file_mib > mem_mib && mem_bytes / blk_bytes < 3)
        fail("MEM_MIB must be at least 3 * BLK_KIB when FILE_MIB > MEM_MIB");

    uint64_t total_recs  = total_bytes / REC_SIZE;
    uint64_t chunk_items = mem_bytes / REC_SIZE;
    uint64_t blk_items   = blk_bytes / REC_SIZE;
    double gib = (double)total_bytes / (1024.0 * 1024.0 * 1024.0);

    char chuffle_bin[1024];
    resolve_chuffle(argv[0], chuffle_bin, sizeof(chuffle_bin));

    int plen = snprintf(tmp_path, sizeof(tmp_path), "%s/.chuffle_bench_XXXXXX", dir);
    if (plen < 0 || (size_t)plen >= sizeof(tmp_path)) fail("DIR path is too long");

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0)
        fail_sys("sigaction failed", NULL);
    atexit(cleanup);

    uint8_t *buf = malloc(BUF_BYTES);
    if (!buf) fail("out of memory");

    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, &old);
    int fd = mkstemp(tmp_path);
    if (fd >= 0) tmp_owned = 1;
    sigprocmask(SIG_SETMASK, &old, NULL);
    if (fd < 0) fail_sys("cannot create temporary file in", dir);

    printf("File: %.2f GiB (%llu x %d B) | Mem: %llu MiB | Block: %llu KiB\n",
           gib, (unsigned long long)total_recs, REC_SIZE,
           (unsigned long long)mem_mib, (unsigned long long)blk_kib);

    double t0 = now_sec();
    generate_file(fd, total_recs, buf);
    double dt = now_sec() - t0;
    printf("Generate + write + fsync: %6.2f s  (%.2f GiB/s)\n", dt, rate_gibs(gib, dt));

    t0 = now_sec();
    verify_fd(fd, total_recs, buf, 0);
    dt = now_sec() - t0;
    printf("Read + verify:            %6.2f s  (%.2f GiB/s)\n", dt, rate_gibs(gib, dt));

    sync_and_evict_fd(fd);
    t0 = now_sec();
    run_chuffle(chuffle_bin, tmp_path, chunk_items, blk_items);
    dt = now_sec() - t0;
    printf("chuffle (in place):       %6.2f s  (%.2f GiB/s of file size)\n", dt, rate_gibs(gib, dt));

    sync_and_evict_fd(fd);
    t0 = now_sec();
    uint64_t adj_inc = verify_fd(fd, total_recs, buf, 1);
    dt = now_sec() - t0;
    printf("Verify (post-chuffle):    %6.2f s  (ok, adjacent pairs left: %llu, about 1 expected)\n",
           dt, (unsigned long long)adj_inc);

    if (close(fd) < 0) fail_sys("close failed", NULL);
    free(buf);
    return 0;
}
