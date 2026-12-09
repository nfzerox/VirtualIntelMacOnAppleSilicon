#!/usr/bin/env python3
"""Compiled SSE2 kernels, as clang -O2 writes them from intrinsics and plain C: the engine against Rosetta, ns per item, best of three.
cliffs.py times one instruction form; this says what a form's cost does to real loops. Each kernel prints a checksum that must agree.
Usage: bench-simd.py [engine-run ...]   Extra engine binaries (an older build, say) get a column each."""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "bench-simd")
engines = sys.argv[1:] or [os.path.join(here, "..", ".build", "release", "engine-run")]

SOURCE = r"""
#include "flatlibc.h"
#include <emmintrin.h>
#define N 4096
static float fa[N + 16] __attribute__((aligned(16))), fb[N + 16] __attribute__((aligned(16))), fc[N + 16] __attribute__((aligned(16)));
static uint32_t ia[N + 16] __attribute__((aligned(16))), ib[N + 16] __attribute__((aligned(16))), ic[N + 16] __attribute__((aligned(16)));
static double da[N + 16] __attribute__((aligned(16)));
static uint32_t hist[256];

// 4x4 matrices, the textbook SSE product: four broadcasts by shufps a row.
static uint64_t mat4(void) {
    for (int m = 0; m + 32 <= N; m += 16) {
        const float *a = fa + m, *b = fb + m;
        __m128 b0 = _mm_load_ps(b), b1 = _mm_load_ps(b + 4), b2 = _mm_load_ps(b + 8), b3 = _mm_load_ps(b + 12);
        for (int r = 0; r < 4; r++) {
            __m128 row = _mm_load_ps(a + 4 * r);
            __m128 x = _mm_shuffle_ps(row, row, 0x00), y = _mm_shuffle_ps(row, row, 0x55), z = _mm_shuffle_ps(row, row, 0xAA), w = _mm_shuffle_ps(row, row, 0xFF);
            _mm_store_ps(fc + m + 4 * r, _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, b0), _mm_mul_ps(y, b1)), _mm_add_ps(_mm_mul_ps(z, b2), _mm_mul_ps(w, b3))));
        }
    }
    return N / 16;
}
// Cross products of xyz_ vectors: two shuffles a side.
static uint64_t cross(void) {
    for (int i = 0; i < N; i += 4) {
        __m128 a = _mm_load_ps(fa + i), b = _mm_load_ps(fb + i);
        __m128 a1 = _mm_shuffle_ps(a, a, 0xC9), b1 = _mm_shuffle_ps(b, b, 0xD2), a2 = _mm_shuffle_ps(a, a, 0xD2), b2 = _mm_shuffle_ps(b, b, 0xC9);
        _mm_store_ps(fc + i, _mm_sub_ps(_mm_mul_ps(a1, b1), _mm_mul_ps(a2, b2)));
    }
    return N / 4;
}
// Source-over blend of premultiplied ARGB, two pixels at a time: alpha spread by pshuflw and pshufhw.
static uint64_t blend(void) {
    const __m128i zero = _mm_setzero_si128(), full = _mm_set1_epi16(255);
    for (int i = 0; i < N; i += 2) {
        __m128i s = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(ia + i)), zero), d = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(ib + i)), zero);
        __m128i al = _mm_shufflehi_epi16(_mm_shufflelo_epi16(s, 0xFF), 0xFF);
        __m128i r = _mm_add_epi16(s, _mm_srli_epi16(_mm_mullo_epi16(d, _mm_sub_epi16(full, al)), 8));
        _mm_storel_epi64((__m128i *)(ic + i), _mm_packus_epi16(r, r));
    }
    return N / 2;
}
// 32-bit lane multiply before SSE4.1: pmuludq on even and odd lanes, pshufd to line them up.
static uint64_t mul32(void) {
    for (int i = 0; i < N; i += 4) {
        __m128i a = _mm_load_si128((const __m128i *)(ia + i)), b = _mm_load_si128((const __m128i *)(ib + i));
        __m128i even = _mm_mul_epu32(a, b), odd = _mm_mul_epu32(_mm_shuffle_epi32(a, 0xF5), _mm_shuffle_epi32(b, 0xF5));
        _mm_store_si128((__m128i *)(ic + i), _mm_unpacklo_epi32(_mm_shuffle_epi32(even, 0x88), _mm_shuffle_epi32(odd, 0x88)));
    }
    return N / 4;
}
// A histogram of floats: one scalar conversion to an index per item, as any lookup by a float does.
static uint64_t histogram(void) {
    for (int i = 0; i < N; i++)
        hist[(int)(fa[i] * 23.0f) & 255]++;
    return N;
}
// Doubles rounded to the nearest integer and summed.
static uint64_t round_sum(void) {
    long sum = 0;
    for (int i = 0; i < N; i++)
        sum += _mm_cvtsd_si64(_mm_load_sd(da + i));
    hist[0] += (uint32_t)sum;
    return N;
}
static uint64_t checksum(void) {
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < N; i++) h = (h ^ ((const uint32_t *)fc)[i] ^ ic[i]) * 1099511628211ULL;
    for (int i = 0; i < 256; i++) h = (h ^ hist[i]) * 1099511628211ULL;
    return h;
}
static long now(void) {
    struct timeval t;
    gettimeofday(&t, 0);
    return t.tv_sec * 1000000L + t.tv_usec;
}
static const struct { uint64_t (*f)(void); const char *name; } table[] = {{mat4, "mat4"}, {cross, "cross"}, {blend, "blend"}, {mul32, "mul32"}, {histogram, "histogram"}, {round_sum, "round_sum"}};
int flat_main(unsigned long a0, unsigned long a1) {
    uint32_t x = 12345;
    for (int i = 0; i < N + 16; i++) {
        x = x * 1664525u + 1013904223u;
        fa[i] = (float)(x >> 8 & 0xffff) / 6553.6f;
        ia[i] = x;
        x = x * 1664525u + 1013904223u;
        fb[i] = (float)(x >> 8 & 0xffff) / 3276.8f - 10.0f;
        ib[i] = x;
        da[i] = (double)(int)(x >> 12) / 7.0 - 70000.0;
    }
    for (unsigned k = 0; k < sizeof table / sizeof table[0]; k++) {
        uint64_t items = table[k].f();
        long best = 1L << 60;
        int reps = 2000;
        for (int r = 0; r < 3; r++) {
            for (int i = 0; i < 256; i++) hist[i] = 0;
            long t0 = now();
            for (int i = 0; i < reps; i++) table[k].f();
            long us = now() - t0;
            if (us < best) best = us;
        }
        printf("%s %lu %016lx\n", table[k].name, (unsigned long)best * 1000000UL / ((unsigned long)reps * items), checksum());
    }
    return 0;
}
"""

os.makedirs(out, exist_ok=True)
open(os.path.join(out, "simd.c"), "w").write(SOURCE)
flags = "-target x86_64-apple-macos10.9 -march=x86-64 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format".split()
subprocess.run(["clang", *flags, "-I" + os.path.join(here, "x86"), "-c", os.path.join(out, "simd.c"), "-o", os.path.join(out, "simd.o")], check=True)
subprocess.run(["ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000", "-segaddr", "__DATA",
                "0x100010000000", "-o", os.path.join(out, "simd"), os.path.join(out, "simd.o"), os.path.join(images, "flatlibc.o")], check=True)
image = os.path.join(out, "simd")
columns = [("rosetta", ["arch", "-x86_64", os.path.join(images, "flatrun"), image])] + [(os.path.basename(e), [e, image]) for e in engines]
results, sums = {}, {}
for name, cmd in columns:
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    for line in r.stdout.splitlines():
        k, ps, h = line.split()
        results.setdefault(k, {})[name] = int(ps) / 1000.0
        sums.setdefault(k, set()).add(h)
    if r.returncode:
        print(name, "failed:", (r.stderr.strip().splitlines() or [""])[-1])
names = [n for n, _ in columns]
print("| kernel, ns per item | " + " | ".join(names) + " | " + " | ".join(n + "/rosetta" for n in names[1:]) + " | checksums |")
print("|---|" + "---|" * (2 * len(names)))
for k, row in results.items():
    cells = ["%.2f" % row.get(n, float("nan")) for n in names]
    ratios = ["%.2f" % (row[n] / row["rosetta"]) if n in row and row.get("rosetta") else "" for n in names[1:]]
    print("| " + k + " | " + " | ".join(cells) + " | " + " | ".join(ratios) + " | " + ("agree" if len(sums[k]) == 1 else "DIFFER") + " |")
sys.exit(any(len(v) != 1 for v in sums.values()))
