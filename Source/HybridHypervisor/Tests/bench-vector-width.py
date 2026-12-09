#!/usr/bin/env python3
"""The same plain C loops compiled for SSE2 and for Haswell, each under the engine and under Rosetta: ns per item, best of two runs.
Says what 256-bit code costs here against 128-bit code doing the same work, which a guest's CPU model decides. Needs build.sh to have run."""
import os
import subprocess

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "bench-vector-width")
engine = os.path.join(here, "..", ".build", "release", "engine-run")

SOURCE = r"""// Plain C loops, compiled twice: baseline SSE2 and -march=haswell. Same source, so the only difference is the vector width the compiler picks.
#include "flatlibc.h"
#define N 8192UL
float fa[N] __attribute__((aligned(32))), fb[N] __attribute__((aligned(32))), fc[N] __attribute__((aligned(32)));
unsigned char ba[N * 4] __attribute__((aligned(32))), bb[N * 4] __attribute__((aligned(32))), bc[N * 4] __attribute__((aligned(32)));
int ia[N] __attribute__((aligned(32))), ib[N] __attribute__((aligned(32)));
__attribute__((noinline)) static void saxpy(float k) { for (int i = 0; i < N; i++) fc[i] = fa[i] * k + fb[i]; }
__attribute__((noinline)) static float dot(void) { float s0 = 0, s1 = 0, s2 = 0, s3 = 0; for (int i = 0; i < N; i += 4) { s0 += fa[i] * fb[i]; s1 += fa[i+1] * fb[i+1]; s2 += fa[i+2] * fb[i+2]; s3 += fa[i+3] * fb[i+3]; } return s0 + s1 + s2 + s3; }
__attribute__((noinline)) static void copy(void) { for (int i = 0; i < N * 4; i++) bc[i] = ba[i]; }
__attribute__((noinline)) static void avg8(void) { for (int i = 0; i < N * 4; i++) bc[i] = (unsigned char)((ba[i] + bb[i] + 1) >> 1); }
__attribute__((noinline)) static int sum32(void) { int s = 0; for (int i = 0; i < N; i++) s += ia[i] * 3 + ib[i]; return s; }
__attribute__((noinline)) static void clampf(void) { for (int i = 0; i < N; i++) { float v = fa[i] - fb[i]; fc[i] = v < 0 ? 0 : v > 1 ? 1 : v; } }
static long now(void) { struct timeval t; gettimeofday(&t, 0); return t.tv_sec * 1000000L + t.tv_usec; }
unsigned long sink;
#define RUN(name, call, items) { long best = 1L << 60; for (int r = 0; r < 3; r++) { long t0 = now(); for (int i = 0; i < 4000; i++) { call; } long us = now() - t0; if (us < best) best = us; } printf("%s %lu\n", name, (unsigned long)best * 1000000UL / (4000UL * (unsigned long)(items))); }
int flat_main(unsigned long a0, unsigned long a1) {
    unsigned x = 99;
    for (int i = 0; i < N; i++) { x = x * 1664525u + 1013904223u; fa[i] = (float)(x >> 16) / 65536.0f; x = x * 1664525u + 1013904223u; fb[i] = (float)(x >> 16) / 131072.0f; ia[i] = (int)x; ib[i] = (int)(x >> 3); }
    for (int i = 0; i < N * 4; i++) { ba[i] = (unsigned char)(i * 7); bb[i] = (unsigned char)(i * 13 + 5); }
    RUN("saxpy", saxpy(1.5f), N)
    RUN("dot", sink += (unsigned long)dot(), N)
    RUN("copy", copy(), N * 4)
    RUN("avg8", avg8(), N * 4)
    RUN("sum32", sink += (unsigned long)sum32(), N)
    RUN("clampf", clampf(), N)
    return 0;
}
"""

os.makedirs(out, exist_ok=True)
open(os.path.join(out, "k.c"), "w").write(SOURCE)
flags = "-target x86_64-apple-macos10.9 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format -Wno-sign-compare".split()
for name, march in (("sse2", "x86-64"), ("haswell", "haswell")):
    obj, image = os.path.join(out, "k_" + name + ".o"), os.path.join(out, "k_" + name)
    subprocess.run(["clang", *flags, "-march=" + march, "-I" + os.path.join(here, "x86"), "-c", os.path.join(out, "k.c"), "-o", obj], check=True)
    subprocess.run(["ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000", "-segaddr",
                    "__DATA", "0x100010000000", "-o", image, obj, os.path.join(images, "flatlibc.o")], check=True)
cols = [("sse2", "engine"), ("sse2", "rosetta"), ("haswell", "engine"), ("haswell", "rosetta")]
res = {}
for v, r in cols:
    image = os.path.join(out, "k_" + v)
    cmd = [engine, image] if r == "engine" else ["arch", "-x86_64", os.path.join(images, "flatrun"), image]
    best = {}
    for _ in range(2):
        for line in subprocess.run(cmd, capture_output=True, text=True, timeout=120).stdout.splitlines():
            k, ps = line.split()
            best[k] = min(best.get(k, 1e18), int(ps) / 1000)
    for k, x in best.items():
        res.setdefault(k, {})[(v, r)] = x
print("| loop, ns per item | " + " | ".join(v + ", " + r for v, r in cols) + " | haswell / sse2 on the engine |")
print("|---|" + "---|" * (len(cols) + 1))
for k, row in res.items():
    print("| " + k + " | " + " | ".join("%.3f" % row.get(c, float("nan")) for c in cols) + " | %.2f |" % (row[("haswell", "engine")] / row[("sse2", "engine")]))
