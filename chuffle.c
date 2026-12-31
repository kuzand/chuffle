// Chuffling (chunk + shuffle): shuffle a file larger than memory, in place and without bias.
//
//   1. Take the file one chunk at a time: read it, shuffle it in memory (Fisher-Yates),
//      and write it back to the same place.
//   2. Merge groups of chunks in place (repeating in rounds if needed). The next item
//      comes from a chunk chosen with probability proportional to its remaining items,
//      using rejection sampling.
//
// Example with 2 chunks of 6 items and blocks of 2 items:
//
//   file:      [ 1  2 |  3  4 |  5  6]   [ 7  8 |  9 10 | 11 12]
//   shuffled:  [ 4  1 |  6  3 |  2  5]   [ 9 12 |  7 11 | 10  8]
//   in memory:                 [ 2  5]                   [10  8]
//
// Each chunk is consumed from its end, and each output block's destination is chosen
// BEFORE its items.
//
// Compile:  gcc -O3 -std=c11 -Wall -Wextra -Wpedantic -o chuffle chuffle.c
// Run:      ./chuffle FILE ITEM_SIZE [CHUNK_SIZE BLOCK_SIZE [SEED]]

#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_IO_STEP ((size_t)1 << 30)  // 1 GiB cap: macOS pread/pwrite fail above INT_MAX

// ---------- Small helpers ----------

static void fail(const char *fmt, ...) {
    va_list ap;
    fprintf(stderr, "chuffle: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static void fail_sys(const char *what, const char *detail) {
    if (detail)
        fprintf(stderr, "chuffle: %s '%s': %s\n", what, detail, strerror(errno));
    else
        fprintf(stderr, "chuffle: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void *xmalloc_array(uint64_t count, size_t elem_size) {
    if (count == 0 || elem_size == 0 || count > SIZE_MAX / elem_size)
        fail("requested buffer is too large");
    void *p = malloc((size_t)count * elem_size);
    if (!p) fail("out of memory");
    return p;
}

static uint64_t min_u64(uint64_t a, uint64_t b) { return a < b ? a : b; }

static void read_bytes(int fd, void *buf, size_t n, uint64_t off) {
    uint8_t *p = buf;
    while (n > 0) {
        size_t step = n > MAX_IO_STEP ? MAX_IO_STEP : n;
        ssize_t r = pread(fd, p, step, (off_t)off);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) fail_sys("read failed", NULL);
        if (r == 0) fail("unexpected end of file");
        p += r; off += r; n -= r;
    }
}

static void write_bytes(int fd, const void *buf, size_t n, uint64_t off) {
    const uint8_t *p = buf;
    while (n > 0) {
        size_t step = n > MAX_IO_STEP ? MAX_IO_STEP : n;
        ssize_t w = pwrite(fd, p, step, (off_t)off);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) fail_sys("write failed", NULL);
        if (w == 0) fail("short write");
        p += w; off += w; n -= w;
    }
}

static uint64_t random_seed(void) {
    uint64_t seed = 0;
    uint8_t *p = (uint8_t *)&seed;
    size_t n = sizeof(seed);
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) fail_sys("cannot open", "/dev/urandom");
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) fail_sys("cannot read", "/dev/urandom");
        if (r == 0) fail("unexpected end of /dev/urandom");
        p += r; n -= r;
    }
    close(fd);
    return seed;
}

// ---------- Random numbers: SplitMix64 with unbiased rejection ----------

typedef struct { uint64_t state; } rng_t;

static uint64_t rng_u64(rng_t *rng) {
    uint64_t x = (rng->state += 0x9e3779b97f4a7c15ULL);
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

// Uniform integer in [0, bound), one division per attempt, no modulo bias.
static uint64_t rng_below(rng_t *rng, uint64_t bound) {
    uint64_t x, r;
    do { x = rng_u64(rng); r = x % bound; } while (x - r > -bound);
    return r;
}

// ---------- Step 1: shuffle each chunk in memory ----------

static void fisher_yates(uint8_t *items, uint64_t count, size_t item_size,
                         uint8_t *tmp, rng_t *rng) {
    for (uint64_t i = count; i > 1; i--) {
        uint64_t j = rng_below(rng, i);
        if (j != i - 1) {
            uint8_t *a = items + (i - 1) * item_size;
            uint8_t *b = items + j * item_size;
            memcpy(tmp, a, item_size);
            memcpy(a, b, item_size);
            memcpy(b, tmp, item_size);
        }
    }
}

// ---------- Step 2: in-place k-way merge of contiguous runs ----------
// A run is a shuffled stretch of the file: one chunk at first, longer after each round.

typedef struct {
    uint8_t *buf;    // start of this run's block buffer in memory
    uint8_t *cur;    // one past the last unread item in buf
    uint64_t start;  // starting item index of this run in the file
    uint64_t left;   // unread items remaining in this run (memory + disk)
} chunk_t;

// Load the last unread block of run c and return its freed byte offset.
static uint64_t load_block(int fd, chunk_t *c, uint64_t block_size, size_t item_size) {
    uint64_t count = (c->left - 1) % block_size + 1;  // full block, or short one at the end
    uint64_t off = (c->start + c->left - count) * item_size;
    size_t bytes = (size_t)count * item_size;
    read_bytes(fd, c->buf, bytes, off);
    c->cur = c->buf + bytes;
    return off;
}

static uint64_t largest_left(const chunk_t *ch, size_t active) {
    uint64_t u = 0;
    for (size_t j = 0; j < active; j++)
        if (ch[j].left > u) u = ch[j].left;
    return u;
}

// Choose run j with probability ch[j].left / (sum of left).
// u must be at least as large as every ch[j].left.
static size_t choose_chunk(const chunk_t *ch, size_t active, uint64_t u, rng_t *rng) {
    for (;;) {
        size_t j = rng_below(rng, active);
        if (rng_below(rng, u) < ch[j].left) return j;  // accept with probability left / u
    }
}

static void merge_group(int fd, uint64_t start, uint64_t total, uint64_t run,
                        uint64_t block_size, size_t item_size, uint8_t *mem,
                        chunk_t *ch, uint64_t *free_places, rng_t *rng) {
    size_t k = (total - 1) / run + 1;
    size_t blk_bytes = (size_t)block_size * item_size;
    size_t num_free = 0;

    for (size_t j = 0; j < k; j++) {
        ch[j].buf = mem + j * blk_bytes;
        ch[j].start = start + j * run;
        ch[j].left = min_u64(run, total - j * run);
        free_places[num_free++] = load_block(fd, &ch[j], block_size, item_size);
    }

    uint8_t *out_buf = mem + k * blk_bytes;
    size_t active = k, since_u = k;
    uint64_t done = 0, u = 0;

    while (done < total) {
        // Choose the place BEFORE drawing the items, otherwise the shuffle is biased.
        // Taking the newest free place also handles a short last block: its place is on
        // top of the stack, and the first output block has the same length.
        uint64_t place = free_places[--num_free];
        uint64_t count = (total - done - 1) % block_size + 1;

        uint8_t *out = out_buf;
        for (uint64_t i = 0; i < count; i++) {
            // Refresh u every "active" draws; a stale u stays valid since left only decreases.
            if (since_u >= active) {
                since_u = 0;
                u = largest_left(ch, active);
            }
            size_t j = active == 1 ? 0 : choose_chunk(ch, active, u, rng);

            ch[j].cur -= item_size;
            memcpy(out, ch[j].cur, item_size);
            out += item_size;
            ch[j].left--;
            done++;
            since_u++;

            if (ch[j].left == 0)
                ch[j] = ch[--active];
            else if (ch[j].cur == ch[j].buf)
                free_places[num_free++] = load_block(fd, &ch[j], block_size, item_size);
        }
        write_bytes(fd, out_buf, (size_t)count * item_size, place);
    }
}

// ---------- Top-level multi-round chuffling ----------

static void chuffle(int fd, uint64_t N, size_t item_size,
                    uint64_t chunk_size, uint64_t block_size, rng_t *rng) {
    if (N <= 1) return;

    uint64_t num_chunks = (N - 1) / chunk_size + 1;
    uint64_t fan_in = chunk_size / block_size - 1;
    if (num_chunks > 1 && fan_in < 2)
        fail("CHUNK_SIZE (%llu) must be at least 3 blocks (%llu items) when the file has more than one chunk",
             (unsigned long long)chunk_size,
             (unsigned long long)(block_size <= UINT64_MAX / 3 ? 3 * block_size : UINT64_MAX));

    // Allocate all working memory before modifying the file.
    uint64_t max_k = min_u64(num_chunks, fan_in);
    uint8_t *mem = xmalloc_array(min_u64(chunk_size, N), item_size);
    uint8_t *tmp = xmalloc_array(1, item_size);
    chunk_t *ch = num_chunks > 1 ? xmalloc_array(max_k, sizeof(*ch)) : NULL;
    uint64_t *free_places = num_chunks > 1 ? xmalloc_array(max_k + 1, sizeof(*free_places)) : NULL;

    // Step 1: shuffle each chunk in place.
#ifdef POSIX_FADV_SEQUENTIAL
    (void)posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif
    for (uint64_t start = 0, count; start < N; start += count) {
        count = min_u64(chunk_size, N - start);
        read_bytes(fd, mem, (size_t)count * item_size, start * item_size);
        fisher_yates(mem, count, item_size, tmp, rng);
        write_bytes(fd, mem, (size_t)count * item_size, start * item_size);
    }

    // Step 2: merge groups of fan_in runs until the whole file is one run.
#ifdef POSIX_FADV_RANDOM
    if (num_chunks > 1) (void)posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
#endif
    for (uint64_t run = chunk_size, merged; run < N; run = merged) {
        merged = N / run < fan_in ? N : run * fan_in;  // min(run * fan_in, N), no overflow
        for (uint64_t start = 0, total; start < N; start += total) {
            total = min_u64(merged, N - start);
            if (total > run)
                merge_group(fd, start, total, run, block_size, item_size, mem, ch, free_places, rng);
        }
    }

    free(free_places);
    free(ch);
    free(tmp);
    free(mem);
}

// ---------- Main ----------

static void usage(FILE *out) {
    fprintf(out,
            "Usage: chuffle FILE ITEM_SIZE [CHUNK_SIZE BLOCK_SIZE [SEED]]\n"
            "\n"
            "Shuffle a file of fixed-size items in place and without bias.\n"
            "  ITEM_SIZE   size of one item in bytes\n"
            "  CHUNK_SIZE  items in one chunk (default: ~256 MiB, at least 3 blocks)\n"
            "  BLOCK_SIZE  items in one disk block (default: ~1 MiB, at least 1 item)\n"
            "  SEED        64-bit unsigned seed (default: random, printed to stderr)\n"
            "\n"
            "FILE is overwritten in place. If interrupted, items may be lost or duplicated. Keep a backup.\n");
}

static uint64_t parse_u64(const char *s, const char *name) {
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno == ERANGE)
        fail("%s is out of range, got '%s'", name, s);
    if (errno || end == s || *end != '\0' || s[0] < '0' || s[0] > '9')
        fail("%s must be a whole number, got '%s'", name, s);
    return (uint64_t)v;
}

int main(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        usage(stdout);
        return 0;
    }
    if (argc != 3 && argc != 5 && argc != 6) {
        fprintf(stderr, "chuffle: expected 2, 4, or 5 arguments\n\n");
        usage(stderr);
        return 1;
    }

    uint64_t item_size_u64 = parse_u64(argv[2], "ITEM_SIZE");
    if (item_size_u64 < 1 || item_size_u64 > SIZE_MAX)
        fail("ITEM_SIZE must be between 1 and %zu", SIZE_MAX);
    size_t item_size = (size_t)item_size_u64;

    uint64_t block_size = item_size < (1U << 20) ? (1U << 20) / item_size : 1;
    uint64_t blocks_per_chunk = (256ULL << 20) / (block_size * item_size);
    if (blocks_per_chunk < 3) blocks_per_chunk = 3;
    uint64_t chunk_size = blocks_per_chunk * block_size;
    if (argc >= 5) {
        chunk_size = parse_u64(argv[3], "CHUNK_SIZE");
        block_size = parse_u64(argv[4], "BLOCK_SIZE");
        if (chunk_size < 1 || block_size < 1)
            fail("CHUNK_SIZE and BLOCK_SIZE must be at least 1");
        if (chunk_size % block_size != 0) {
            uint64_t suggested = (chunk_size / block_size) * block_size;
            if (suggested < block_size)
                suggested = block_size <= UINT64_MAX / 3 ? 3 * block_size : block_size;
            fail("CHUNK_SIZE (%llu) must be a multiple of BLOCK_SIZE (%llu) (try %llu)",
                 (unsigned long long)chunk_size, (unsigned long long)block_size,
                 (unsigned long long)suggested);
        }
    }

    uint64_t seed = 0;
    if (argc == 6) seed = parse_u64(argv[5], "SEED");

    int fd = open(argv[1], O_RDWR);
    if (fd < 0) fail_sys("cannot open", argv[1]);
    // If stdin, stdout or stderr was closed, FILE could get its descriptor and
    // our messages would be written into the data.
    if (fd <= 2) {
        int nfd = fcntl(fd, F_DUPFD, 3);
        if (nfd < 0) {
            int saved = errno;
            close(fd);
            errno = saved;
            fail_sys("cannot duplicate fd", argv[1]);
        }
        close(fd);
        fd = nfd;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) fail_sys("cannot stat", argv[1]);
    if (!S_ISREG(st.st_mode)) fail("FILE must be a regular file");
    if (st.st_size < 0 || (uint64_t)st.st_size % item_size != 0)
        fail("file size (%lld bytes) is not a multiple of ITEM_SIZE (%zu bytes)",
             (long long)st.st_size, item_size);

    if (argc != 6) {
        seed = random_seed();
        fprintf(stderr, "chuffle: seed %llu\n", (unsigned long long)seed);
    }

    rng_t rng = { seed };
    chuffle(fd, (uint64_t)st.st_size / item_size, item_size, chunk_size, block_size, &rng);

    while (fsync(fd) < 0) {
        if (errno == EINTR) continue;
        fail_sys("fsync failed", argv[1]);
    }
    if (close(fd) < 0) fail_sys("close failed", argv[1]);
    return 0;
}
