#!/usr/bin/env python3
"""rcpps, rsqrtps, rcpss and rsqrtss under the engine against the model in include/recip.h, which Tests/recip-tables.py proves against Rosetta.
The fuzz holds the same instructions to Rosetta itself on a few hundred inputs; this covers the input space: every 37th group of four values by
default, which reaches every table entry and exponent many times, and all 2^32 with `all` (20 seconds).
Also the scalar forms' other lanes, a memory operand, and MXCSR's status bits, which no input may set or clear. Needs build.sh to have run."""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
cengine = os.path.join(here, "..", "Sources", "CEngine")
out = os.path.join(here, "..", ".build", "test-recip")
engine = os.path.join(here, "..", ".build", "release", "engine-run")

SOURCE = r"""
#include "flatlibc.h"
#include "recip.h"
#include <emmintrin.h>

static unsigned long bad[5];
static uint32_t first[5];
static void check(int which, uint32_t got, uint32_t want, uint32_t input) {
    if (got != want && !bad[which]++)
        first[which] = input;
}
// a0: one group of four consecutive inputs in every a0 is tried.
int flat_main(unsigned long a0, unsigned long a1) {
    static const char *names[5] = {"rcpps", "rsqrtps", "rcpss", "rsqrtss", "rcpps from memory"};
    static __m128 mem;
    unsigned long step = 4 * (a0 ? a0 : 1), groups = 0;
    _mm_setcsr(0x1f80);
    for (unsigned long x = 0; x < (1UL << 32); x += step, groups++) {
        __m128 v = _mm_castsi128_ps(_mm_setr_epi32((int)x, (int)x + 1, (int)x + 2, (int)x + 3));
        uint32_t got[2][4];
        _mm_storeu_ps((float *)got[0], _mm_rcp_ps(v));
        _mm_storeu_ps((float *)got[1], _mm_rsqrt_ps(v));
        for (uint32_t k = 0; k < 4; k++) {
            check(0, got[0][k], recip_rcp((uint32_t)x + k), (uint32_t)x + k);
            check(1, got[1][k], recip_rsqrt((uint32_t)x + k), (uint32_t)x + k);
        }
        if (groups % 16 == 0) { // the scalar forms keep the destination's other lanes; a memory operand is the same instruction
            __m128 keep = _mm_castsi128_ps(_mm_setr_epi32(0x11111111, 0x7fc12345, (int)0x80000000, (int)(x * 2654435761u))), r = keep, q = keep, m;
            uint32_t s[2][4], want[4];
            __asm__("rcpss %1, %0" : "+x"(r) : "x"(v));
            __asm__("rsqrtss %1, %0" : "+x"(q) : "x"(v));
            _mm_storeu_ps((float *)s[0], r);
            _mm_storeu_ps((float *)s[1], q);
            _mm_storeu_ps((float *)want, keep);
            for (int op = 0; op < 2; op++) {
                check(2 + op, s[op][0], op ? recip_rsqrt((uint32_t)x) : recip_rcp((uint32_t)x), (uint32_t)x);
                for (int k = 1; k < 4; k++)
                    check(2 + op, s[op][k], want[k], (uint32_t)x);
            }
            mem = v;
            __asm__("rcpps %1, %0" : "=x"(m) : "m"(mem));
            _mm_storeu_ps((float *)s[0], m);
            for (uint32_t k = 0; k < 4; k++)
                check(4, s[0][k], recip_rcp((uint32_t)x + k), (uint32_t)x + k);
        }
    }
    unsigned clear = _mm_getcsr();
    _mm_setcsr(0x1fbf);
    __m128 z = _mm_setr_ps(0.0f, -1.0f, 3e38f, 1e-40f);
    z = _mm_rsqrt_ps(_mm_rcp_ps(z));
    unsigned set = _mm_getcsr();
    _mm_setcsr(0x1f80);
    int failed = clear != 0x1f80 || set != 0x1fbf;
    for (int i = 0; i < 5; i++) {
        printf("%s: %lu differ from the model", names[i], bad[i]);
        if (bad[i])
            printf(", first at input %08x", first[i]);
        printf("\n");
        failed |= bad[i] != 0;
    }
    printf("%lu groups of four inputs; MXCSR after them %04x, and %04x after starting with every status bit set\n", groups, clear, set);
    printf(failed ? "FAIL\n" : "pass the reciprocal instructions are the model\n");
    return 0;
}
"""

os.makedirs(out, exist_ok=True)
open(os.path.join(out, "recip.c"), "w").write(SOURCE)
flags = "-target x86_64-apple-macos10.9 -march=x86-64 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format".split()
flags += ["-I" + os.path.join(here, "x86"), "-I" + os.path.join(cengine, "include")]
subprocess.run(["clang", *flags, "-c", os.path.join(out, "recip.c"), "-o", os.path.join(out, "recip.o")], check=True)
subprocess.run(["clang", *flags, "-c", os.path.join(cengine, "recip_tables.c"), "-o", os.path.join(out, "tables.o")], check=True)
subprocess.run(["ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000", "-segaddr", "__DATA",
                "0x100010000000", "-o", os.path.join(out, "recip"), os.path.join(out, "recip.o"), os.path.join(out, "tables.o"), os.path.join(images, "flatlibc.o")], check=True)
every = "1" if sys.argv[1:] == ["all"] else "37"
# Twice: as this host runs them, which with FEAT_AFP is frecpe and frsqrte, and from the tables, as a host without it does.
for tables in ("0", "1"):
    print("from the tables:" if tables == "1" else "as this host runs them:")
    r = subprocess.run([engine, os.path.join(out, "recip"), every], capture_output=True, text=True, env={**os.environ, "ENGINE_ALARM": "900", "ENGINE_RECIP_TABLES": tables})
    print(r.stdout, end="")
    if "pass the reciprocal instructions are the model" not in r.stdout:
        print((r.stderr.strip().splitlines() or ["FAIL"])[-1])
        sys.exit(1)
