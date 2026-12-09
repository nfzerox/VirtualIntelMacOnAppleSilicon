#!/usr/bin/env python3
"""x87 fadd, fsub, fsubr and fmul at the control word Mac OS X runs (0x037F: 64-bit precision, round to nearest), the engine
against Rosetta, whose x87 matches the monitor. emit_x87.c computes these in translated code for normal operands; the fuzz
picks control words and operands at random and seldom lands on what can go wrong there: exponent gaps around 63 and 64,
ties, carries out of the significand, cancellation, and exponents at the edge of what the fast path takes.
Every register, memory and pop form, with the 80-bit result and the status word compared case by case.
Usage: test-x87-arith.py [cases per form] [form to print case by case]. Needs build.sh to have run. Exit 0 when all match."""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "x87-arith")
engine = os.path.join(here, "..", ".build", "release", "engine-run")
cases = int(sys.argv[1]) if len(sys.argv) > 1 else 200000

# Each form starts with b then a pushed (ST0 = a, ST1 = b; m holds b as a double or float). The status word is read right after
# the instruction, as fxch and fld reset C1 (and Rosetta's fld doesn't), and the third entry brings the result to ST0.
FORMS = [
    ("fadd st(1),st", "fadd %st(1),%st"), ("fmul st(1),st", "fmul %st(1),%st"),
    ("fsub st(1),st", "fsub %st(1),%st"), ("fsubr st(1),st", "fsubr %st(1),%st"),
    ("fadd st,st(1)", "fadd %st,%st(1)", "fxch"), ("fmul st,st(1)", "fmul %st,%st(1)", "fxch"),
    ("fsub st,st(1)", "fsub %st,%st(1)", "fxch"), ("fsubr st,st(1)", "fsubr %st,%st(1)", "fxch"),
    ("faddp", "faddp %st,%st(1)", "fld %st(0)"), ("fmulp", "fmulp %st,%st(1)", "fld %st(0)"),
    ("fsubp", "fsubp %st,%st(1)", "fld %st(0)"), ("fsubrp", "fsubrp %st,%st(1)", "fld %st(0)"),
    ("faddl m64", "faddl (%rsi)"), ("fmull m64", "fmull (%rsi)"), ("fsubl m64", "fsubl (%rsi)"), ("fsubrl m64", "fsubrl (%rsi)"),
    ("fadds m32", "fadds 8(%rsi)"), ("fmuls m32", "fmuls 8(%rsi)"), ("fsubs m32", "fsubs 8(%rsi)"), ("fsubrs m32", "fsubrs 8(%rsi)"),
]

asm = [".text"]
for i, (_, body, *after) in enumerate(FORMS):
    # rdi: a and b as 80-bit values, 16 bytes apart; rsi: b as a double, then as a float; rdx: 16 bytes for the result and status.
    asm += [f".globl _xa_{i}", f"_xa_{i}:", " fninit", " fldt 16(%rdi)", " fldt (%rdi)", " " + body, " fnstsw 10(%rdx)"] + [" " + x for x in after] + [" fstpt (%rdx)",
            " fninit", " ret"]
C = r'''
#include "flatlibc.h"
typedef void (*fn)(const void *, const void *, void *);
%s
static const fn forms[] = {%s};
static const char *names[] = {%s};
static uint64_t s = 0x9E3779B97F4A7C15ULL;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static uint64_t significand(void) {
    static const uint64_t special[] = {~0ULL, 1ULL << 63, (1ULL << 63) | 1, (1ULL << 63) | (1ULL << 62), 0xC000000000000000ULL, 0x8000000000000800ULL,
                                       0xFFFFFFFFFFFFF800ULL, 0x8000000100000000ULL, 0xAAAAAAAAAAAAAAABULL};
    uint64_t r = rnd();
    switch (r & 7) {
    case 0: case 1: return special[(r >> 8) %% 9];
    case 2: return (rnd() | 1ULL << 63) & ~0xFFFULL; // a double's worth
    case 3: return (1ULL << 63) | 1ULL << (rnd() %% 63); // one low bit: ties and exact halves
    default: return rnd() | 1ULL << 63;
    }
}
static uint16_t exponent(uint16_t near) {
    uint64_t r = rnd();
    switch (r & 15) {
    case 0: return (uint16_t)(16383 - 8000 + (r >> 8) %% 5 - 2); // the fast path's edges
    case 1: return (uint16_t)(16383 + 8000 + (r >> 8) %% 5 - 2);
    case 2: return (uint16_t)(near + 62 + (r >> 8) %% 5); // gaps of 62 to 66
    case 3: return (uint16_t)(near - 62 - (r >> 8) %% 5);
    case 4: return near; // equal: cancellation
    case 5: return (uint16_t)(near + (r >> 8) %% 3 - 1);
    default: return (uint16_t)(16383 + (int)((r >> 8) %% 160) - 80);
    }
}
int flat_main(unsigned long a0, unsigned long a1) {
    uint64_t ab[4] __attribute__((aligned(16)));
    uint64_t mem[2], res[2];
    for (unsigned f = 0; f < sizeof forms / sizeof forms[0]; f++) {
        uint64_t h = 1469598103934665603ULL;
        s = 0x9E3779B97F4A7C15ULL ^ (f + 1) * 0x100000001B3ULL;
        for (unsigned long k = 0; k < a0; k++) {
            uint16_t ea = (uint16_t)(16383 + (int)(rnd() %% 160) - 80);
            ab[0] = significand(); ab[1] = ea | (rnd() & 1) << 15;
            if (f >= 12) { // a double or float b: build it, then its 80-bit value is what the instruction sees
                double d;
                uint64_t bits = (rnd() & 0x800FFFFFFFFFFFFFULL) | (uint64_t)((int)(ea - 16383) + 1023 + (int)(rnd() %% 140) - 70) << 52;
                if ((rnd() & 3) == 0) bits = (bits & 0x800FFFFFFFFFFFFFULL) | (uint64_t)((int)(ea - 16383) + 1023) << 52;
                __builtin_memcpy(&d, &bits, 8);
                float fl = (float)d;
                mem[0] = bits; __builtin_memcpy(&mem[1], &fl, 4);
                ab[2] = 0; ab[3] = 0;
            } else {
                ab[2] = significand(); ab[3] = exponent(ea) | (rnd() & 1) << 15;
            }
            forms[f](ab, mem, res);
            h = (h ^ res[0]) * 1099511628211ULL;
            h = (h ^ (res[1] & 0xFFFF)) * 1099511628211ULL;
            h = (h ^ (res[1] >> 16 & 0xFFFF & ~0x3800)) * 1099511628211ULL; // the status word without TOP
            if (a1 == f + 1)
                printf("%%lu a %%04lx:%%016lx b %%04lx:%%016lx m %%016lx r %%04lx:%%016lx sw %%04lx\n", k, ab[1], ab[0], ab[3], ab[2], mem[0], res[1] & 0xFFFF, res[0], res[1] >> 16 & 0xFFFF);
        }
        printf("%%s %%016lx\n", names[f], h);
    }
    return 0;
}
''' % ("\n".join(f"void xa_{i}(const void *, const void *, void *);" for i in range(len(FORMS))),
       ", ".join(f"xa_{i}" for i in range(len(FORMS))), ", ".join(f'"{f[0]}"' for f in FORMS))

os.makedirs(out, exist_ok=True)
open(os.path.join(out, "xa.s"), "w").write("\n".join(asm) + "\n")
open(os.path.join(out, "xa.c"), "w").write(C)
flags = "-target x86_64-apple-macos10.9 -march=x86-64 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format".split()
run = lambda *a: subprocess.run(a, check=True)
run("clang", *flags, "-I" + os.path.join(here, "x86"), "-c", os.path.join(out, "xa.c"), "-o", os.path.join(out, "xa.o"))
run("clang", "-target", "x86_64-apple-macos10.9", "-c", os.path.join(out, "xa.s"), "-o", os.path.join(out, "xa_s.o"))
run("ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000", "-segaddr", "__DATA",
    "0x100010000000", "-o", os.path.join(out, "xa"), os.path.join(out, "xa.o"), os.path.join(out, "xa_s.o"), os.path.join(images, "flatlibc.o"))
image = os.path.join(out, "xa")
show = sys.argv[2:3]
args = [str(cases)] + ([str([f[0] for f in FORMS].index(show[0]) + 1)] if show else [])
ours = subprocess.run([engine, image] + args, capture_output=True, text=True, timeout=600, env={**os.environ, "ENGINE_ALARM": "590"})
theirs = subprocess.run(["arch", "-x86_64", os.path.join(images, "flatrun"), image] + args, capture_output=True, text=True, timeout=600)
a, b = ours.stdout.splitlines(), theirs.stdout.splitlines()
if show:
    bad = [(x, y) for x, y in zip(a, b) if x != y]
    for x, y in bad[:8]:
        print("engine ", x, "\nrosetta", y)
    sys.exit(bool(bad))
bad = [(x, y) for x, y in zip(a, b) if x != y]
print(f"{len(FORMS)} forms, {cases} cases each: engine {len(a)} lines, rosetta {len(b)}, differing {len(bad)}")
for x, y in bad:
    print("  engine ", x, "\n  rosetta", y)
if ours.returncode or len(a) != len(FORMS) or len(b) != len(FORMS) or bad:
    print((ours.stderr.strip().splitlines() or [""])[-1])
    sys.exit(1)
print("pass x87 add, subtract and multiply at 64-bit precision, every form")
