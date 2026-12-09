#!/usr/bin/env python3
"""Misaligned legacy SSE operands still take #GP once emit_sse.c leaves out the checks a block has already made.
Case 0 is aligned throughout and must return. Each other case has one operand that only a check of its own catches: a displacement 8 away,
a pointer moved between passes of a loop, a branch back into the middle of a block, and a base or index written by a vector instruction.
Rosetta is no reference here, so the expected rip of each fault is the operand named in the source. Needs build.sh to have run."""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "align-checks")
engine = os.path.join(here, "..", ".build", "release", "engine-run")

ASM = r""".text
.globl _al_case
// rdi: case number, rsi: a 64-byte-aligned buffer. Returns only if nothing faults.
_al_case:
    movq %rsi,%rax
    cmpq $0,%rdi
    je c0
    cmpq $1,%rdi
    je c1
    cmpq $2,%rdi
    je c2
    cmpq $3,%rdi
    je c3
    cmpq $4,%rdi
    je c4
    cmpq $5,%rdi
    je c5
    cmpq $6,%rdi
    je c6
    ret
c0: // control: everything aligned, the second and third checks are the ones left out
    movaps (%rax),%xmm0
    movaps 16(%rax),%xmm1
    addps 32(%rax),%xmm1
    movaps %xmm1,48(%rax)
    ret
c1: // a displacement that is not a multiple of 16 away
    movaps (%rax),%xmm0
    movaps 8(%rax),%xmm1
    ret
c2: // the pointer moves between two passes of a loop: the first operand's check must still run
    movl $2,%ecx
1:  movaps (%rax),%xmm0
    movaps 16(%rax),%xmm1
    addq $8,%rax
    decl %ecx
    jnz 1b
    ret
c3: // a branch back into the middle: the operand there must check for itself
    movl $2,%ecx
    movaps (%rax),%xmm0
1:  movaps 16(%rax),%xmm1
    addq $8,%rax
    decl %ecx
    jnz 1b
    ret
c4: // a vector instruction that writes the base register
    movaps (%rax),%xmm0
    leaq 8(%rsi),%rdx
    movq %rdx,%xmm2
    movq %xmm2,%rax
    movaps (%rax),%xmm1
    ret
c5: // the same through an SSE4.1 extract
    movaps (%rax),%xmm0
    leaq 8(%rsi),%rdx
    movq %rdx,%xmm2
    pextrq $0,%xmm2,%rax
    movaps (%rax),%xmm1
    ret
c6: // index register changed by a vector-to-integer conversion
    xorl %edx,%edx
    movaps (%rax,%rdx),%xmm0
    movl $8,%ecx
    cvtsi2sd %ecx,%xmm3
    cvttsd2si %xmm3,%edx
    movaps (%rax,%rdx),%xmm1
    ret
"""

C = r"""#include "flatlibc.h"
void al_case(unsigned long, void *);
static float buf[64] __attribute__((aligned(64)));
int flat_main(unsigned long a0, unsigned long a1) {
    al_case(a0, buf);
    printf("returned %lu\n", a0);
    return 0;
}
"""

os.makedirs(out, exist_ok=True)
open(os.path.join(out, "a.s"), "w").write(ASM)
open(os.path.join(out, "a.c"), "w").write(C)
flags = "-target x86_64-apple-macos10.9 -march=x86-64 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format".split()
run = lambda *a: subprocess.run(a, check=True)
run("clang", *flags, "-I" + os.path.join(here, "x86"), "-c", os.path.join(out, "a.c"), "-o", os.path.join(out, "a.o"))
run("clang", "-target", "x86_64-apple-macos10.9", "-c", os.path.join(out, "a.s"), "-o", os.path.join(out, "a_s.o"))
run("ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000", "-segaddr", "__DATA",
    "0x100010000000", "-o", os.path.join(out, "al"), os.path.join(out, "a.o"), os.path.join(out, "a_s.o"), os.path.join(images, "flatlibc.o"))
bad = 0
for case in range(7):
    r = subprocess.run([engine, os.path.join(out, "al"), str(case)], capture_output=True, text=True, timeout=30)
    last = ((r.stdout + r.stderr).strip().splitlines() or [""])[-1]
    if case == 0:
        ok = last == "returned 0"
    else:
        ok = "x86 exception 13" in last and "0f 28" in last.split(": ", 2)[-1][:5]
    print("pass" if ok else "FAIL", "case", case, "-", last[:100])
    bad += not ok
sys.exit(bad != 0)
