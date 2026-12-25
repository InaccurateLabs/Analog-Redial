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
static const int LIVE[6][20] = {
    { 297, 333, 354, 348, 364, 371, 366, 364, 342, 354, 352, 337, 320, 319, 292, 289, 284, 274, 258, 244 },
    { 260, 281, 296, 280, 292, 301, 307, 306, 332, 344, 321, 296, 312, 318, 302, 288, 280, 268, 255, 256 },
    { 169, 286, 292, 284, 297, 302, 317, 171, 339, 340, 338, 327, 314, 307, 293, 293, 288, 259, 256, 257 },
    { 71, 84, 85, 81, 83, 83, 83, 72, 61, 71, 70, 68, 65, 65, 63, 58, 47, 80, 79, 79 },
    { 91, 93, 91, 89, 92, 90, 87, 86, 73, 75, 69, 73, 73, 70, 67, 66, 63, 52, 87, 87 },
    { 90, 88, 89, 81, 87, 85, 85, 85, 75, 72, 73, 73, 71, 70, 67, 65, 62, 61, 91, 96 },
};

static void live(const int *lv, double gain)
{
    for (int i = (int)(0.3 * RATE); i < RATE * SECS; i++) {
        double t = i / (double)RATE - 0.3, w = t / 0.02225;
        int k = (int)w;
        double a = k < 19 ? lv[k] + (lv[k + 1] - lv[k]) * (w - k) : lv[19] * exp(-(w - 19) * 0.02225 / 0.75);
        buf[i] += (int16_t)(gain * a * sin(2 * M_PI * 1183.5 * t));
    }
}

/* Every coin heard, as a sum and a count. */
static int run(int *count)
{
    coin_bell_det_t d;
    coin_bell_init(&d, RATE);
    int sum = 0;
    *count = 0;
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
    for (int i = 0; i < 6; i++) {
        noise(5); live(LIVE[i], 1); add(350, 1000, 0, 99, 9); add(440, 1000, 0, 99, 9); c = run(&n);
        CHECK(n == 1 && c == (i < 3 ? 5 : 10), "live coin %d: %d coins, %d c", i, n, c);
        if (i < 3) continue;
        noise(5); live(LIVE[i], 3); c = run(&n);
        CHECK(n == 1 && c == 10, "live dime %d, 3x as loud: %d coins, %d c", i, n, c);
    }
    noise(5); add(1739, 40, 0.30, 0.2, 0.42); add(2347, 40, 0.30, 0.2, 0.42); add(642, 40, 0.30, 0.2, 0.42); c = run(&n);
    CHECK(n == 1 && c == 25, "quarter: %d coins, %d c", n, c);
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
