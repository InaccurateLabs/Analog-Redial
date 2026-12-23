/* Renders the speaking clock to a WAV on a computer, from the real pack and the same planning code the board uses
 * (clk_sched.c): ticks, beeps and tones from clk_render(), the sentences placed where clk_choose_form() puts them.
 *
 *   cc -std=gnu11 -O1 -I../../components/timeclock/include clk_demo.c ../../components/timeclock/clk_sched.c -o clk_demo
 *   ./clk_demo wwv   out.wav [seconds [UTC-hour-offset]]     # starts 40 s into a minute
 *   ./clk_demo phone out.wav [seconds [UTC-hour-offset]]
 *
 * 8 kHz, 16-bit mono, like the phone line. The zone is a whole-hour offset from UTC (default -8, Pacific Standard).
 * Not part of run.sh: it needs the pack in firmware/assets/weather/. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "clk_sched.h"

#define SR 8000
#define PACK "../../assets/weather/weather_en.pak"

static int16_t ulaw(uint8_t u)
{
    u = ~u;
    int t = ((u & 0x0F) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

typedef struct { char name[24]; uint32_t off, len; } clip_t;
static clip_t clips[400];
static int nclips;
static uint8_t *data;

static void load_pack(void)
{
    FILE *f = fopen(PACK, "rb");
    if (!f) { perror(PACK); exit(1); }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(sz);
    if (fread(b, 1, sz, f) != (size_t)sz) exit(1);
    fclose(f);
    long pos = 12;
    while (pos + 8 <= sz) {
        uint32_t cs = b[pos + 4] | b[pos + 5] << 8 | b[pos + 6] << 16 | (uint32_t)b[pos + 7] << 24;
        if (!memcmp(b + pos, "wxix", 4)) {
            char *idx = strndup((char *)b + pos + 8, cs), *save, *line = strtok_r(idx, "\n", &save);
            for (line = strtok_r(NULL, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
                clip_t *c = &clips[nclips];
                if (sscanf(line, "%23s %u %u", c->name, &c->off, &c->len) == 3) nclips++;
            }
        } else if (!memcmp(b + pos, "data", 4)) {
            data = b + pos + 8;
        }
        pos += 8 + cs + (cs & 1);
    }
}

static const clip_t *find(uint8_t clip)
{
    char t[16];
    const char *n = clk_clip_name(clip, t, sizeof(t));
    for (int i = 0; i < nclips; i++) if (!strcmp(clips[i].name, n)) return &clips[i];
    fprintf(stderr, "pack has no '%s'\n", n);
    exit(1);
}

/* Builds one form's sentence: its length in ms and, if mix != NULL, places it at start_us. */
static int sentence(clk_style_t st, int64_t mark_s, int offset_h, bool short_form, int16_t *mix, size_t mixn,
                    int64_t t0_us, int64_t start_us)
{
    int64_t local = mark_s + offset_h * 3600;
    int h = (int)((local / 3600) % 24 + 24) % 24, m = (int)((local / 60) % 60), s = (int)(local % 60);
    clk_plan_t p;
    clk_build_plan(&p, st, h, m, s, offset_h == 0 ? CLK_ZONE_UTC : CLK_ZONE_PACIFIC, false, short_form);
    int ms = 0;
    int64_t at = (start_us - t0_us) * SR / 1000000;
    for (int i = 0; i < p.n; i++) {
        const clip_t *c = find(p.item[i].clip);
        if (mix) for (uint32_t k = 0; k < c->len; k++) if (at + (int64_t)k < (int64_t)mixn && at + (int64_t)k >= 0) mix[at + k] = ulaw(data[c->off + k]);
        at += c->len;     /* 8 kHz mu-law: a byte a sample */
        at += (int64_t)p.item[i].gap_ms * SR / 1000;
        ms += (int)(c->len / 8) + p.item[i].gap_ms;
    }
    return ms - p.item[p.n - 1].gap_ms;
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: clk_demo wwv|phone out.wav [seconds [utc-offset-hours]]\n"); return 2; }
    clk_style_t st = !strcmp(argv[1], "phone") ? CLK_STYLE_PHONE : CLK_STYLE_WWV;
    int secs = argc > 3 ? atoi(argv[3]) : (st == CLK_STYLE_WWV ? 150 : 45);
    int off = argc > 4 ? atoi(argv[4]) : -8;
    load_pack();
    int64_t t0_s = 1798000000LL / 60 * 60 + 40;          /* 40 s into a minute */
    int64_t t0_us = t0_s * 1000000;
    size_t n = (size_t)secs * SR;
    int16_t *mix = calloc(n, sizeof(int16_t)), *tones = calloc(n, sizeof(int16_t));
    clk_render(st, t0_us, SR, tones, n);
    /* every beep in range: plan its sentence as the board would at the earliest moment it plans it */
    for (int64_t mark = clk_next_mark_s(st, t0_us - 20000000); mark * 1000000 < t0_us + (int64_t)secs * 1000000 + 1000000;
         mark += CLK_PERIOD_S(st)) {
        int64_t mark_us = mark * 1000000;
        int64_t plan_at = mark_us - (st == CLK_STYLE_WWV ? 15000000LL : 10000000LL);
        int64_t now = plan_at > t0_us ? plan_at : t0_us;      /* the clock was started at t0 */
        int full = sentence(st, mark, off, false, NULL, 0, 0, 0);
        int shrt = st == CLK_STYLE_PHONE ? sentence(st, mark, off, true, NULL, 0, 0, 0) : -1;
        int64_t start;
        clk_form_t f = clk_choose_form(st, mark_us, now, 150000, full, shrt, &start);
        int64_t local = mark + off * 3600;
        printf("beep at %02d:%02d:%02d local: full %d ms, short %d ms -> %s", (int)((local / 3600) % 24 + 24) % 24,
               (int)((local / 60) % 60), (int)(local % 60), full, shrt,
               f == CLK_FORM_FULL ? "full" : f == CLK_FORM_SHORT ? "short" : "none (joined too late)");
        if (f != CLK_FORM_NONE) {
            sentence(st, mark, off, f == CLK_FORM_SHORT, mix, n, t0_us, start + 150000);   /* + the player's lead: when sound starts */
            printf(", sound from %.2f s before the beep", (double)(mark_us - (start + 150000)) / 1e6);
        }
        printf("\n");
    }
    FILE *w = fopen(argv[2], "wb");
    uint32_t bytes = (uint32_t)(n * 2), rate = SR, br = SR * 2;
    uint16_t fmt = 1, ch = 1, ba = 2, bits = 16;
    uint32_t riff = 36 + bytes, fl = 16;
    fwrite("RIFF", 1, 4, w); fwrite(&riff, 4, 1, w); fwrite("WAVEfmt ", 1, 8, w); fwrite(&fl, 4, 1, w);
    fwrite(&fmt, 2, 1, w); fwrite(&ch, 2, 1, w); fwrite(&rate, 4, 1, w); fwrite(&br, 4, 1, w); fwrite(&ba, 2, 1, w);
    fwrite(&bits, 2, 1, w); fwrite("data", 1, 4, w); fwrite(&bytes, 4, 1, w);
    for (size_t i = 0; i < n; i++) {
        int32_t v = mix[i] + tones[i];
        int16_t o = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        fwrite(&o, 2, 1, w);
    }
    fclose(w);
    return 0;
}
