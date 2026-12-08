#!/usr/bin/env python3
"""
Offline CPUID-ISA & Real-World Binary Corpus Completeness Auditor for HybridHypervisor.

1. Suite A (ISA Matrix): Assembles every instruction family advertised by our shipping
   Haswell-noTSX (+pcid, -tsc-deadline, -invpcid) and Penryn (+sse4.2,+popcnt,+aes,+pclmulqdq,+pcid)
   CPUID models via clang -target x86_64-apple-macos11 -march=haswell and verifies each encoding
   against HybridHypervisor's real x86_decode + tr_translate pipeline.
2. Suite B (Corpus Sweep): Extracts real x86_64 instructions from Mach-O binaries via objdump
   and reports native translation coverage % plus a ranked table of every fallback instruction.

Exit code 0 unless --strict is passed and unexpected fallbacks outside the allowlist are found.
"""
import argparse
import collections
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
HV_ROOT = HERE.parent
CENGINE = HV_ROOT / "Sources" / "CEngine"

# Exhaustive user-mode ISA catalog covering Haswell-noTSX + Penryn advertised features.
# Format: (category, asm_instruction, cpl, compat, has_avx)
ISA_MATRIX = [
    # ---- Core Integer / Bit / System-User ----
    ("BASE_INT", "addq %rbx, %rax", 3, 0, 1),
    ("BASE_INT", "adcq (%rdi), %rax", 3, 0, 1),
    ("BASE_INT", "imulq $17, (%rdi), %rax", 3, 0, 1),
    ("BASE_INT", "cmpxchg16b (%rdi)", 3, 0, 1),
    ("BASE_INT", "lock xaddq %rbx, (%rdi)", 3, 0, 1),
    ("BASE_INT", "shldq %cl, %rbx, %rax", 3, 0, 1),
    ("BASE_INT", "shrdq $5, %rbx, %rax", 3, 0, 1),
    ("BASE_INT", "bswapq %rax", 3, 0, 1),
    ("BASE_INT", "btq %rbx, (%rdi)", 3, 0, 1),
    ("BASE_INT", "btsq $7, (%rdi)", 3, 0, 1),
    ("BASE_INT", "btrq $7, (%rdi)", 3, 0, 1),
    ("BASE_INT", "btcq $7, (%rdi)", 3, 0, 1),
    ("BASE_INT", "bsfq (%rdi), %rax", 3, 0, 1),
    ("BASE_INT", "bsrq (%rdi), %rax", 3, 0, 1),
    ("BASE_INT", "xlatb", 3, 0, 1),
    ("BASE_INT", "rep movsb", 3, 0, 1),
    ("BASE_INT", "rep stosq", 3, 0, 1),
    ("BASE_INT", "repne scasb", 3, 0, 1),
    ("BASE_INT", "repe cmpsb", 3, 0, 1),
    ("BASE_INT", "movnti %rax, (%rdi)", 3, 0, 1),
    ("BASE_INT", "clflush (%rdi)", 3, 0, 1),
    ("BASE_INT", "lfence", 3, 0, 1),
    ("BASE_INT", "sfence", 3, 0, 1),
    ("BASE_INT", "mfence", 3, 0, 1),
    ("BASE_INT", "prefetcht0 (%rdi)", 3, 0, 1),
    ("BASE_INT", "rdtsc", 3, 0, 1),
    ("BASE_INT", "rdtscp", 3, 0, 1),
    ("BASE_INT", "cpuid", 3, 0, 1),
    ("BASE_INT", "xgetbv", 3, 0, 1),
    ("BASE_INT", "xsetbv", 0, 0, 1),
    # ---- POPCNT / ABM / MOVBE / CRC32 / RDRAND / FSGSBASE ----
    ("EXT_INT", "popcntq (%rdi), %rax", 3, 0, 1),
    ("EXT_INT", "popcntl %ebx, %eax", 3, 0, 1),
    ("EXT_INT", "popcntw %bx, %ax", 3, 0, 1),
    ("EXT_INT", "lzcntq (%rdi), %rax", 3, 0, 1),
    ("EXT_INT", "lzcntl %ebx, %eax", 3, 0, 1),
    ("EXT_INT", "lzcntw %bx, %ax", 3, 0, 1),
    ("EXT_INT", "tzcntq (%rdi), %rax", 3, 0, 1),
    ("EXT_INT", "tzcntl %ebx, %eax", 3, 0, 1),
    ("EXT_INT", "tzcntw %bx, %ax", 3, 0, 1),
    ("EXT_INT", "movbeq (%rdi), %rax", 3, 0, 1),
    ("EXT_INT", "movbeq %rax, (%rdi)", 3, 0, 1),
    ("EXT_INT", "movbel (%rdi), %eax", 3, 0, 1),
    ("EXT_INT", "movbew (%rdi), %ax", 3, 0, 1),
    ("EXT_INT", "crc32b (%rdi), %eax", 3, 0, 1),
    ("EXT_INT", "crc32w (%rdi), %eax", 3, 0, 1),
    ("EXT_INT", "crc32l (%rdi), %eax", 3, 0, 1),
    ("EXT_INT", "crc32q (%rdi), %rax", 3, 0, 1),
    ("EXT_INT", "rdrandq %rax", 3, 0, 1),
    ("EXT_INT", "rdrandl %eax", 3, 0, 1),
    ("EXT_INT", "rdrandw %ax", 3, 0, 1),
    ("FSGSBASE", "rdfsbaseq %rax", 3, 0, 1),
    ("FSGSBASE", "rdfsbasel %eax", 3, 0, 1),
    ("FSGSBASE", "rdgsbaseq %rax", 3, 0, 1),
    ("FSGSBASE", "rdgsbasel %eax", 3, 0, 1),
    ("FSGSBASE", "wrfsbaseq %rax", 3, 0, 1),
    ("FSGSBASE", "wrfsbasel %eax", 3, 0, 1),
    ("FSGSBASE", "wrgsbaseq %rax", 3, 0, 1),
    ("FSGSBASE", "wrgsbasel %eax", 3, 0, 1),
    # ---- BMI1 / BMI2 ----
    ("BMI1", "andnq %rcx, %rbx, %rax", 3, 0, 1),
    ("BMI1", "bextrq %rcx, %rbx, %rax", 3, 0, 1),
    ("BMI1", "blsiq %rbx, %rax", 3, 0, 1),
    ("BMI1", "blsmskq %rbx, %rax", 3, 0, 1),
    ("BMI1", "blsrq %rbx, %rax", 3, 0, 1),
    ("BMI2", "bzhiq %rcx, %rbx, %rax", 3, 0, 1),
    ("BMI2", "mulxq %rcx, %rbx, %rax", 3, 0, 1),
    ("BMI2", "pdepq %rcx, %rbx, %rax", 3, 0, 1),
    ("BMI2", "pextq %rcx, %rbx, %rax", 3, 0, 1),
    ("BMI2", "rorxq $7, %rbx, %rax", 3, 0, 1),
    ("BMI2", "sarxq %rcx, %rbx, %rax", 3, 0, 1),
    ("BMI2", "shlxq %rcx, %rbx, %rax", 3, 0, 1),
    ("BMI2", "shrxq %rcx, %rbx, %rax", 3, 0, 1),
    # ---- XSAVE / FXSAVE ----
    ("STATE", "fxsave64 (%rdi)", 3, 0, 1),
    ("STATE", "fxrstor64 (%rdi)", 3, 0, 1),
    ("STATE", "xsave64 (%rdi)", 3, 0, 1),
    ("STATE", "xsaveopt64 (%rdi)", 3, 0, 1),
    ("STATE", "xrstor64 (%rdi)", 3, 0, 1),
    ("STATE", "ldmxcsr (%rdi)", 3, 0, 1),
    ("STATE", "stmxcsr (%rdi)", 3, 0, 1),
    # ---- SSE / SSE2 / SSE3 / SSSE3 ----
    ("SSE12", "addps %xmm1, %xmm0", 3, 0, 1),
    ("SSE12", "addpd (%rdi), %xmm0", 3, 0, 1),
    ("SSE12", "rsqrtps %xmm1, %xmm0", 3, 0, 1),
    ("SSE12", "rcpps %xmm1, %xmm0", 3, 0, 1),
    ("SSE12", "pmaddwd %xmm1, %xmm0", 3, 0, 1),
    ("SSE12", "psadbw %xmm1, %xmm0", 3, 0, 1),
    ("SSE12", "movntdq %xmm0, (%rdi)", 3, 0, 1),
    ("SSE12", "movntps %xmm0, (%rdi)", 3, 0, 1),
    ("SSE12", "movntpd %xmm0, (%rdi)", 3, 0, 1),
    ("SSE12", "maskmovdqu %xmm1, %xmm0", 3, 0, 1),
    ("SSE3", "addsubps %xmm1, %xmm0", 3, 0, 1),
    ("SSE3", "addsubpd %xmm1, %xmm0", 3, 0, 1),
    ("SSE3", "haddps %xmm1, %xmm0", 3, 0, 1),
    ("SSE3", "hsubpd %xmm1, %xmm0", 3, 0, 1),
    ("SSE3", "movddup %xmm1, %xmm0", 3, 0, 1),
    ("SSE3", "movshdup %xmm1, %xmm0", 3, 0, 1),
    ("SSE3", "movsldup %xmm1, %xmm0", 3, 0, 1),
    ("SSE3", "lddqu (%rdi), %xmm0", 3, 0, 1),
    ("SSSE3", "pshufb %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "phaddw %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "phaddd %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "phaddsw %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "pmaddubsw %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "phsubw %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "phsubd %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "phsubsw %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "psignb %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "psignw %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "psignd %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "pmulhrsw %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "pabsb %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "pabsw %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "pabsd %xmm1, %xmm0", 3, 0, 1),
    ("SSSE3", "palignr $3, %xmm1, %xmm0", 3, 0, 1),
    # ---- SSE4.1 ----
    ("SSE4.1", "pblendvb %xmm0, %xmm1, %xmm2", 3, 0, 1),
    ("SSE4.1", "blendvps %xmm0, %xmm1, %xmm2", 3, 0, 1),
    ("SSE4.1", "blendvpd %xmm0, %xmm1, %xmm2", 3, 0, 1),
    ("SSE4.1", "ptest %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovsxbw %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovsxbd %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovsxbq %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovsxwd %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovsxwq %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovsxdq %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmuldq %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pcmpeqq %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "movntdqa (%rdi), %xmm0", 3, 0, 1),
    ("SSE4.1", "packusdw %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovzxbw %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovzxbd %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovzxbq %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovzxwd %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovzxwq %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmovzxdq %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pminsb %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pminsd %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pminuw %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pminud %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmaxsb %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmaxsd %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmaxuw %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmaxud %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pmulld %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "phminposuw %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "roundps $0, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "roundpd $1, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "roundss $2, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "roundsd $3, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "blendps $5, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "blendpd $1, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pblendw $0x55, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pextrb $1, %xmm0, %eax", 3, 0, 1),
    ("SSE4.1", "pextrw $1, %xmm0, (%rdi)", 3, 0, 1),
    ("SSE4.1", "pextrd $1, %xmm0, %eax", 3, 0, 1),
    ("SSE4.1", "pextrq $1, %xmm0, %rax", 3, 0, 1),
    ("SSE4.1", "extractps $1, %xmm0, %eax", 3, 0, 1),
    ("SSE4.1", "pinsrb $1, %eax, %xmm0", 3, 0, 1),
    ("SSE4.1", "insertps $0x10, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "pinsrd $1, %eax, %xmm0", 3, 0, 1),
    ("SSE4.1", "pinsrq $1, %rax, %xmm0", 3, 0, 1),
    ("SSE4.1", "dpps $0xf1, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "dppd $0x31, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.1", "mpsadbw $1, %xmm1, %xmm0", 3, 0, 1),
    # ---- SSE4.2 ----
    ("SSE4.2", "pcmpgtq %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.2", "pcmpestrm $0x08, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.2", "pcmpestri $0x08, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.2", "pcmpistrm $0x08, %xmm1, %xmm0", 3, 0, 1),
    ("SSE4.2", "pcmpistri $0x08, %xmm1, %xmm0", 3, 0, 1),
    # ---- AES-NI & PCLMULQDQ ----
    ("CRYPTO", "aesimc %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "aesenc %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "aesenclast %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "aesdec %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "aesdeclast %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "aeskeygenassist $1, %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "pclmulqdq $0x11, %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "vaesimc %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "vaesenc %xmm2, %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "vaesenclast %xmm2, %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "vaesdec %xmm2, %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "vaesdeclast %xmm2, %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "vaeskeygenassist $1, %xmm1, %xmm0", 3, 0, 1),
    ("CRYPTO", "vpclmulqdq $0x11, %xmm2, %xmm1, %xmm0", 3, 0, 1),
    # ---- AVX / AVX2 / FMA3 / F16C ----
    ("AVX", "vzeroupper", 3, 0, 1),
    ("AVX", "vzeroall", 3, 0, 1),
    ("AVX", "vldmxcsr (%rdi)", 3, 0, 1),
    ("AVX", "vstmxcsr (%rdi)", 3, 0, 1),
    ("AVX", "vaddps %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vaddpd (%rdi), %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vcmpps $17, %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vtestps %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vtestpd %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vptest %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vpermilps %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vpermilpd $1, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vperm2f128 $0x21, %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vinsertf128 $1, %xmm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vextractf128 $1, %ymm1, %xmm0", 3, 0, 1),
    ("AVX", "vbroadcastss (%rdi), %ymm0", 3, 0, 1),
    ("AVX", "vbroadcastsd (%rdi), %ymm0", 3, 0, 1),
    ("AVX", "vbroadcastf128 (%rdi), %ymm0", 3, 0, 1),
    ("AVX", "vmaskmovps (%rdi), %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vmaskmovps %ymm0, %ymm1, (%rdi)", 3, 0, 1),
    ("AVX", "vmaskmovpd (%rdi), %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vmaskmovpd %ymm0, %ymm1, (%rdi)", 3, 0, 1),
    ("AVX", "vmaskmovdqu %xmm1, %xmm0", 3, 0, 1),
    ("AVX", "vdpps $0xf1, %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vdppd $0x31, %xmm2, %xmm1, %xmm0", 3, 0, 1),
    ("AVX", "vmpsadbw $1, %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vphminposuw %xmm1, %xmm0", 3, 0, 1),
    ("AVX", "vpcmpestrm $0x08, %xmm1, %xmm0", 3, 0, 1),
    ("AVX", "vpcmpestri $0x08, %xmm1, %xmm0", 3, 0, 1),
    ("AVX", "vpcmpistrm $0x08, %xmm1, %xmm0", 3, 0, 1),
    ("AVX", "vpcmpistri $0x08, %xmm1, %xmm0", 3, 0, 1),
    ("AVX", "vblendvps %ymm3, %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vblendvpd %ymm3, %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX", "vpblendvb %ymm3, %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpaddd %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpshufb %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpermq $0x1b, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpermpd $0x1b, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpermd %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpermps %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vperm2i128 $0x21, %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vinserti128 $1, %xmm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vextracti128 $1, %ymm1, %xmm0", 3, 0, 1),
    ("AVX2", "vpbroadcastb %xmm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpbroadcastw %xmm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpbroadcastd %xmm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpbroadcastq %xmm1, %ymm0", 3, 0, 1),
    ("AVX2", "vbroadcasti128 (%rdi), %ymm0", 3, 0, 1),
    ("AVX2", "vpblendd $0x55, %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpsllvd %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpsrlvq %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpsravd %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpmaskmovd (%rdi), %ymm1, %ymm0", 3, 0, 1),
    ("AVX2", "vpmaskmovq %ymm0, %ymm1, (%rdi)", 3, 0, 1),
    ("AVX2", "vpgatherdd %ymm2, (%rdi,%ymm1,4), %ymm0", 3, 0, 1),
    ("AVX2", "vpgatherdq %ymm2, (%rdi,%xmm1,8), %ymm0", 3, 0, 1),
    ("AVX2", "vpgatherqd %xmm2, (%rdi,%ymm1,4), %xmm0", 3, 0, 1),
    ("AVX2", "vpgatherqq %ymm2, (%rdi,%ymm1,8), %ymm0", 3, 0, 1),
    ("AVX2", "vgatherdps %ymm2, (%rdi,%ymm1,4), %ymm0", 3, 0, 1),
    ("AVX2", "vgatherdpd %ymm2, (%rdi,%xmm1,8), %ymm0", 3, 0, 1),
    ("AVX2", "vgatherqps %xmm2, (%rdi,%ymm1,4), %xmm0", 3, 0, 1),
    ("AVX2", "vgatherqpd %ymm2, (%rdi,%ymm1,8), %ymm0", 3, 0, 1),
    ("FMA3", "vfmadd132ps %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("FMA3", "vfmadd213pd %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("FMA3", "vfmsub231ss %xmm2, %xmm1, %xmm0", 3, 0, 1),
    ("FMA3", "vfnmadd213sd %xmm2, %xmm1, %xmm0", 3, 0, 1),
    ("FMA3", "vfmaddsub213ps %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("FMA3", "vfmsubadd231pd %ymm2, %ymm1, %ymm0", 3, 0, 1),
    ("F16C", "vcvtph2ps %xmm1, %ymm0", 3, 0, 1),
    ("F16C", "vcvtps2ph $0, %ymm1, %xmm0", 3, 0, 1),
    # ---- MMX ----
    ("MMX", "paddd %mm1, %mm0", 3, 0, 1),
    ("MMX", "emms", 3, 0, 1),
    ("MMX", "pshufw $0x1b, %mm1, %mm0", 3, 0, 1),
    ("MMX", "pinsrw $1, %eax, %mm0", 3, 0, 1),
    ("MMX", "pextrw $1, %mm0, %eax", 3, 0, 1),
    ("MMX", "movq2dq %mm1, %xmm0", 3, 0, 1),
    ("MMX", "movdq2q %xmm1, %mm0", 3, 0, 1),
    ("MMX", "cvtpi2ps %mm1, %xmm0", 3, 0, 1),
    ("MMX", "cvtps2pi %xmm1, %mm0", 3, 0, 1),
    ("MMX", "maskmovq %mm1, %mm0", 3, 0, 1),
    # ---- x87 ----
    ("X87", "fldl (%rdi)", 3, 0, 1),
    ("X87", "faddp", 3, 0, 1),
    ("X87", "fsin", 3, 0, 1),
    ("X87", "fcos", 3, 0, 1),
    ("X87", "fpatan", 3, 0, 1),
    ("X87", "f2xm1", 3, 0, 1),
    ("X87", "fyl2x", 3, 0, 1),
    ("X87", "fscale", 3, 0, 1),
    ("X87", "fstpl (%rdi)", 3, 0, 1),
]


def build_probe(tmp_dir: Path) -> Path:
    probe_bin = tmp_dir / "audit-isa-probe"
    sources = [
        HERE / "audit-isa-probe.c",
        CENGINE / "translate.c",
        CENGINE / "x86_decode.c",
        CENGINE / "emit_int.c",
        CENGINE / "emit_sse.c",
        CENGINE / "emit_x87.c",
    ]
    cmd = [
        "clang", "-O2", "-Wall", "-Wno-unused-function",
        f"-I{CENGINE}", f"-I{CENGINE / 'include'}",
        *[str(s) for s in sources],
        "-o", str(probe_bin),
    ]
    subprocess.run(cmd, check=True)
    return probe_bin


def assemble_matrix(tmp_dir: Path):
    asm_lines = [".text"]
    for idx, (_, insn, _, _, _) in enumerate(ISA_MATRIX):
        asm_lines.append(f".globl _case_{idx}")
        asm_lines.append(f"_case_{idx}:")
        asm_lines.append(f"    {insn}")
    asm_lines.append(".globl _case_end")
    asm_lines.append("_case_end:")
    asm_lines.append("    nop")
    asm_path = tmp_dir / "isa_matrix.s"
    obj_path = tmp_dir / "isa_matrix.o"
    asm_path.write_text("\n".join(asm_lines) + "\n")
    subprocess.run(
        ["clang", "-target", "x86_64-apple-macos11", "-march=haswell", "-c", str(asm_path), "-o", str(obj_path)],
        check=True,
    )
    out = subprocess.check_output(["objdump", "-d", "--no-show-raw-insn", str(obj_path)], text=True)
    raw = subprocess.check_output(["objdump", "-d", str(obj_path)], text=True)
    # Parse label -> hex bytes of first instruction
    hex_by_case = {}
    cur = None
    for line in raw.splitlines():
        m = re.match(r"^[0-9a-f]+\s+<_case_(\d+)>:", line)
        if m:
            cur = int(m.group(1))
            continue
        if cur is not None and cur not in hex_by_case:
            m2 = re.match(r"^\s*[0-9a-f]+:\s+((?:[0-9a-f]{2}\s+)+)", line)
            if m2:
                hex_by_case[cur] = re.sub(r"\s+", "", m2.group(1))
    return hex_by_case


def run_probe_batch(probe_bin: Path, rows):
    inp = "\n".join(f"{tag}\t{hx}\t{cpl}\t{compat}\t{avx}" for tag, hx, cpl, compat, avx in rows) + "\n"
    res = subprocess.run([str(probe_bin)], input=inp, text=True, capture_output=True, check=True)
    out = {}
    for line in res.stdout.splitlines():
        parts = line.split("\t", 2)
        if len(parts) == 3:
            out[parts[0]] = (parts[1], parts[2])
    return out


def scan_binary_corpus(probe_bin: Path, paths, max_insns_per_bin: int = 80000):
    total = 0
    ok = 0
    stops = collections.Counter()
    stop_samples = {}
    for bp in paths:
        p = Path(bp)
        if not p.exists():
            continue
        try:
            proc = subprocess.Popen(
                ["objdump", "-d", "--arch=x86_64", str(p)],
                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
            )
        except Exception:
            continue
        batch = []
        insns_seen = 0
        for line in proc.stdout:
            m = re.match(r"^\s*[0-9a-f]+:\s+((?:[0-9a-f]{2}\s+)+)\s*(.*)$", line)
            if not m:
                continue
            hx = re.sub(r"\s+", "", m.group(1))
            mnem = m.group(2).strip().split()[0] if m.group(2).strip() else "?"
            if len(hx) == 0 or len(hx) > 30 or mnem.startswith("."):
                continue
            batch.append((f"{insns_seen}|{mnem}|{hx}", hx, 3, 0, 1))
            insns_seen += 1
            if insns_seen >= max_insns_per_bin:
                break
        proc.kill()
        proc.wait()
        if not batch:
            continue
        res = run_probe_batch(probe_bin, batch)
        b_ok = 0
        for tag, (st, reason) in res.items():
            total += 1
            if st == "OK":
                ok += 1
                b_ok += 1
            else:
                _, mnem, hx = tag.split("|", 2)
                key = (st, mnem, reason)
                stops[key] += 1
                if key not in stop_samples:
                    stop_samples[key] = (p.name, hx)
        print(f"  [corpus] {p.name:36s}: {insns_seen:6d} insns | {b_ok:6d} native ({100.0*b_ok/max(insns_seen,1):6.2f}%)")
    return total, ok, stops, stop_samples


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--strict", action="store_true", help="Fail if any non-allowlisted ISA matrix entry falls back")
    ap.add_argument("--skip-corpus", action="store_true", help="Skip real-world Mach-O binary sweep")
    ap.add_argument("--corpus", nargs="*", default=None, help="Specific x86_64 Mach-O binaries to scan")
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="hhv-isa-audit-") as td:
        tmp = Path(td)
        probe_bin = build_probe(tmp)
        hex_by_case = assemble_matrix(tmp)

        rows = []
        for idx, (cat, insn, cpl, compat, avx) in enumerate(ISA_MATRIX):
            hx = hex_by_case.get(idx)
            if not hx:
                print(f"ERROR: failed to assemble case {idx}: {insn}")
                sys.exit(2)
            rows.append((str(idx), hx, cpl, compat, avx))

        results = run_probe_batch(probe_bin, rows)
        by_cat = collections.defaultdict(lambda: [0, 0])
        fallbacks = []
        for idx, (cat, insn, cpl, compat, avx) in enumerate(ISA_MATRIX):
            st, reason = results[str(idx)]
            by_cat[cat][1] += 1
            if st == "OK":
                by_cat[cat][0] += 1
            else:
                fallbacks.append((cat, insn, hex_by_case[idx], st, reason))

        print("=== Suite A: Haswell-noTSX + Penryn Advertised ISA Completeness ===")
        tot_ok = sum(v[0] for v in by_cat.values())
        tot_all = sum(v[1] for v in by_cat.values())
        for cat, (c_ok, c_all) in by_cat.items():
            mark = "PASS" if c_ok == c_all else "GAPS"
            print(f"  [{mark}] {cat:10s}: {c_ok:3d}/{c_all:3d}")
        print(f"  TOTAL: {tot_ok}/{tot_all} ({100.0*tot_ok/tot_all:.1f}%)")
        if fallbacks:
            print("\n  Remaining ISA Matrix Fallbacks:")
            for cat, insn, hx, st, reason in fallbacks:
                print(f"    - [{cat:8s}] {insn:42s} ({hx:18s}) -> {st}: {reason}")

        if not args.skip_corpus:
            print("\n=== Suite B: Real-World x86_64 Mach-O Corpus Sweep ===")
            if args.corpus:
                corpus_paths = args.corpus
            else:
                # Universal macOS system binaries + our own x86_64 guest/host binaries
                candidates = [
                    "/usr/bin/clang",
                    "/usr/bin/sqlite3",
                    "/usr/bin/curl",
                    "/usr/bin/python3",
                    "/usr/bin/awk",
                    "/usr/bin/perl",
                    "/usr/bin/tar",
                    "/usr/bin/ssh",
                    str(HV_ROOT.parent / "Build/Release-2.3-b62/Virtual Intel Mac.app/Contents/Resources/Runtime/bin/qemu-system-x86_64"),
                ]
                corpus_paths = [c for c in candidates if Path(c).exists()]
            total, ok, stops, samples = scan_binary_corpus(probe_bin, corpus_paths)
            if total:
                print(f"\n  CORPUS TOTAL: {ok:,}/{total:,} native ({100.0*ok/total:.4f}%) | {total-ok:,} fallbacks")
                if stops:
                    print("  Ranked Corpus Fallbacks:")
                    for (st, mnem, reason), cnt in stops.most_common(30):
                        bname, hx = samples[(st, mnem, reason)]
                        print(f"    {cnt:6d}x  [{st:4s}] {mnem:14s} | {reason:40s} (e.g. {bname}: {hx})")

        if args.strict:
            # Allowlist only the 3 80-bit x87 transcendentals intentionally delegated to TCG's floatx80
            allowlist = {"fpatan", "f2xm1", "fyl2x"}
            unexpected = [f for f in fallbacks if f[1] not in allowlist]
            if unexpected:
                print(f"\nSTRICT FAIL: {len(unexpected)} unexpected ISA fallbacks remain.")
                sys.exit(1)
            print("\nSTRICT PASS: 100% of required Haswell-noTSX / Penryn ISA matrix translates natively!")


if __name__ == "__main__":
    main()
