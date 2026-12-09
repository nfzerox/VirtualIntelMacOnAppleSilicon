#!/usr/bin/env python3
"""The upper halves of ymm0-15 come through everything that is not AVX: the engine against Rosetta.
The upper halves of ymm0-7 live in v16-v23, which nothing else may use. Each other emitter that works inline is run here with all sixteen
registers loaded (x87, fxsave and fxrstor, string runs short and long, the shuffles, reciprocals, conversions, MXCSR, rcl and rcr, popf, MMX,
AES, string compares), and then all sixteen are printed whole. Needs build.sh to have run. Exit 0 when the two transcripts match."""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "ymm-survives")
engine = os.path.join(here, "..", ".build", "release", "engine-run")

BODY = """
    fldl 0x100(%r15)
    fstps 0x200(%r15)
    fildl 0x180(%r15)
    fistpl 0x204(%r15)
    fildq 0x188(%r15)
    fistpq 0x220(%r15)
    fld1
    fldz
    fxch %st(1)
    fucomi %st(1),%st
    fchs
    fabs
    fld %st(1)
    fstp %st(1)
    fstp %st(0)
    fstp %st(0)
    fnstcw 0x208(%r15)
    fldcw 0x208(%r15)
    fldl 0x100(%r15)
    fisttpl 0x20c(%r15)
    fldl 0x100(%r15)
    faddl 0x100(%r15)
    fstpl 0x228(%r15)
    fxsave64 0x400(%r15)
    fxrstor64 0x400(%r15)
    leaq 0x800(%r15),%rsi
    leaq 0xa00(%r15),%rdi
    movl $16,%ecx
    rep movsb
    movl $300,%ecx
    rep movsb
    movl $8,%ecx
    rep movsq
    leaq 0xc00(%r15),%rdi
    movl $40,%ecx
    movl $0x5a,%eax
    rep stosb
    movl $2048,%ecx
    rep stosb
    pshufd $0x1b,%xmm1,%xmm2
    pshuflw $0x27,%xmm3,%xmm4
    pshufhw $0x93,%xmm4,%xmm4
    shufps $0x93,%xmm5,%xmm6
    rcpps %xmm1,%xmm7
    rsqrtps %xmm9,%xmm10
    rcpss %xmm2,%xmm11
    rsqrtss %xmm3,%xmm13
    cvttsd2si %xmm1,%rax
    cvtsd2si %xmm9,%rdx
    movaps (%r15),%xmm12
    addps 0x10(%r15),%xmm12
    mulps 0x20(%r15),%xmm12
    pcmpistri $0x0c,%xmm5,%xmm4
    popcntq %rax,%rbx
    pmovmskb %xmm4,%eax
    movmskps %xmm6,%edx
    aesenc %xmm5,%xmm14
    pclmulqdq $0x11,%xmm5,%xmm15
    stmxcsr 0x210(%r15)
    ldmxcsr 0x210(%r15)
    movl $3,%ecx
    rclq $3,%rax
    rcrq %cl,%rbx
    rcll $1,%eax
    pushfq
    popfq
    shldq $7,%rbx,%rax
    movq 0x40(%r15),%mm0
    paddw %mm0,%mm0
    pshufw $0x1b,%mm0,%mm1
    movq %mm1,0x218(%r15)
    emms
    xorl %eax,%eax
    cpuid
    rdtscp
"""


def generate():
    s = [".text", ".globl _ys_run", "_ys_run:", "    pushq %rbx", "    pushq %r15", "    leaq _ys_buf(%rip),%r15"]
    s += ["    vmovdqu 0x%x(%%r15),%%ymm%d" % (0x1000 + 32 * i, i) for i in range(16)]
    s += [l for l in BODY.split("\n") if l.strip()]
    s += ["    vmovdqu %%ymm%d,0x%x(%%r15)" % (i, 0x1400 + 32 * i) for i in range(16)]
    s += ["    vzeroupper", "    popq %r15", "    popq %rbx", "    ret"]
    c = r"""#include "flatlibc.h"
void ys_run(void);
unsigned char ys_buf[8192] __attribute__((aligned(64)));
int flat_main(unsigned long a0, unsigned long a1) {
    for (int i = 0; i < 8192; i++) ys_buf[i] = (unsigned char)(i * 29 + 7);
    for (int i = 0; i < 16; i++) ((float *)ys_buf)[i] = 1.0f + i * 0.375f;
    *(double *)(ys_buf + 0x100) = 2.75;
    *(int *)(ys_buf + 0x180) = 12345;
    *(long *)(ys_buf + 0x188) = -9876543210L;
    for (int i = 0; i < 16 * 8; i++) ((float *)(ys_buf + 0x1000))[i] = 0.5f + i * 1.25f;
    ys_run();
    for (int i = 0; i < 16; i++) {
        const uint64_t *p = (const uint64_t *)(ys_buf + 0x1400 + 32 * i);
        printf("ymm%d %016lx%016lx %016lx%016lx\n", i, p[3], p[2], p[1], p[0]);
    }
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0x200; i < 0x230; i++) h = (h ^ ys_buf[i]) * 1099511628211ULL;
    for (int i = 0xa00; i < 0x1000; i++) h = (h ^ ys_buf[i]) * 1099511628211ULL;
    printf("memory %016lx\n", h);
    return 0;
}
"""
    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, "ys.s"), "w").write("\n".join(s) + "\n")
    open(os.path.join(out, "ys.c"), "w").write(c)


generate()
flags = "-target x86_64-apple-macos10.9 -march=x86-64 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format".split()
run = lambda *a: subprocess.run(a, check=True)
run("clang", *flags, "-I" + os.path.join(here, "x86"), "-c", os.path.join(out, "ys.c"), "-o", os.path.join(out, "ys.o"))
run("clang", "-target", "x86_64-apple-macos10.9", "-c", os.path.join(out, "ys.s"), "-o", os.path.join(out, "ys_s.o"))
run("ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000", "-segaddr", "__DATA",
    "0x100010000000", "-o", os.path.join(out, "ys"), os.path.join(out, "ys.o"), os.path.join(out, "ys_s.o"), os.path.join(images, "flatlibc.o"))
image = os.path.join(out, "ys")
ours = subprocess.run([engine, image], capture_output=True, text=True, timeout=60)
theirs = subprocess.run(["arch", "-x86_64", os.path.join(images, "flatrun"), image], capture_output=True, text=True, timeout=60)
a, b = ours.stdout.splitlines(), theirs.stdout.splitlines()
bad = [(x, y) for x, y in zip(a, b) if x != y]
print(f"engine {len(a)} lines, rosetta {len(b)}, differing {len(bad)}")
for x, y in bad[:17]:
    print("  engine ", x, "\n  rosetta", y)
if ours.returncode or len(a) != 17 or len(b) != 17 or bad:
    print((ours.stderr.strip().splitlines() or [""])[-1])
    sys.exit(1)
print("pass ymm upper halves through every other inline path")
