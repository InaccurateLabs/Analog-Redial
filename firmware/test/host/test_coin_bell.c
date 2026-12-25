/* Host test for components/payphone/coin_bell.c on synthetic strikes. With .wav files
 * as arguments (8 kHz mu-law, from dial 211) it prints the coins it hears in them. */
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
 * (as the recorded coins do). */
static void add(double hz, double amp, double at, double tau, double stop)
{
    for (int i = (int)(at * RATE); i < RATE * SECS; i++) {
        double t = i / (double)RATE - at;
        double a = amp * exp(-t / tau) * (t + at > stop ? 0.45 : 1.0);
        buf[i] += (int16_t)(a * sin(2 * M_PI * hz * t));
    }
}

static void noise(int amp) { for (int i = 0; i < RATE * SECS; i++) buf[i] = (int16_t)(rand() % (2 * amp + 1) - amp); }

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
    noise(5); add(1183.5, 150, 0.30, 0.5, 0.55); c = run(&n);
    CHECK(n == 1 && c == 5, "nickel: %d coins, %d c", n, c);
    /* The second strike 260 cycles after the first, so it adds to the ring. One that lands out of
     * step cancels part of it, and if it's strong enough the dime reads as a nickel. */
    noise(5); add(1183.5, 120, 0.30, 0.5, 0.75); add(1183.5, 60, 0.30 + 260 / 1183.5, 0.5, 0.75); c = run(&n);
    CHECK(n == 1 && c == 10, "dime: %d coins, %d c", n, c);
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
    add(1140, 30, 0.30, 0.6, 9); add(1230, 30, 0.30, 0.6, 9); add(1183.5, 150, 0.30, 0.5, 0.55); c = run(&n);
    CHECK(n == 1 && c == 5, "nickel over distorted dial tone: %d coins, %d c", n, c);
    noise(5); add(1700, 2000, 0.3, 99, 0.37); add(2200, 2000, 0.3, 99, 0.37); c = run(&n);
    CHECK(n == 0, "a newer phone's coin tone: %d coins", n);
    printf("test_coin_bell: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
