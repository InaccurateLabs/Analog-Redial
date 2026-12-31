/* The half-size voice packs (4-bit ADPCM, for 8 MB boards): every clip must decode, with the code
 * the player uses, to the same length and nearly the same sound as in the full pack. */
#include "g711.h"
#include "ima_adpcm.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char *load(const char *path, long *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FAIL can't open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END); *n = ftell(f); rewind(f);
    unsigned char *b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != (size_t)*n) exit(1);
    b[*n] = 0; fclose(f);
    return b;
}
static unsigned rd32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }
typedef struct { unsigned fmt, bits; const char *idx; const unsigned char *data; unsigned data_n; } pack_t;
static pack_t parse(unsigned char *b, long n)
{
    pack_t p = { 0 };
    for (long at = 12; at + 8 <= n; ) {
        unsigned sz = rd32(b + at + 4); unsigned char *body = b + at + 8;
        if (!memcmp(b + at, "fmt ", 4)) { p.fmt = body[0] | body[1] << 8; p.bits = body[14]; }
        if (!memcmp(b + at, "wxix", 4)) p.idx = (char *)body;
        if (!memcmp(b + at, "data", 4)) { p.data = body; p.data_n = sz; }
        at += 8 + sz + (sz & 1);
    }
    return p;
}

int main(int argc, char **argv)
{
    int fails = 0;
    for (int a = 1; a + 1 < argc; a += 2) {
        long n1, n2;
        pack_t full = parse(load(argv[a], &n1), n1), small = parse(load(argv[a + 1], &n2), n2);
        if (full.fmt != 7 || small.fmt != IMA_PACK_FORMAT || small.bits != 4) { printf("FAIL formats\n"); return 1; }
        if (!strstr(small.idx, "\n#codec ima4\n")) { printf("FAIL no codec line\n"); return 1; }
        int clips = 0; double worst = 1e9, sum = 0; char worst_name[24] = "";
        const char *l = small.idx, *end = (const char *)small.data - 8;
        for (; l && l < end; l = strchr(l, '\n'), l = l ? l + 1 : l) {
            char name[24], key[32]; unsigned long off, len, o1, l1;
            if (sscanf(l, "%23s %lu %lu", name, &off, &len) != 3) continue;
            snprintf(key, sizeof(key), "\n%s ", name);
            const char *m = strstr(full.idx, key);
            if (!m || sscanf(m + strlen(key), "%lu %lu", &o1, &l1) != 2) { printf("FAIL %s missing\n", name); fails++; continue; }
            if (len != (l1 + 1) / 2 || off + len > small.data_n) { printf("FAIL %s length\n", name); fails++; continue; }
            /* In place, in pieces, exactly as play_task() does it. */
            enum { C = 1024 };
            static int16_t buf[C / 2];
            ima_state_t st = { 0 }; double sig = 1, err = 1; unsigned long s = 0;
            for (unsigned long at = 0; at < len; ) {
                size_t got = len - at < C / 4 ? len - at : C / 4;
                uint8_t *dst = (uint8_t *)buf + C - C / 4;
                memcpy(dst, small.data + off + at, got);
                ima_decode(&st, dst, got, buf);
                for (size_t i = 0; i < got * 2 && s < l1; i++, s++) {
                    double x = ulaw_decode(full.data[o1 + s]), e = x - buf[i];
                    sig += x * x; err += e * e;
                }
                at += got;
            }
            double snr = 10 * log10(sig / err);
            clips++; sum += snr;
            if (sig / l1 > 1000 && snr < worst) { worst = snr; strcpy(worst_name, name); }
        }
        printf("%s: %d clips, noise %.0f dB below the voice on average, worst %.0f dB (%s)\n", argv[a + 1], clips, sum / clips, worst, worst_name);
        if (clips < 100 || worst < 12) { printf("FAIL quality or count\n"); fails++; }
    }
    printf("ima_pack: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
