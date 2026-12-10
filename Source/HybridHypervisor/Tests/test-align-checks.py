#!/usr/bin/env python3
"""Misaligned operands still take #GP once emit_sse.c leaves out the checks a block has already made, 16-byte for legacy SSE and VEX.128
moves and 32-byte for VEX.256 ones. The control cases are aligned throughout and must return. Each other case has one operand that only a
check of its own catches: a displacement that is not a multiple of the alignment away, a 32-byte operand after a 16-byte check, a pointer
moved between passes of a loop, a branch back into the middle of a block, and a base or index written by a vector instruction.
Rosetta is no reference here, so each fault is expected at the label named after its case. Needs build.sh to have run."""
import os
import re
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "align-checks")
engine = os.path.join(here, "..", ".build", "release", "engine-run")

RETURN = {0, 7}
CASES = r"""
c0: // control: everything aligned, the second and third checks are the ones left out
    movaps (%rax),%xmm0
    movaps 16(%rax),%xmm1
    addps 32(%rax),%xmm1
    movaps %xmm1,48(%rax)
    ret
c1: // a displacement that is not a multiple of 16 away
    movaps (%rax),%xmm0
fault1:
    movaps 8(%rax),%xmm1
    ret
c2: // the pointer moves between two passes of a loop: the first operand's check must still run
    movl $2,%ecx
fault2:
    movaps (%rax),%xmm0
    movaps 16(%rax),%xmm1
    addq $8,%rax
    decl %ecx
    jnz fault2
    ret
c3: // a branch back into the middle: the operand there must check for itself
    movl $2,%ecx
    movaps (%rax),%xmm0
fault3:
    movaps 16(%rax),%xmm1
    addq $8,%rax
    decl %ecx
    jnz fault3
    ret
// From here on only the instruction named stands between the two operands: anything else would drop what the block knows by itself.
c4: // a vector instruction that writes the base register
    leaq 8(%rsi),%rdx
    movq %rdx,%xmm2
    movaps (%rax),%xmm0
    movq %xmm2,%rax
fault4:
    movaps (%rax),%xmm1
    ret
c5: // the same through an SSE4.1 extract
    leaq 8(%rsi),%rdx
    movq %rdx,%xmm2
    movaps (%rax),%xmm0
    pextrq $0,%xmm2,%rax
fault5:
    movaps (%rax),%xmm1
    ret
c6: // index register changed by a vector-to-integer conversion
    xorl %edx,%edx
    movl $8,%ecx
    cvtsi2sd %ecx,%xmm3
    movaps (%rax,%rdx),%xmm0
    cvttsd2si %xmm3,%edx
fault6:
    movaps (%rax,%rdx),%xmm1
    ret
c7: // control: a 32-byte check answers for the 32- and 16-byte operands after it
    vmovaps (%rax),%ymm0
    vmovaps 32(%rax),%ymm1
    vmovaps %ymm1,64(%rax)
    movaps 16(%rax),%xmm2
    vmovdqa 48(%rax),%xmm3
    vzeroupper
    ret
c8: // 16 bytes on from a 32-byte check is not 32-byte aligned
    vmovaps (%rax),%ymm0
fault8:
    vmovaps 16(%rax),%ymm1
    ret
c9: // a 16-byte check does not answer for a 32-byte operand
    addq $16,%rax
    movaps (%rax),%xmm0
fault9:
    vmovaps (%rax),%ymm1
    ret
c10: // the pointer moves between two passes of a loop of VEX moves
    movl $2,%ecx
fault10:
    vmovaps (%rax),%ymm0
    vmovaps 32(%rax),%ymm1
    addq $16,%rax
    decl %ecx
    jnz fault10
    ret
c11: // a branch back into the middle of VEX moves
    movl $2,%ecx
    vmovaps (%rax),%ymm0
fault11:
    vmovaps 32(%rax),%ymm1
    addq $16,%rax
    decl %ecx
    jnz fault11
    ret
c12: // a VEX move that writes the base register
    leaq 16(%rsi),%rdx
    vmovq %rdx,%xmm2
    vmovaps (%rax),%ymm0
    vmovq %xmm2,%rax
fault12:
    vmovaps (%rax),%ymm1
    ret
c13: // a VEX extract that writes it
    leaq 16(%rsi),%rdx
    vmovq %rdx,%xmm2
    vmovaps (%rax),%ymm0
    vpextrq $0,%xmm2,%rax
fault13:
    vmovaps (%rax),%ymm1
    ret
c14: // a VEX string compare that writes the index: no match leaves 16 in ecx
    xorl %ecx,%ecx
    movl $0x61616161,%edx
    vmovd %edx,%xmm1
    vpshufd $0,%xmm1,%xmm1
    vpaddb %xmm1,%xmm1,%xmm2
    vmovaps (%rax,%rcx),%ymm0
    vpcmpistri $0x0c,%xmm2,%xmm1
fault14:
    vmovaps (%rax,%rcx),%ymm1
    ret
"""
count = len(re.findall(r"^c\d+:", CASES, re.M))
ASM = (".text\n.globl _al_case\n// rdi: case number, rsi: a 64-byte-aligned buffer. Returns only if nothing faults.\n_al_case:\n    movq %rsi,%rax\n"
       + "".join(f"    cmpq ${n},%rdi\n    je c{n}\n" for n in range(count)) + "    ret\n" + CASES)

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
symbols = {l.split()[2]: int(l.split()[0], 16) for l in subprocess.run(["nm", os.path.join(out, "al")], capture_output=True, text=True).stdout.splitlines() if len(l.split()) == 3}
bad = 0
for case in range(count):
    r = subprocess.run([engine, os.path.join(out, "al"), str(case)], capture_output=True, text=True, timeout=30)
    last = ((r.stdout + r.stderr).strip().splitlines() or [""])[-1]
    if case in RETURN:
        ok = last == f"returned {case}"
    else:
        ok = f"x86 exception 13 error 0x0 at rip {symbols['fault%d' % case]:#x} " in last
    print("pass" if ok else "FAIL", "case", case, "-", last[:100])
    bad += not ok
sys.exit(bad != 0)
