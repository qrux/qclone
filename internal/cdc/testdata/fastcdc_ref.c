/* fastcdc_ref.c: a reference FastCDC chunker, written from the text of spec
 * qclone-v7.3 5.8.4 (the definition) and 5.8.9 (the generator and vectors),
 * not from internal/cdc's Go. It's deliberately plain: one byte at a time,
 * exactly as the spec's pseudocode reads.
 *
 * It prints every vector's cuts, one vector per line: the vector's name, its
 * number of chunks, then the end offset of each chunk, separated by single
 * spaces. internal/cdc's TestPrintCuts writes the same format, and
 * testdata/cdc-vectors.sh diffs the two.
 *
 * Build: cc -O2 -o fastcdc_ref fastcdc_ref.c
 *
 * Built with -DUSE_REVFS, -I$REVFS/include and $REVFS/src/chunker.c, it
 * prints RevFS's cuts instead, through rv_chunker_scan, in the same format.
 * That assumes rv_chunker_scan's contract stays what it is today: it returns
 * the number of bytes up to the cut (the chunk's length, when called at a
 * chunk's start) and resets itself, or 0 when the buffer holds no cut. Each
 * call gets all of the input that's left, starting at a chunk's start, so a
 * cut is never at the buffer's first byte and 0 is never ambiguous.
 */
#ifdef USE_REVFS
#include "revfs.h"
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIN_SIZE    16384
#define NORMAL_SIZE 65536
#define MAX_SIZE    262144

#define GOLDEN 0x9E3779B97F4A7C15ULL

static uint64_t GEAR[256];
static uint64_t MASK_S, MASK_L;

static uint64_t mix(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static void gear_init(void) {
    uint64_t x = GOLDEN;
    for (int i = 0; i < 256; i++) {
        x += GOLDEN;
        GEAR[i] = mix(x);
    }
}

/* spread(k): bit 16 + floor(j * 48 / k) set for each j = 0 .. k-1. */
static uint64_t spread(int k) {
    uint64_t m = 0;
    for (int j = 0; j < k; j++)
        m |= (uint64_t)1 << (16 + (j * 48) / k);
    return m;
}

/* The streaming state: h and i, both 0 at the start of a file and after
 * each cut. Cuts are recorded as absolute end offsets. */
struct chunker {
    uint64_t h;
    uint64_t i;
    uint64_t pos;   /* bytes of the file seen so far */
    uint64_t *cuts;
    size_t ncuts, cap;
};

static void record(struct chunker *c, uint64_t end) {
    if (c->ncuts == c->cap) {
        c->cap = c->cap ? 2 * c->cap : 64;
        c->cuts = realloc(c->cuts, c->cap * sizeof *c->cuts);
        if (!c->cuts) { perror("realloc"); exit(1); }
    }
    c->cuts[c->ncuts++] = end;
}

/* Feed one buffer; the state carries over to the next call. */
static void feed(struct chunker *c, const uint8_t *buf, size_t len) {
    for (size_t k = 0; k < len; k++) {
        uint8_t b = buf[k];
        if (c->i >= MIN_SIZE) {
            c->h = (c->h << 1) + GEAR[b];
            uint64_t mask = c->i < NORMAL_SIZE ? MASK_S : MASK_L;
            if ((c->h & mask) == 0) {
                /* The chunk is the i bytes before b; b starts the next. */
                record(c, c->pos);
                c->h = 0;
                c->i = 0;
            }
        }
        c->i = c->i + 1;
        c->pos++;
        if (c->i == MAX_SIZE) {
            record(c, c->pos);
            c->h = 0;
            c->i = 0;
        }
    }
}

/* End of input: the bytes since the last cut, if any, are the last chunk. */
static void finish(struct chunker *c) {
    if (c->i > 0)
        record(c, c->pos);
}

static void print_cuts(const char *name, const uint8_t *data, size_t len) {
    struct chunker c;
    memset(&c, 0, sizeof c);
#ifdef USE_REVFS
    rv_chunker *rv = rv_chunker_new(MIN_SIZE, NORMAL_SIZE, MAX_SIZE);
    if (!rv) { fprintf(stderr, "rv_chunker_new failed\n"); exit(1); }
    size_t off = 0;
    while (off < len) {
        size_t n = rv_chunker_scan(rv, data + off, len - off);
        if (n == 0)
            break;
        off += n;
        record(&c, off);
    }
    if (off < len)
        record(&c, len);
    rv_chunker_free(rv);
#else
    /* Feed in odd-sized pieces, to exercise the state carrying over. */
    size_t step = 4093;
    for (size_t off = 0; off < len; off += step)
        feed(&c, data + off, len - off < step ? len - off : step);
    finish(&c);
#endif
    printf("%s %zu", name, c.ncuts);
    for (size_t k = 0; k < c.ncuts; k++)
        printf(" %llu", (unsigned long long)c.cuts[k]);
    printf("\n");
    free(c.cuts);
}

/* The generator: splitmix64 with seed s, each output little-endian. */
static void generate(uint64_t seed, uint8_t *out, size_t len) {
    uint64_t x = seed;
    for (size_t off = 0; off < len; off += 8) {
        x += GOLDEN;
        uint64_t z = mix(x);
        for (int b = 0; b < 8 && off + b < len; b++)
            out[off + b] = (uint8_t)(z >> (8 * b));
    }
}

int main(void) {
    gear_init();
    MASK_S = spread(18);
    MASK_L = spread(14);

    if (GEAR[0] != 0x6e789e6aa1b965f4ULL || GEAR[1] != 0x06c45d188009454fULL ||
        GEAR[255] != 0xcbdc6d34b7c7534dULL) {
        fprintf(stderr, "fastcdc_ref: gear check values wrong\n");
        return 1;
    }
    if (MASK_S != 0x2525252525250000ULL || MASK_L != 0x1224491224490000ULL) {
        fprintf(stderr, "fastcdc_ref: masks wrong\n");
        return 1;
    }

    const size_t n1 = 1048576;
    uint8_t *v1 = malloc(n1);
    uint8_t *v2 = malloc(n1 + 1);
    uint8_t *v3 = calloc(n1, 1);
    if (!v1 || !v2 || !v3) { perror("malloc"); return 1; }
    generate(0, v1, n1);
    memcpy(v2, v1, 100000);
    v2[100000] = 0x5A;
    memcpy(v2 + 100001, v1 + 100000, n1 - 100000);

    print_cuts("V1", v1, n1);
    print_cuts("V2", v2, n1 + 1);
    print_cuts("V3", v3, n1);
    print_cuts("V4", v1, 16383);
    print_cuts("V5", v1, 16384);
    print_cuts("V6", v1, 16385);
    print_cuts("V7", v1, 66536);
    print_cuts("empty", v1, 0);

    free(v1);
    free(v2);
    free(v3);
    return 0;
}
