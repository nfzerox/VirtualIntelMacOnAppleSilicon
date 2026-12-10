#!/usr/bin/env python3
"""Every immediate of pshufd, pshuflw, pshufhw and shufps, in place, into another register and from memory: the engine against Rosetta.
The fuzz takes a few immediates of each; shuffle32 and shuffle16 in emit_sse.c pick an instruction per immediate, so all 256 count.
Needs build.sh to have run. Exit 0 when every result matches."""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "shuffle-imm")
engine = os.path.join(here, "..", ".build", "release", "engine-run")

FORMS = [  # name, instruction with {i} the immediate. xmm1 and xmm2 are reloaded before each; the result is xmm2
    ("pshufd", "pshufd ${i},%xmm1,%xmm2"),
    ("pshufd_self", "pshufd ${i},%xmm2,%xmm2"),
    ("pshufd_mem", "pshufd ${i},(%r15),%xmm2"),
    ("pshuflw", "pshuflw ${i},%xmm1,%xmm2"),
    ("pshuflw_self", "pshuflw ${i},%xmm2,%xmm2"),
    ("pshuflw_mem", "pshuflw ${i},(%r15),%xmm2"),
    ("pshufhw", "pshufhw ${i},%xmm1,%xmm2"),
    ("pshufhw_self", "pshufhw ${i},%xmm2,%xmm2"),
    ("pshufhw_mem", "pshufhw ${i},(%r15),%xmm2"),
    ("shufps", "shufps ${i},%xmm1,%xmm2"),
    ("shufps_self", "shufps ${i},%xmm2,%xmm2"),
    ("shufps_mem", "shufps ${i},(%r15),%xmm2"),
]


def generate():
    s = [".text", ".globl _sh_run", "_sh_run:", "    pushq %r15", "    leaq _sh_in(%rip),%r15", "    leaq _sh_out(%rip),%rax"]
    for _, form in FORMS:
        for i in range(256):
            s += ["    movdqa (%r15),%xmm1", "    movdqa 16(%r15),%xmm2", "    " + form.format(i=i), "    movdqu %xmm2,(%rax)", "    addq $16,%rax"]
    s += ["    popq %r15", "    ret"]
    c = ['#include "flatlibc.h"', "void sh_run(void);",
         "unsigned char sh_in[32] __attribute__((aligned(16))), sh_out[%d];" % (len(FORMS) * 256 * 16),
         "static const char *names[] = {" + ", ".join('"%s"' % n for n, _ in FORMS) + "};",
         """int flat_main(unsigned long a0, unsigned long a1) {
    for (int i = 0; i < 32; i++) sh_in[i] = (unsigned char)(i * 37 + 11);
    sh_run();
    for (unsigned f = 0; f < sizeof names / sizeof names[0]; f++)
        for (int i = 0; i < 256; i++) {
            const uint64_t *p = (const uint64_t *)(sh_out + (f * 256 + i) * 16);
            printf("%s %02x %016lx%016lx\\n", names[f], i, p[1], p[0]);
        }
    return 0;
}"""]
    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, "shuffle.s"), "w").write("\n".join(s) + "\n")
    open(os.path.join(out, "shuffle.c"), "w").write("\n".join(c) + "\n")


def build():
    flags = "-target x86_64-apple-macos10.9 -march=x86-64 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format".split()
    run = lambda *a: subprocess.run(a, check=True)
    run("clang", *flags, "-I" + os.path.join(here, "x86"), "-c", os.path.join(out, "shuffle.c"), "-o", os.path.join(out, "shuffle.o"))
    run("clang", "-target", "x86_64-apple-macos10.9", "-c", os.path.join(out, "shuffle.s"), "-o", os.path.join(out, "shuffle_s.o"))
    run("ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000",
        "-segaddr", "__DATA", "0x100010000000", "-o", os.path.join(out, "shuffle"), os.path.join(out, "shuffle.o"), os.path.join(out, "shuffle_s.o"),
        os.path.join(images, "flatlibc.o"))


generate()
build()
image = os.path.join(out, "shuffle")
ours = subprocess.run([engine, image], capture_output=True, text=True, timeout=60)
theirs = subprocess.run(["arch", "-x86_64", os.path.join(images, "flatrun"), image], capture_output=True, text=True, timeout=60)
a, b = ours.stdout.splitlines(), theirs.stdout.splitlines()
want = len(FORMS) * 256
bad = [(x, y) for x, y in zip(a, b) if x != y]
print(f"engine {len(a)} results, rosetta {len(b)}, expected {want}, differing {len(bad)}")
for x, y in bad[:10]:
    print("  engine ", x, "\n  rosetta", y)
if ours.returncode or len(a) != want or len(b) != want or bad:
    print((ours.stderr.strip().splitlines() or [""])[-1])
    sys.exit(1)
print("pass every shuffle immediate")
