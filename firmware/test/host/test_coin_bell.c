/* Host test for components/payphone/coin_bell.c on synthetic strikes. With .wav files
 * as arguments (8 kHz mu-law, from dial 211) it prints the coins it hears in them; nickels
 * and dimes aren't told apart there, as the recorder's gain changes the levels. */
#include "coin_bell.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
#define RATE 16000
#define SECS 2
static int16_t buf[RATE * SECS];

/* A strike that fades with `tau`, and drops to 45% at `stop`, when the coin leaves the bell
 * (as a quarter's gong does). */
static void add(double hz, double amp, double at, double tau, double stop)
{
    for (int i = (int)(at * RATE); i < RATE * SECS; i++) {
        double t = i / (double)RATE - at;
        double a = amp * exp(-t / tau) * (t + at > stop ? 0.45 : 1.0);
        buf[i] += (int16_t)(a * sin(2 * M_PI * hz * t));
    }
}

static void noise(int amp) { for (int i = 0; i < RATE * SECS; i++) buf[i] = (int16_t)(rand() % (2 * amp + 1) - amp); }

/* The bell's level every 22.25 ms as logged by the board for real coins, then a slow fade. */
static const struct { int cents; int lv[26]; } LIVE[] = {
    { 5, { 297, 333, 354, 348, 364, 371, 366, 364, 342, 354, 352, 337, 320, 319, 292, 289, 284, 274, 258, 244 } },
    { 5, { 260, 281, 296, 280, 292, 301, 307, 306, 332, 344, 321, 296, 312, 318, 302, 288, 280, 268, 255, 256 } },
    { 5, { 169, 286, 292, 284, 297, 302, 317, 171, 339, 340, 338, 327, 314, 307, 293, 293, 288, 259, 256, 257 } },
    { 10, { 71, 84, 85, 81, 83, 83, 83, 72, 61, 71, 70, 68, 65, 65, 63, 58, 47, 80, 79, 79 } },
    { 10, { 91, 93, 91, 89, 92, 90, 87, 86, 73, 75, 69, 73, 73, 70, 67, 66, 63, 52, 87, 87 } },
    { 10, { 90, 88, 89, 81, 87, 85, 85, 85, 75, 72, 73, 73, 71, 70, 67, 65, 62, 61, 91, 96 } },
    { 5, { 56, 94, 104, 61, 117, 120, 122, 125, 123, 115, 105, 112, 101, 112, 107, 99, 90, 89, 86, 82, 78, 74, 72, 69, 66, 60 } },
    { 5, { 84, 93, 96, 97, 103, 107, 109, 111, 107, 95, 101, 99, 103, 98, 96, 93, 93, 119, 101, 76, 76, 74, 73, 68, 63, 59 } },
    { 5, { 86, 88, 93, 93, 96, 101, 106, 107, 114, 110, 108, 109, 90, 82, 76, 89, 93, 93, 88, 85, 82, 102, 78, 70, 67, 65 } },
    { 5, { 58, 80, 87, 84, 85, 91, 93, 101, 113, 112, 107, 115, 76, 79, 81, 95, 93, 77, 89, 99, 79, 78, 74, 71, 69, 65 } },
    { 5, { 80, 85, 93, 89, 97, 107, 120, 115, 114, 110, 107, 77, 118, 100, 100, 95, 92, 88, 85, 82, 80, 75, 71, 69, 65, 61 } },
    { 10, { 180, 319, 305, 302, 299, 298, 294, 291, 286, 210, 239, 231, 234, 233, 225, 219, 211, 185, 271, 288, 277, 274, 267, 261, 251, 239 } },
    { 10, { 262, 316, 314, 292, 296, 297, 286, 286, 262, 239, 241, 223, 233, 238, 230, 220, 210, 122, 288, 290, 283, 277, 270, 271, 255, 250 } },
    { 10, { 289, 314, 313, 263, 278, 275, 280, 273, 270, 221, 222, 211, 225, 222, 216, 207, 201, 198, 315, 332, 340, 341, 328, 324, 305, 286 } },
    { 10, { 204, 304, 304, 292, 285, 289, 275, 262, 262, 240, 251, 214, 211, 218, 210, 206, 200, 41, 293, 293, 287, 283, 279, 275, 280, 259 } },
    { 10, { 200, 295, 293, 267, 17, 272, 266, 260, 252, 244, 235, 190, 197, 201, 198, 191, 181, 176, 167, 173, 304, 317, 315, 309, 307, 292 } },
};
#define N_LIVE ((int)(sizeof(LIVE) / sizeof(LIVE[0])))

static void live(const int *lv, double gain)
{
    int last = 25;
    while (!lv[last]) last--;                    /* the first six were logged for 20 windows */
    for (int i = (int)(0.3 * RATE); i < RATE * SECS; i++) {
        double t = i / (double)RATE - 0.3, w = t / 0.02225;
        int k = (int)w;
        double a = k < last ? lv[k] + (lv[k + 1] - lv[k]) * (w - k) : lv[last] * exp(-(w - last) * 0.02225 / 0.75);
        buf[i] += (int16_t)(gain * a * sin(2 * M_PI * 1183.5 * t));
    }
}

/* Every coin heard, as a sum and a count. */
static bool settle = true;
static int run(int *count)
{
    coin_bell_det_t d;
    coin_bell_init(&d, RATE);
    int sum = 0;
    *count = 0;
    static const int16_t quiet[RATE / 10];
    for (int i = 0; i < 11 && settle; i++) coin_bell_push(&d, quiet, RATE / 10);   /* past the pickup */
    for (int i = 0; i < RATE * SECS; i += 320) {
        int c = coin_bell_push(&d, buf + i, 320);
        if (c) { sum += c; ++*count; }
    }
    return sum;
}

static int ulaw(uint8_t u)
{
    u = ~u;
    int s = ((((u & 15) << 3) + 0x84) << ((u >> 4) & 7)) - 0x84;
    return u & 0x80 ? -s : s;
}

static void file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) { printf("%s: can't open\n", path); return; }
    static uint8_t raw[8000 * 120];
    size_t n = fread(raw, 1, sizeof(raw), f), i = 0;
    fclose(f);
    while (i + 8 < n && memcmp(raw + i, "data", 4)) i++;
    i += 8;
    coin_bell_det_t d;
    coin_bell_init(&d, 8000);
    const char *b = strrchr(path, '/');
    printf("%s:", b ? b + 1 : path);
    for (size_t k = i; k < n; k++) {
        int16_t s = (int16_t)(ulaw(raw[k]) / 8);   /* the recorder's usual gain on a quiet line */
        int c = coin_bell_push(&d, &s, 1);
        if (c) printf(" %d@%.1fs", c, (k - i) / 8000.0);
    }
    printf("\n");
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        for (int i = 1; i < argc; i++) file(argv[i]);
        return 0;
    }
    int n, c;
    noise(5); c = run(&n);
    CHECK(n == 0, "noise: %d coins", n);
    static const double GAIN[] = { 1, 0.4, 3 };
    for (int i = 0; i < N_LIVE; i++)
        for (int g = 0; g < 3; g++) {
            noise(5); live(LIVE[i].lv, GAIN[g]); add(350, 1000, 0, 99, 9); add(440, 1000, 0, 99, 9); c = run(&n);
            CHECK(n == 1 && c == LIVE[i].cents, "live coin %d (%d c), level x%.1f: %d coins, %d c", i, LIVE[i].cents, GAIN[g], n, c);
        }
    noise(5); add(1739, 40, 0.30, 0.03, 0.34); add(2347, 40, 0.30, 0.03, 0.34); c = run(&n);
    CHECK(n == 0, "a dime brushing the gong: %d coins, %d c", n, c);
    noise(5); add(1739, 40, 0.30, 0.2, 0.42); add(2347, 40, 0.30, 0.2, 0.42); add(642, 40, 0.30, 0.2, 0.42); c = run(&n);
    CHECK(n == 1 && c == 25, "quarter: %d coins, %d c", n, c);
    noise(1); add(1739, 3, 0.30, 0.2, 0.42); add(2347, 3, 0.30, 0.2, 0.42); c = run(&n);
    CHECK(n == 0, "a faint gong: %d coins, %d c", n, c);
    settle = false;
    noise(5); add(1739, 40, 0.30, 0.2, 0.42); add(2347, 40, 0.30, 0.2, 0.42); c = run(&n);
    CHECK(n == 0, "a gong as the handset is lifted: %d coins, %d c", n, c);
    noise(5); live(LIVE[15].lv, 1); c = run(&n);
    CHECK(n == 1 && c == 10, "a dime right after lifting: %d coins, %d c", n, c);
    settle = true;
    noise(5); add(1183.5, 300, 0.30, 0.03, 9); c = run(&n);
    CHECK(n == 0, "a knock: %d coins", n);
    noise(2000); c = run(&n);
    CHECK(n == 0, "loud noise: %d coins", n);
    noise(5); add(350, 2000, 0, 99, 9); add(440, 2000, 0, 99, 9); c = run(&n);
    CHECK(n == 0, "dial tone: %d coins", n);
    /* A jolt distorts the dial tone: tones either side of the bell, with a dime's timing. */
    noise(5); add(350, 1000, 0, 99, 9); add(440, 1000, 0, 99, 9);
    add(1140, 60, 0.30, 0.6, 9); add(1230, 60, 0.30, 0.6, 9); c = run(&n);
    CHECK(n == 0, "distorted dial tone: %d coins", n);
    noise(5); add(350, 1000, 0, 99, 9); add(440, 1000, 0, 99, 9);
    add(1140, 30, 0.30, 0.6, 9); add(1230, 30, 0.30, 0.6, 9); add(1183.5, 350, 0.30, 0.75, 9); c = run(&n);
    CHECK(n == 1 && c == 5, "nickel over distorted dial tone: %d coins, %d c", n, c);
    noise(5); add(1700, 2000, 0.3, 99, 0.37); add(2200, 2000, 0.3, 99, 0.37); c = run(&n);
    CHECK(n == 0, "a newer phone's coin tone: %d coins", n);
    printf("test_coin_bell: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
