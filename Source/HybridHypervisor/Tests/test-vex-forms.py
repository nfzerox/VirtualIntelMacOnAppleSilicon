#!/usr/bin/env python3
"""Every VEX path of emit_vex, each with registers from both halves of the ymm set and every aliasing of its operands: the engine against Rosetta.
All sixteen ymm registers are loaded before an instruction and compared after it, with rax, rcx, rdx, the flags and both memory operands, so a
write to the wrong upper half, or a missing one, shows in whichever register it lands. ymm0-7 keep their upper halves in ARM registers and
ymm8-15 in the context, so each form runs with destinations and sources in both.
Usage: test-vex-forms.py [engine-run]   Needs build.sh to have run. Exit 0 when every case matches."""
import os
import struct
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "vex-forms")
engine = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "..", ".build", "release", "engine-run")

# (d, v, rm): distinct, mixed, and every aliasing, in registers below and above 8.
TRIPLES = [(1, 2, 3), (9, 10, 11), (2, 9, 3), (9, 2, 10), (3, 0, 12), (0, 15, 8), (4, 4, 5), (5, 6, 5), (6, 7, 7), (7, 7, 7),
           (12, 12, 13), (13, 14, 13), (14, 15, 15), (15, 15, 15), (8, 1, 8), (2, 10, 10)]
PAIRS = [(1, 2), (9, 10), (2, 9), (9, 2), (3, 3), (12, 12), (0, 15), (15, 0), (7, 8), (8, 7)]

cases = []  # (name, asm)


def R(size, n):
    return "%%%smm%d" % (size, n)


def add(name, text):
    cases.append((name, text))


def rvm(mn, sizes="xy", mem=True, memsize=None):
    for s in sizes:
        for d, v, m in TRIPLES:
            add(f"{mn}.{s}.{d}_{v}_{m}", f"{mn} {R(s, m)}, {R(s, v)}, {R(s, d)}")
        if mem:
            for d, v in PAIRS:
                add(f"{mn}.{s}.{d}_{v}_m", f"{mn} (%r15), {R(s, v)}, {R(s, d)}")


def rm(mn, sizes="xy", mem=True, src=None, suffix=("", "")):
    for i, s in enumerate(sizes):
        ss = src[i] if src else s
        for d, m in PAIRS:
            add(f"{mn}.{s}.{d}_{m}", f"{mn} {R(ss, m)}, {R(s, d)}")
        if mem:
            for d in (1, 6, 9, 14):
                add(f"{mn}.{s}.{d}_m", f"{mn}{suffix[i]} (%r15), {R(s, d)}")


def rmi(mn, imms, sizes="xy", mem=True):
    for s in sizes:
        for imm in imms:
            for d, m in PAIRS:
                add(f"{mn}.{s}.{imm:#x}.{d}_{m}", f"{mn} ${imm:#x}, {R(s, m)}, {R(s, d)}")
            if mem:
                for d in (1, 9):
                    add(f"{mn}.{s}.{imm:#x}.{d}_m", f"{mn} ${imm:#x}, (%r15), {R(s, d)}")


def rvmi(mn, imms, sizes="xy", mem=True):
    for s in sizes:
        for imm in imms:
            for d, v, m in TRIPLES:
                add(f"{mn}.{s}.{imm:#x}.{d}_{v}_{m}", f"{mn} ${imm:#x}, {R(s, m)}, {R(s, v)}, {R(s, d)}")
            if mem:
                for d, v in PAIRS[:6]:
                    add(f"{mn}.{s}.{imm:#x}.{d}_{v}_m", f"{mn} ${imm:#x}, (%r15), {R(s, v)}, {R(s, d)}")


# ---- map 0F: packed float and integer, three operands ----
for mn in """vaddps vaddpd vsubps vsubpd vmulps vmulpd vdivps vdivpd vminps vminpd vmaxps vmaxpd vandps vandpd vandnps vandnpd vorps vorpd vxorps
vxorpd vunpcklps vunpckhps vunpcklpd vunpckhpd vaddsubps vaddsubpd vhaddps vhaddpd vhsubps vhsubpd vpaddb vpaddw vpaddd vpaddq vpsubb vpsubw vpsubd
vpsubq vpaddsb vpaddsw vpaddusb vpaddusw vpsubsb vpsubsw vpsubusb vpsubusw vpmullw vpmulhw vpmulhuw vpmuludq vpmaddwd vpand vpandn vpor vpxor
vpcmpeqb vpcmpeqw vpcmpeqd vpcmpgtb vpcmpgtw vpcmpgtd vpacksswb vpackssdw vpackuswb vpunpcklbw vpunpcklwd vpunpckldq vpunpcklqdq vpunpckhbw
vpunpckhwd vpunpckhdq vpunpckhqdq vpavgb vpavgw vpminub vpmaxub vpminsw vpmaxsw vpsadbw""".split():
    rvm(mn)
# ---- map 0F38, three operands ----
for mn in """vpshufb vphaddw vphaddd vphaddsw vphsubw vphsubd vphsubsw vpsignb vpsignw vpsignd vpmulhrsw vpmaddubsw vpmulld vpmuldq vpminsb vpminsd
vpminuw vpminud vpmaxsb vpmaxsd vpmaxuw vpmaxud vpackusdw vpcmpeqq vpcmpgtq vpermilps vpermilpd vpsllvd vpsrlvd vpsravd""".split():
    rvm(mn)
# Rosetta takes the low 32 bits of a 64-bit shift count where the SDM, and the engine, take all 64. So these two get counts that read the
# same either way: not the registers of doubles or of packed small dwords, whose low halves are small while the whole is not.
for mn in "vpsllvq vpsrlvq".split():
    for s in "xy":
        for d, v, m in TRIPLES:
            if m not in (1, 5, 8, 13):
                add(f"{mn}.{s}.{d}_{v}_{m}", f"{mn} {R(s, m)}, {R(s, v)}, {R(s, d)}")
        for d, v in PAIRS:
            add(f"{mn}.{s}.{d}_{v}_m", f"{mn} (%r15), {R(s, v)}, {R(s, d)}")
for mn in "vpermps vpermd".split():
    rvm(mn, sizes="y")
for mn in "vaesenc vaesenclast vaesdec vaesdeclast".split():
    rvm(mn, sizes="x")
# ---- shifts by a count in an xmm register or m128, and by an immediate ----
for mn in "vpsllw vpslld vpsllq vpsrlw vpsrld vpsrlq vpsraw vpsrad".split():
    for s in "xy":
        for d, v, m in TRIPLES:
            add(f"{mn}.{s}.{d}_{v}_c{m}", f"{mn} {R('x', m)}, {R(s, v)}, {R(s, d)}")
        for d, v in PAIRS[:6]:
            add(f"{mn}.{s}.{d}_{v}_cm", f"{mn} 32(%r15), {R(s, v)}, {R(s, d)}")
        for imm in (0, 3, 17, 70):
            for d, m in PAIRS:
                add(f"{mn}.{s}.i{imm}.{d}_{m}", f"{mn} ${imm}, {R(s, m)}, {R(s, d)}")
for mn in "vpslldq vpsrldq".split():
    for s in "xy":
        for imm in (0, 5, 16):
            for d, m in PAIRS:
                add(f"{mn}.{s}.i{imm}.{d}_{m}", f"{mn} ${imm}, {R(s, m)}, {R(s, d)}")
# ---- FMA ----
for order in ("132", "213", "231"):
    for kind in ("vfmadd", "vfmsub", "vfnmadd", "vfnmsub", "vfmaddsub", "vfmsubadd"):
        for t in ("ps", "pd"):
            rvm(kind + order + t)
        if "addsub" not in kind and "subadd" not in kind:
            for t in ("ss", "sd"):
                rvm(kind + order + t, sizes="x")
# ---- scalar ----
for mn in "vaddss vaddsd vsubss vsubsd vmulss vmulsd vdivss vdivsd vminss vminsd vmaxss vmaxsd vsqrtss vsqrtsd vrcpss vrsqrtss vcvtss2sd vcvtsd2ss".split():
    rvm(mn, sizes="x")
for mn in "vmovss vmovsd vmovlhps vmovhlps".split():
    rvm(mn, sizes="x", mem=False)
for mn in "vmovlps vmovhps vmovlpd vmovhpd".split():
    for d, v in PAIRS:
        add(f"{mn}.{d}_{v}_m", f"{mn} (%r15), {R('x', v)}, {R('x', d)}")
    for d in (1, 9):
        add(f"{mn}.store.{d}", f"{mn} {R('x', d)}, (%r14)")
for mn in "vmovss vmovsd".split():
    for d in (1, 6, 9, 14):
        add(f"{mn}.load.{d}", f"{mn} (%r15), {R('x', d)}")
        add(f"{mn}.store.{d}", f"{mn} {R('x', d)}, (%r14)")
for imm in (0, 1, 2, 3, 4, 9, 0x0c):
    for mn in "vroundss vroundsd".split():
        rvmi(mn, [imm], sizes="x")
for imm in (0, 1, 2, 5, 8, 12, 17, 22, 31):
    for mn in "vcmpss vcmpsd".split():
        rvmi(mn, [imm], sizes="x")
    for mn in "vcmpps vcmppd".split():
        rvmi(mn, [imm])
# ---- two operands ----
for mn in """vrcpps vrsqrtps vsqrtps vsqrtpd vcvtdq2ps vcvtps2dq vcvttps2dq vmovaps vmovups vmovapd vmovupd vmovdqa vmovdqu vmovshdup vmovsldup vmovddup vpabsb vpabsw
vpabsd vptest vtestps vtestpd""".split():
    rm(mn)
rm("vphminposuw", sizes="x")
rm("vaesimc", sizes="x")
rm("vcvtps2pd", src="xx")
rm("vcvtdq2pd", src="xx")
rm("vcvtph2ps", src="xx")
for mn in "vcvtpd2ps vcvtpd2dq vcvttpd2dq".split():
    for d, m in PAIRS:
        add(f"{mn}.x.{d}_{m}", f"{mn} {R('x', m)}, {R('x', d)}")
        add(f"{mn}.y.{d}_{m}", f"{mn} {R('y', m)}, {R('x', d)}")
    for d in (1, 9):
        add(f"{mn}.x.{d}_m", f"{mn}x (%r15), {R('x', d)}")
        add(f"{mn}.y.{d}_m", f"{mn}y (%r15), {R('x', d)}")
for mn in """vpmovsxbw vpmovsxbd vpmovsxbq vpmovsxwd vpmovsxwq vpmovsxdq vpmovzxbw vpmovzxbd vpmovzxbq vpmovzxwd vpmovzxwq vpmovzxdq vbroadcastss
vpbroadcastb vpbroadcastw vpbroadcastd vpbroadcastq""".split():
    rm(mn, src="xx")
rm("vbroadcastsd", sizes="y", src="x")
for mn in "vbroadcastf128 vbroadcasti128 vlddqu vmovntdqa".split():
    for d in (1, 6, 9, 14):
        add(f"{mn}.{d}_m", f"{mn} (%r15), {R('y', d)}")
for mn in "vlddqu vmovntdqa".split():
    for d in (2, 10):
        add(f"{mn}.x.{d}_m", f"{mn} (%r15), {R('x', d)}")
for mn in "vmovaps vmovups vmovapd vmovupd vmovdqa vmovdqu vmovntps vmovntpd vmovntdq".split():
    for s in "xy":
        for d in (1, 6, 9, 14):
            add(f"{mn}.{s}.store.{d}", f"{mn} {R(s, d)}, (%r14)")
# ---- immediates ----
IMM8 = (0x00, 0x1b, 0x4e, 0xb1, 0x27, 0xe4, 0x93, 0xff)
for mn in "vpshufd vpshufhw vpshuflw vpermilps".split():
    rmi(mn, IMM8)
rmi("vpermilpd", (0, 5, 0xa, 0xf))
for mn in "vroundps vroundpd".split():
    rmi(mn, (0, 1, 2, 3, 4, 0x0c))
for mn in "vpermq vpermpd".split():
    rmi(mn, IMM8, sizes="y")
rmi("vaeskeygenassist", (1, 0x36), sizes="x")
for mn in "vshufps vpblendw vpblendd vblendps".split():
    rvmi(mn, IMM8)
rvmi("vshufpd", (0, 5, 0xa, 0xf))
rvmi("vblendpd", (0, 5, 0xa, 0xf))
for mn in "vperm2f128 vperm2i128".split():
    rvmi(mn, (0x00, 0x21, 0x13, 0x30, 0x02, 0x28, 0x81, 0x88), sizes="y")
rvmi("vdpps", (0xf1, 0x7f, 0x33, 0xa5))
rvmi("vdppd", (0x31, 0x13), sizes="x")
rvmi("vmpsadbw", (0, 5, 0x2a, 0x3f))
rvmi("vpalignr", (0, 5, 8, 15, 16, 21, 40))
rvmi("vpclmulqdq", (0x00, 0x01, 0x10, 0x11), sizes="x")
rvmi("vinsertps", (0x00, 0x10, 0x6a, 0xcf), sizes="x", mem=False)
for imm in (0, 1):
    for mn in "vinsertf128 vinserti128".split():
        for d, v, m in TRIPLES:
            add(f"{mn}.{imm}.{d}_{v}_{m}", f"{mn} ${imm}, {R('x', m)}, {R('y', v)}, {R('y', d)}")
        for d, v in PAIRS:
            add(f"{mn}.{imm}.{d}_{v}_m", f"{mn} ${imm}, (%r15), {R('y', v)}, {R('y', d)}")
    for mn in "vextractf128 vextracti128".split():
        for d, m in PAIRS:
            add(f"{mn}.{imm}.{d}_{m}", f"{mn} ${imm}, {R('y', m)}, {R('x', d)}")
        for m in (1, 6, 9, 14):
            add(f"{mn}.{imm}.store.{m}", f"{mn} ${imm}, {R('y', m)}, (%r14)")
for s in "xy":
    for d, m in PAIRS:
        add(f"vcvtps2ph.{s}.{d}_{m}", f"vcvtps2ph $0, {R(s, m)}, {R('x', d)}")
    for m in (1, 9):
        add(f"vcvtps2ph.{s}.store.{m}", f"vcvtps2ph $0, {R(s, m)}, (%r14)")
# ---- four operands: the mask is a register ----
for mn in "vblendvps vblendvpd vpblendvb".split():
    for s in "xy":
        for d, v, m in TRIPLES:
            for k in (0, 11, d, m):
                add(f"{mn}.{s}.{d}_{v}_{m}_k{k}", f"{mn} {R(s, k)}, {R(s, m)}, {R(s, v)}, {R(s, d)}")
        for d, v in PAIRS[:6]:
            add(f"{mn}.{s}.{d}_{v}_m", f"{mn} {R(s, 7)}, (%r15), {R(s, v)}, {R(s, d)}")
# ---- to and from general registers, and flags ----
for d in (1, 6, 9, 14):
    add(f"vmovd.from_r.{d}", f"vmovd %ecx, {R('x', d)}")
    add(f"vmovq.from_r.{d}", f"vmovq %rcx, {R('x', d)}")
    add(f"vmovd.to_r.{d}", f"vmovd {R('x', d)}, %eax")
    add(f"vmovq.to_r.{d}", f"vmovq {R('x', d)}, %rax")
    add(f"vmovd.load.{d}", f"vmovd (%r15), {R('x', d)}")
    add(f"vmovq.load.{d}", f"vmovq (%r15), {R('x', d)}")
    add(f"vmovd.store.{d}", f"vmovd {R('x', d)}, (%r14)")
    add(f"vmovq.store.{d}", f"vmovq {R('x', d)}, (%r14)")
    for s in "xy":
        add(f"vmovmskps.{s}.{d}", f"vmovmskps {R(s, d)}, %eax")
        add(f"vmovmskpd.{s}.{d}", f"vmovmskpd {R(s, d)}, %eax")
        add(f"vpmovmskb.{s}.{d}", f"vpmovmskb {R(s, d)}, %eax")
    for mn in "vcvttss2si vcvtss2si vcvttsd2si vcvtsd2si".split():
        add(f"{mn}.32.{d}", f"{mn} {R('x', d)}, %eax")
        add(f"{mn}.64.{d}", f"{mn} {R('x', d)}, %rax")
    for i, mn in ((3, "vpextrb"), (5, "vpextrw"), (2, "vpextrd"), (1, "vpextrq"), (2, "vextractps")):
        add(f"{mn}.{d}", f"{mn} ${i}, {R('x', d)}, %{'rax' if mn == 'vpextrq' else 'eax'}")
        add(f"{mn}.store.{d}", f"{mn} ${i}, {R('x', d)}, (%r14)")
for d, m in PAIRS:
    add(f"vmovq.xx.{d}_{m}", f"vmovq {R('x', m)}, {R('x', d)}")
    for mn in "vucomiss vucomisd vcomiss vcomisd".split():
        add(f"{mn}.{d}_{m}", f"{mn} {R('x', m)}, {R('x', d)}")
    for mn in ("vcvtsi2ssl %ecx", "vcvtsi2ssq %rcx", "vcvtsi2sdl %ecx", "vcvtsi2sdq %rcx"):
        add(f"{mn.split()[0]}.{d}_{m}", f"{mn}, {R('x', m)}, {R('x', d)}")
    for i, mn, r in ((3, "vpinsrb", "%ecx"), (5, "vpinsrw", "%ecx"), (2, "vpinsrd", "%ecx"), (1, "vpinsrq", "%rcx")):
        add(f"{mn}.{d}_{m}", f"{mn} ${i}, {r}, {R('x', m)}, {R('x', d)}")
        add(f"{mn}.m.{d}_{m}", f"{mn} ${i}, (%r15), {R('x', m)}, {R('x', d)}")
    for mn in "vpcmpistri vpcmpistrm vpcmpestri vpcmpestrm".split():
        add(f"{mn}.{d}_{m}", f"{mn} $0x0c, {R('x', m)}, {R('x', d)}")
# ---- masked moves and gathers ----
for mn in "vmaskmovps vmaskmovpd vpmaskmovd vpmaskmovq".split():
    for s in "xy":
        for d, k in PAIRS:
            add(f"{mn}.{s}.load.{d}_k{k}", f"{mn} (%r15), {R(s, k)}, {R(s, d)}")
            add(f"{mn}.{s}.store.{d}_k{k}", f"{mn} {R(s, d)}, {R(s, k)}, (%r14)")
for d, k in PAIRS:
    add(f"vmaskmovdqu.{d}_k{k}", f"vmaskmovdqu {R('x', k)}, {R('x', d)}")
# Indices: ymm5 and ymm13 hold dwords 0..7, ymm4 and ymm12 hold qwords 0..3. Destination, mask and index must all differ.
for mn, dsz, isz, ireg, scale in (("vpgatherdd", "y", "y", (5, 13), 4), ("vgatherdps", "y", "y", (5, 13), 4), ("vpgatherdq", "y", "x", (5, 13), 8),
                                  ("vgatherdpd", "y", "x", (5, 13), 8), ("vpgatherqd", "x", "y", (4, 12), 4), ("vgatherqps", "x", "y", (4, 12), 4),
                                  ("vpgatherqq", "y", "y", (4, 12), 8), ("vgatherqpd", "y", "y", (4, 12), 8), ("vpgatherdd", "x", "x", (5, 13), 4),
                                  ("vgatherdps", "x", "x", (5, 13), 4), ("vpgatherdq", "x", "x", (5, 13), 8), ("vgatherdpd", "x", "x", (5, 13), 8),
                                  ("vpgatherqd", "x", "x", (4, 12), 4), ("vgatherqps", "x", "x", (4, 12), 4), ("vpgatherqq", "x", "x", (4, 12), 8),
                                  ("vgatherqpd", "x", "x", (4, 12), 8)):
    for i in ireg:
        for d, k in ((1, 2), (9, 10), (2, 9), (9, 2), (0, 15), (15, 7), (7, 8)):
            add(f"{mn}.{dsz}{isz}.{d}_k{k}_i{i}", f"{mn} {R(dsz, k)}, (%r15,{R(isz, i)},{scale}), {R(dsz, d)}")
add("vzeroupper", "vzeroupper")
add("vzeroall", "vzeroall")
# ---- legacy SSE writes keep the upper half; a VEX write right after sees it ----
for d, m in PAIRS:
    add(f"sse_keeps_upper.{d}_{m}", f"paddq %xmm{m}, %xmm{d}\n    vpaddq %ymm{d}, %ymm{m}, %ymm{d}")


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def f64(x):
    return struct.unpack("<Q", struct.pack("<d", x))[0]


def inputs():
    x = 0x9E3779B97F4A7C15
    def rnd():
        nonlocal x
        x ^= (x << 13) & (2**64 - 1)
        x ^= x >> 7
        x ^= (x << 17) & (2**64 - 1)
        return x
    floats = [1.5, -2.25, 100.0, 0.0078125, 3.0, -0.5, 1e10, 7.0, 0.1, -64.0, 2.0, 1e-3, 9.75, -1e5, 0.3, 12345.0]
    doubles = [1.5, -2.25, 1e100, 3.0, 0.1, -7.0, 2.5e-9, 1024.0]
    regs = []
    for r in range(16):
        if r in (4, 12):
            q = [1, 3, 0, 2] if r == 4 else [2, 0, 3, 1]
        elif r in (5, 13):
            d = [3, 1, 7, 0, 5, 2, 6, 4] if r == 5 else [0, 6, 2, 7, 1, 4, 3, 5]
            q = [d[2 * i] | d[2 * i + 1] << 32 for i in range(4)]
        elif r in (6, 14):
            q = [5 if r == 6 else 3, rnd(), rnd(), rnd()]
        elif r in (1, 8):
            q = [f64(doubles[(r + i * 3) % 8]) for i in range(4)]
        elif r in (7, 10, 11, 15):
            q = [rnd() for _ in range(4)]
        else:
            w = [f32(floats[(r * 5 + i * 3) % 16]) for i in range(8)]
            if r == 3:
                w[5] = 0x7F800000  # +inf
            if r == 9:
                w[2] = 0x7FC00000  # a quiet NaN
                w[6] = 0x00000001  # a denormal
            q = [w[2 * i] | w[2 * i + 1] << 32 for i in range(4)]
        regs += q
    mem = [f32(2.5) | f32(-1.0) << 32, f32(8.0) | f32(0.125) << 32, 0x7FFFFFFF80000001, f32(3.0) | f32(-3.0) << 32, 7, rnd(), rnd(), rnd()]
    return regs, mem


def generate():
    regs, mem = inputs()
    s = [".text", ".globl _vx_call", "_vx_call:"]
    s += ["    pushq %rbx", "    pushq %rbp", "    pushq %r12", "    pushq %r13", "    pushq %r14", "    pushq %r15", "    subq $8, %rsp", "    movq %rdi, %r11",
          "    leaq _vx_in(%rip), %rax"]
    s += [f"    vmovdqu {32 * i}(%rax), %ymm{i}" for i in range(16)]
    s += ["    leaq _vx_mem(%rip), %r15", "    leaq _vx_dst(%rip), %r14", "    movq %r14, %rdi", "    movabsq $0x123456789abcdef0, %rcx", "    movl $12, %edx",
          "    movl $7, %eax", "    testl %eax, %eax", "    callq *%r11", "    pushfq", "    popq %r8", "    leaq _vx_out(%rip), %r9", "    movq %rax, 512(%r9)",
          "    movq %rcx, 520(%r9)", "    movq %rdx, 528(%r9)", "    movq %r8, 536(%r9)"]
    s += [f"    vmovdqu %ymm{i}, {32 * i}(%r9)" for i in range(16)]
    s += ["    vzeroupper", "    addq $8, %rsp", "    popq %r15", "    popq %r14", "    popq %r13", "    popq %r12", "    popq %rbp", "    popq %rbx", "    ret"]
    for i, (_, text) in enumerate(cases):
        s += [f"vx_{i}:", "    " + text, "    ret"]
    s += [".data", ".p2align 3", ".globl _vx_table", "_vx_table:"] + [f"    .quad vx_{i}" for i in range(len(cases))] + ["    .quad 0"]
    s += [".p2align 5", ".globl _vx_in", "_vx_in:"] + [f"    .quad {q:#x}" for q in regs]
    s += [".globl _vx_mem_init", "_vx_mem_init:"] + [f"    .quad {q:#x}" for q in mem]
    c = r"""#include "flatlibc.h"
void vx_call(void *);
extern void *vx_table[];
extern const uint64_t vx_mem_init[8];
uint64_t vx_mem[8] __attribute__((aligned(32))), vx_dst[8] __attribute__((aligned(32))), vx_out[68] __attribute__((aligned(32)));
// a0: n+1 prints every value of case n.
int flat_main(unsigned long a0, unsigned long a1) {
    for (unsigned long i = 0; vx_table[i]; i++) {
        if (a0 && i != a0 - 1) continue;
        for (int k = 0; k < 8; k++) { vx_mem[k] = vx_mem_init[k]; vx_dst[k] = 0x5a5a5a5a5a5a5a5aULL; }
        vx_call(vx_table[i]);
        vx_out[67] &= 0x8D5; // CF PF AF ZF SF OF
        uint64_t h = 1469598103934665603ULL;
        for (int k = 0; k < 68; k++) h = (h ^ vx_out[k]) * 1099511628211ULL;
        for (int k = 0; k < 8; k++) h = (h ^ vx_mem[k] ^ (vx_dst[k] << 1)) * 1099511628211ULL;
        printf("%lu %016lx\n", i, h);
        if (a0) {
            for (int r = 0; r < 16; r++) printf(" ymm%d %016lx %016lx %016lx %016lx\n", r, vx_out[4 * r + 3], vx_out[4 * r + 2], vx_out[4 * r + 1], vx_out[4 * r]);
            printf(" rax %lx rcx %lx rdx %lx flags %lx\n", vx_out[64], vx_out[65], vx_out[66], vx_out[67]);
            for (int k = 0; k < 8; k++) printf(" dst[%d] %016lx mem[%d] %016lx\n", k, vx_dst[k], k, vx_mem[k]);
        }
    }
    return 0;
}
"""
    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, "vex.s"), "w").write("\n".join(s) + "\n")
    open(os.path.join(out, "vex.c"), "w").write(c)


def build():
    flags = "-target x86_64-apple-macos10.9 -march=x86-64 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format".split()
    run = lambda *a: subprocess.run(a, check=True)
    run("clang", *flags, "-I" + os.path.join(here, "x86"), "-c", os.path.join(out, "vex.c"), "-o", os.path.join(out, "vex.o"))
    run("clang", "-target", "x86_64-apple-macos10.9", "-c", os.path.join(out, "vex.s"), "-o", os.path.join(out, "vex_s.o"))
    run("ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000", "-segaddr",
        "__DATA", "0x100010000000", "-o", os.path.join(out, "vex"), os.path.join(out, "vex.o"), os.path.join(out, "vex_s.o"), os.path.join(images, "flatlibc.o"))


generate()
build()
image = os.path.join(out, "vex")
ours = subprocess.run([engine, image], capture_output=True, text=True, timeout=120)
theirs = subprocess.run(["arch", "-x86_64", os.path.join(images, "flatrun"), image], capture_output=True, text=True, timeout=120)
a, b = ours.stdout.splitlines(), theirs.stdout.splitlines()
bad = [i for i, (x, y) in enumerate(zip(a, b)) if x != y]
print(f"{len(cases)} cases: engine {len(a)} results, rosetta {len(b)}, differing {len(bad)}")
for i in bad[:int(os.environ.get("VEX_SHOW", "25"))]:
    print(f"  {i + 1:5d} {cases[i][0]:40s} {cases[i][1]}")
if len(a) < len(cases):
    print("engine stopped at", cases[len(a)][0], "-", cases[len(a)][1], "-", (ours.stderr.strip().splitlines() or [""])[-1][:150])
if len(b) < len(cases):
    print("rosetta stopped at", cases[len(b)][0], "-", cases[len(b)][1])
if bad or len(a) != len(cases) or len(b) != len(cases):
    sys.exit(1)
print("pass every VEX form")
