#!/usr/bin/env python3
"""rcl and rcr at every count, and popfq with every arithmetic flag and DF: the engine against Rosetta.
The fuzz takes counts 0, 1, 3, the width less one and a few in CL, and compares no flag at other CL counts; its popfq never sets DF and its
state loads are the only values that take the path emitted in place. Here: 32- and 64-bit rcl and rcr by each immediate and each CL value,
register and memory, with CF in and out and the flags that must stay; and popfq followed by a string store that shows the direction.
OF is compared at a count of 1 only, as it is undefined elsewhere. Usage: test-rcl-popf.py [engine-run [all]]; `all` prints every flag
unmasked, to compare two engine builds rather than Rosetta. Needs build.sh to have run. Exit 0 when every line matches."""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "rcl-popf")
engine = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "..", ".build", "release", "engine-run")

sites = []  # name, bits, immediate count or -1 for CL
asm = [".text"]
for op in ("rcl", "rcr"):
    for s, bits, reg in (("l", 32, "%eax"), ("q", 64, "%rax")):
        for mem in (False, True):
            for count in list(range(bits)) + [-1]:
                name = f"{op}{s}_{'m' if mem else 'r'}_{'cl' if count < 0 else count}"
                dst = "_rp_mem(%rip)" if mem else reg
                sites.append((name, bits, count))
                # rdi value, rsi flags, rdx count. Returns the result in rax and the flags after in rdx.
                asm += [f".globl _{name}", f"_{name}:", "    movq %rdx,%rcx", "    movq %rdi,%rax", "    movq %rdi,_rp_mem(%rip)", "    pushq %rsi", "    popfq",
                        f"    {op}{s} {'%cl' if count < 0 else '$%d' % count},{dst}", "    pushfq", "    popq %rdx"]
                if mem:
                    asm.append("    movq _rp_mem(%rip),%rax")
                asm.append("    ret")
# rdi: the value to pop. Returns the flags read back in rax, and in rdx how far a stosq moved rdi.
asm += [".globl _rp_popf", "_rp_popf:", "    pushq %rdi", "    popfq", "    leaq _rp_mem+64(%rip),%rdi", "    movq %rdi,%rdx", "    stosq", "    pushfq", "    popq %rax",
        "    cld", "    subq %rdx,%rdi", "    movq %rdi,%rdx", "    ret", ".data", ".globl _rp_mem", ".p2align 4", "_rp_mem: .space 128"]

c = ['#include "flatlibc.h"', "typedef struct { uint64_t a, d; } Pair;", "Pair rp_popf(uint64_t);"]
c += [f"Pair {name}(uint64_t, uint64_t, uint64_t);" for name, _, _ in sites]
c.append("static const struct { Pair (*f)(uint64_t, uint64_t, uint64_t); const char *name; int bits, count; } table[] = {")
c += [f'    {{{name}, "{name}", {bits}, {count}}},' for name, bits, count in sites]
c.append("};")
c.append(r"""
static const uint64_t values[] = {0, 1, 0x8000000000000000ULL, 0x80000000ULL, 0xFFFFFFFFFFFFFFFFULL, 0x0123456789ABCDEFULL, 0xC000000140000003ULL, 0x7FFFFFFF7FFFFFFEULL};
static const uint64_t flags[] = {0x202, 0x203, 0xAD7, 0xAD6, 0x243, 0xA82}; // CF clear and set, alone and among the flags a rotate keeps
static uint64_t h;
static void mix(uint64_t v) {
    h ^= v;
    h *= 0x100000001b3ULL;
    h ^= h >> 29;
}
static void one(unsigned i, uint64_t count, int all) {
    unsigned masked = (unsigned)(table[i].count >= 0 ? table[i].count : count) & (table[i].bits - 1);
    uint64_t keep = all ? ~0ULL : masked <= 1 ? 0x8D5 : 0x0D5; // nothing changes at 0, and OF is defined at 1
    h = 0xcbf29ce484222325ULL;
    for (unsigned v = 0; v < sizeof values / sizeof values[0]; v++)
        for (unsigned f = 0; f < sizeof flags / sizeof flags[0]; f++) {
            Pair r = table[i].f(values[v], flags[f], count);
            mix(r.a);
            mix(r.d & keep);
        }
}
// a0 nonzero: every flag bit as it comes back.
int flat_main(unsigned long a0, unsigned long a1) {
    for (unsigned i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (table[i].count >= 0) {
            one(i, 0, (int)a0);
            printf("%s %016lx\n", table[i].name, h);
        } else
            for (uint64_t count = 0; count < 256; count += count < 70 ? 1 : 37) {
                one(i, count, (int)a0);
                printf("%s %lu %016lx\n", table[i].name, count, h);
            }
    }
    static const uint64_t other[] = {0x002, 0x003, 0x402, 0x8D7, 0x200, 0x201, 0x600, 0xAD5, 0x000, 0xCD5}; // IF clear, bit 1 clear: the monitor's
    for (unsigned n = 0; n < 128 + sizeof other / sizeof other[0]; n++) {
        uint64_t v = n >= 128 ? other[n - 128] : 0x202 | (n & 1) | (n & 2) << 1 | (n & 4) << 2 | (n & 8) << 3 | (n & 16) << 3 | (n & 32) << 6 | (n & 64) << 4;
        Pair r = rp_popf(v);
        printf("popfq %03lx %03lx %ld\n", v, r.a & (a0 ? ~0UL : 0xCD5UL), (long)r.d);
    }
    return 0;
}
""")
os.makedirs(out, exist_ok=True)
open(os.path.join(out, "rp.s"), "w").write("\n".join(asm) + "\n")
open(os.path.join(out, "rp.c"), "w").write("\n".join(c) + "\n")
flags = "-target x86_64-apple-macos10.9 -march=x86-64 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format".split()
run = lambda *a: subprocess.run(a, check=True)
run("clang", *flags, "-I" + os.path.join(here, "x86"), "-c", os.path.join(out, "rp.c"), "-o", os.path.join(out, "rp.o"))
run("clang", "-target", "x86_64-apple-macos10.9", "-c", os.path.join(out, "rp.s"), "-o", os.path.join(out, "rp_s.o"))
run("ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000", "-segaddr", "__DATA",
    "0x100010000000", "-o", os.path.join(out, "rp"), os.path.join(out, "rp.o"), os.path.join(out, "rp_s.o"), os.path.join(images, "flatlibc.o"))
image = os.path.join(out, "rp")
if len(sys.argv) > 2:
    sys.stdout.write(subprocess.run([engine, image, "1"], capture_output=True, text=True, timeout=120).stdout)
    sys.exit(0)
ours = subprocess.run([engine, image], capture_output=True, text=True, timeout=120)
theirs = subprocess.run(["arch", "-x86_64", os.path.join(images, "flatrun"), image], capture_output=True, text=True, timeout=120)
a, b = ours.stdout.splitlines(), theirs.stdout.splitlines()
bad = [(x, y) for x, y in zip(a, b) if x != y]
print(f"engine {len(a)} lines, rosetta {len(b)}, differing {len(bad)}")
for x, y in bad[:10]:
    print("  engine ", x, "\n  rosetta", y)
if ours.returncode or not a or len(a) != len(b) or bad:
    print((ours.stderr.strip().splitlines() or [""])[-1])
    sys.exit(1)
print("pass rcl and rcr at every count, popfq with every flag")
