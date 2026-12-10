#!/usr/bin/env python3
"""Cliff finder: times one x86 instruction form per loop under the engine and under Rosetta, same bytes, and ranks engine/rosetta.
Hot-loop parity (bench.py) says nothing about forms that leave the inline path: this names them.
Usage: cliffs.py [substring ...]   Needs build.sh to have run. Each form runs in its own process, so a stop only loses its row."""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
images = os.path.join(here, "..", ".build", "images")
out = os.path.join(here, "..", ".build", "cliffs")
engine = os.path.join(here, "..", ".build", "release", "engine-run")

T = []


def t(name, body, setup="", teardown="", unroll=4):
    T.append((name, body, setup, teardown, unroll))


AVX = "vmovups 0x400(%r15),%ymm0\nvmovups 0x420(%r15),%ymm1\nvmovdqu 0x440(%r15),%ymm4\nvmovdqu 0x480(%r15),%ymm5"
X2 = "fldl 0x100(%r15)\nfld1"
P2 = "fstp %st(0)\nfstp %st(0)"

# ---- controls ----
t("ctl_add64", "addq %rbx,%rax")
t("ctl_load_add_store", "addq %rax,8(%r15)")
t("ctl_call_ret", "callq _cl_nop")
t("ctl_call_ind", "callq *%r12", setup="leaq _cl_nop(%rip),%r12")
t("ctl_push_pop", "pushq %rax\npopq %rdx")
t("push4_pop4", "pushq %rbp\npushq %rbx\npushq %r12\npushq %r13\npopq %r13\npopq %r12\npopq %rbx\npopq %rbp", unroll=2)
t("prologue_epilogue", "pushq %rbp\nmovq %rsp,%rbp\npushq %r15\npushq %r14\npushq %r13\npushq %r12\npushq %rbx\npushq %rax\npopq %rax\npopq %rbx\npopq %r12\npopq %r13\npopq %r14\npopq %r15\npopq %rbp", unroll=2)
t("call_frame", "callq _cl_frame", unroll=2)
# ---- shifts and rotates; setc keeps a flag live ----
t("shl64_cl_flags", "shlq %cl,%rax\nsetc %r8b\norq $1,%rax")
t("shl64_cl_dead", "shlq %cl,%rax\norq $1,%rax")
t("shl32_imm_flags", "shll $3,%eax\nsetc %r8b\norl $1,%eax")
t("shr16_imm_flags", "shrw $3,%ax\nsetc %r8b\norw $0x8001,%ax")
t("shr16_imm_dead", "shrw $3,%ax\norw $0x8001,%ax")
t("sar16_imm_flags", "sarw $3,%ax\nsetc %r8b\norw $0x4001,%ax")
t("shl16_imm_flags", "shlw $3,%ax\nsetc %r8b\norw $0x1001,%ax")
t("shl8_imm_flags", "shlb $1,%al\nsetc %r8b\norb $0x41,%al")
t("shr8_imm_flags", "shrb $1,%al\nsetc %r8b\norb $0x82,%al")
t("shl16_cl_flags", "shlw %cl,%ax\nsetc %r8b\norw $0x1001,%ax")
t("shr8_cl_flags", "shrb %cl,%al\nsetc %r8b\norb $0x84,%al")
t("shr8_cl_dead", "shrb %cl,%al\norb $0x84,%al")
t("shl16_mem_imm_flags", "shlw $1,(%r15)\nsetc %r8b\norw $0x4001,(%r15)")
t("rol32_imm_flags", "roll $5,%eax\nsetc %r8b")
t("rol64_cl_flags", "rolq %cl,%rax\nsetc %r8b")
t("ror16_imm_flags", "rorw $5,%ax\nsetc %r8b")
t("rol8_imm_flags", "rolb $3,%al\nsetc %r8b")
t("rol8_imm_dead", "rolb $3,%al\ntestl %ebx,%ebx")
t("rol16_cl_flags", "rolw %cl,%ax\nsetc %r8b")
t("rcl64_1", "rclq $1,%rax")
t("rcr64_1", "rcrq $1,%rax")
t("rcr32_cl", "rcrl %cl,%eax")
t("rcl64_imm", "rclq $7,%rax")
t("shld64_imm_flags", "shldq $7,%rbx,%rax\nsetc %r8b\norq $1,%rax")
t("shld64_imm_dead", "shldq $7,%rbx,%rax\norq $1,%rax")
t("shrd64_cl_flags", "shrdq %cl,%rbx,%rax\nsetc %r8b\nbtsq $62,%rax")
t("shrd32_imm_dead", "shrdl $7,%ebx,%eax\norl $0x40000000,%eax")
t("shld16_imm_flags", "shldw $3,%bx,%ax\nsetc %r8b\norw $1,%ax")
t("shld32_mem_cl", "shldl %cl,%ebx,(%r15)\norl $1,(%r15)")
# ---- multiply and divide ----
t("mul8", "movb $7,%al\nmulb %bl")
t("imul16_rr", "imulw %bx,%ax\norw $1,%ax")
t("mul16", "movw $700,%ax\nmulw %bx")
t("mul64", "movq %r9,%rax\nmulq %rbx")
t("imul64_rr", "imulq %rbx,%rax\norq $1,%rax")
t("div64_rdx0", "movq %r9,%rax\nxorl %edx,%edx\ndivq %rbx")
t("div64_128", "movq %r9,%rax\nmovl $3,%edx\ndivq %r10", setup="movabsq $0x7fffffffffffffff,%r10")
t("idiv64", "movq %r9,%rax\ncqto\nidivq %rbx")
t("div32", "movl %r9d,%eax\nxorl %edx,%edx\ndivl %ebx")
t("idiv32", "movl %r9d,%eax\ncltd\nidivl %ebx")
t("div16", "movw $1000,%ax\nxorl %edx,%edx\ndivw %bx")
t("div8", "movw $1000,%ax\ndivb %bl")
# ---- bits ----
t("bt_mem_reg", "btq %rbx,(%r15)\nadcq $0,%r8")
t("bts_mem_reg", "btsq %rbx,(%r15)")
t("lock_bts_mem", "lock btsq $3,(%r15)")
t("bt_reg_reg", "btq %rbx,%rax\nadcq $0,%r8")
t("bsf64", "bsfq %rbx,%rax")
t("bsr64", "bsrq %rbx,%rax")
t("popcnt64", "popcntq %rbx,%rax")
t("lzcnt64", "lzcntq %rbx,%rax")
t("tzcnt64", "tzcntq %rbx,%rax")
t("bswap64", "bswapq %rax")
t("movbe_load", "movbeq (%r15),%rax")
t("bmi_andn", "andnq %rbx,%rax,%rdx")
t("bmi_pdep", "pdepq %rbx,%rax,%rdx")
t("bmi_pext", "pextq %rbx,%rax,%rdx")
t("bmi_mulx", "mulxq %rbx,%r10,%r11")
t("bmi_shlx", "shlxq %rcx,%rbx,%rdx")
t("bmi_bextr", "bextrq %r10,%rax,%rdx", setup="movl $0x0804,%r10d")
t("bmi_blsr", "blsrq %rax,%rdx")
# ---- atomics ----
t("lock_add_mem", "lock addq $1,(%r15)")
t("lock_cmpxchg", "movq (%r15),%rax\nlock cmpxchgq %rbx,(%r15)")
t("lock_xadd", "lock xaddq %rdx,(%r15)")
t("xchg_mem", "xchgq %rax,(%r15)")
t("cmpxchg16b", "movq (%r15),%rax\nmovq 8(%r15),%rdx\nlock cmpxchg16b (%r15)")
# ---- flags ----
t("pushf_popf", "pushfq\npopfq")
t("pushf_pop", "pushfq\npopq %rdx")
t("lahf_sahf", "lahf\nsahf")
t("adc_chain4", "addq %rbx,%rax\nadcq %rbx,%rsi\nadcq %rbx,%rdx\nadcq %rbx,%rdi")
t("sbb_chain4", "subq %rbx,%rax\nsbbq %rbx,%rsi\nsbbq %rbx,%rdx\nsbbq %rbx,%rdi")
t("adc_inc_loop", "adcq %rbx,%rax\nincq %rdx")
t("sbb_self", "cmpq %rbx,%rax\nsbbl %edx,%edx")
t("setcc2", "cmpq %rbx,%rax\nsetl %r8b\nsetbe %r10b")
t("cmov", "cmpq %rbx,%rax\ncmovlq %rbx,%rdx")
t("test_setp", "testl %eax,%eax\nsetp %r8b")
t("cmp_jp", "cmpl %ebx,%eax\njp 9f\nincq %r8\n9:")
t("ucomisd_jp_jne", "ucomisd %xmm1,%xmm0\njp 9f\njne 9f\nincq %r8\n9:")
t("ucomisd_seta", "ucomisd %xmm1,%xmm0\nseta %r8b")
t("comisd_jb", "comisd %xmm1,%xmm0\njb 9f\nincq %r8\n9:")
t("ucomiss_setp", "ucomiss %xmm1,%xmm0\nsetp %r8b")
t("std_cld", "std\ncld")
# ---- strings and odd integer forms ----
t("repne_scasb_16", "leaq 0x200(%r15),%rdi\nmovl $64,%ecx\nxorl %eax,%eax\nrepne scasb", unroll=1)
t("repe_cmpsb_16", "leaq 0x200(%r15),%rsi\nleaq 0x200(%r13),%rdi\nmovl $16,%ecx\nrepe cmpsb", unroll=1)
t("rep_movsb_16", "leaq 0x240(%r15),%rsi\nleaq 0x240(%r13),%rdi\nmovl $16,%ecx\nrep movsb", unroll=1)
t("rep_movsb_256", "leaq 0x240(%r15),%rsi\nleaq 0x240(%r13),%rdi\nmovl $256,%ecx\nrep movsb", unroll=1)
t("rep_movsq_32", "leaq 0x240(%r15),%rsi\nleaq 0x240(%r13),%rdi\nmovl $32,%ecx\nrep movsq", unroll=1)
t("rep_stosb_16", "leaq 0x240(%r13),%rdi\nmovl $16,%ecx\nrep stosb", unroll=1)
t("rep_stosq_32", "leaq 0x240(%r13),%rdi\nmovl $32,%ecx\nrep stosq", unroll=1)
# Short runs, as older compilers write struct copies and small memsets: the bulk stub takes 32 bytes at a time, and these are what is left.
for n in (1, 3, 8, 32, 64):
    t(f"rep_movsb_{n}", f"leaq 0x240(%r15),%rsi\nleaq 0x240(%r13),%rdi\nmovl ${n},%ecx\nrep movsb", unroll=1)
    t(f"rep_stosb_{n}", f"leaq 0x240(%r13),%rdi\nmovl ${n},%ecx\nrep stosb", unroll=1)
for suffix in "wlq":
    for n in (1, 4, 8, 16):
        if (suffix, n) != ("q", 32):
            t(f"rep_movs{suffix}_{n}", f"leaq 0x240(%r15),%rsi\nleaq 0x240(%r13),%rdi\nmovl ${n},%ecx\nrep movs{suffix}", unroll=1)
            t(f"rep_stos{suffix}_{n}", f"leaq 0x240(%r13),%rdi\nmovl ${n},%ecx\nrep stos{suffix}", unroll=1)
t("rep_movsb_overlap_64", "leaq 0x240(%r13),%rsi\nleaq 0x241(%r13),%rdi\nmovl $64,%ecx\nrep movsb", unroll=1)
t("rep_movsb_back_16", "std\nleaq 0x24f(%r15),%rsi\nleaq 0x24f(%r13),%rdi\nmovl $16,%ecx\nrep movsb\ncld", unroll=1)
t("lodsb_stosb", "leaq 0x240(%r15),%rsi\nleaq 0x240(%r13),%rdi\nlodsb\nstosb")
t("movsb_single", "leaq 0x240(%r15),%rsi\nleaq 0x240(%r13),%rdi\nmovsb")
t("scasb_single", "leaq 0x200(%r15),%rdi\nscasb")
t("xlatb", "movb $3,%al\nxlatb", setup="leaq 0x240(%r15),%rbx")
t("enter_leave", "enter $32,$0\nleave")
t("loop", "movl $2,%ecx\n8:\nloop 8b")
t("jrcxz", "jrcxz 9f\nincq %r8\n9:")
t("pause", "pause")
t("mfence", "mfence")
t("lfence", "lfence")
t("clflush", "clflush (%r15)")
t("prefetcht0", "prefetcht0 (%r15)")
t("cpuid", "xorl %eax,%eax\ncpuid", unroll=1)
t("rdtsc", "rdtsc")
t("rdtscp", "rdtscp")
t("xgetbv", "xorl %ecx,%ecx\nxgetbv")
# ---- MXCSR, x87, MMX ----
t("stmxcsr", "stmxcsr 0x1a0(%r15)")
t("ldmxcsr", "ldmxcsr 0x1a0(%r15)", setup="stmxcsr 0x1a0(%r15)")
t("ldmxcsr_toggle", "ldmxcsr 0x1a4(%r15)\nldmxcsr 0x1a0(%r15)", setup="movl $0x1f80,0x1a0(%r15)\nmovl $0x9fc0,0x1a4(%r15)")  # flush modes on and off, as DSP code does
t("x87_fld_fstp_m64", "fldl 0x100(%r15)\nfstpl 0x108(%r15)")
t("x87_fld_fstp_m32", "flds 0x184(%r15)\nfstps 0x188(%r15)")
t("x87_fld_fstp_m80", "fldt 0x140(%r15)\nfstpt 0x160(%r15)")
t("x87_fld_fadd_fstp", "fldl 0x100(%r15)\nfaddl 0x110(%r15)\nfstpl 0x108(%r15)")
t("x87_fld_fmul_fstp", "fldl 0x100(%r15)\nfmull 0x110(%r15)\nfstpl 0x108(%r15)")
t("x87_fild_fistp", "fildl 0x180(%r15)\nfistpl 0x188(%r15)")
t("x87_fadd_st", "fadd %st(1),%st", setup="fldl 0x100(%r15)\nfldz", teardown=P2)
t("x87_fmul_st", "fmul %st(1),%st", setup="fld1\nfld1", teardown=P2)
t("x87_fxch", "fxch %st(1)", setup=X2, teardown=P2)
t("x87_fld_st_fstp", "fld %st(0)\nfstp %st(1)", setup="fld1", teardown="fstp %st(0)")
t("x87_fsqrt", "fldl 0x110(%r15)\nfsqrt\nfstpl 0x108(%r15)")
t("x87_fucomi", "fucomi %st(1),%st\nseta %r8b", setup=X2, teardown=P2)
t("x87_fnstsw_sahf", "fucom %st(1)\nfnstsw %ax\nsahf\nseta %r8b", setup=X2, teardown=P2)
t("x87_cast_trunc", "fldl 0x110(%r15)\nfnstcw 0x1a0(%r15)\nmovzwl 0x1a0(%r15),%eax\norl $0xc00,%eax\nmovw %ax,0x1a4(%r15)\nfldcw 0x1a4(%r15)\nfistpl 0x188(%r15)\nfldcw 0x1a0(%r15)", unroll=1)
t("x87_fisttp", "fldl 0x110(%r15)\nfisttpl 0x188(%r15)")
t("x87_fchs_fabs", "fchs\nfabs", setup="fld1", teardown="fstp %st(0)")
t("x87_fsin", "fldl 0x100(%r15)\nfsin\nfstpl 0x108(%r15)")
t("mmx_paddw", "movq 0x440(%r15),%mm0\npaddw %mm0,%mm0\nmovq %mm0,0x108(%r15)", teardown="emms")
t("mmx_emms", "emms")
t("fxsave_fxrstor", "fxsave64 0x800(%r15)\nfxrstor64 0x800(%r15)", unroll=1)
t("fxsave_only", "fxsave64 0x800(%r15)", unroll=1)
t("fxrstor_only", "fxrstor64 0x800(%r15)", setup="fxsave64 0x800(%r15)", unroll=1)
t("fxsave_fxrstor_32", "fxsave 0x800(%r15)\nfxrstor 0x800(%r15)", unroll=1)
# ---- SSE through SSE4.2, AES, CLMUL. xmm0-3 hold floats, xmm4-5 integers ----
t("sse_addps", "movaps %xmm0,%xmm2\naddps %xmm1,%xmm2")
t("sse_mulsd", "movaps %xmm0,%xmm2\nmulsd %xmm1,%xmm2")
t("sse_divsd", "movaps %xmm0,%xmm2\ndivsd %xmm1,%xmm2")
t("sse_sqrtsd", "sqrtsd %xmm1,%xmm2")
t("sse_minsd", "movaps %xmm0,%xmm2\nminsd %xmm1,%xmm2")
t("sse_cmpps", "movaps %xmm0,%xmm2\ncmpltps %xmm1,%xmm2")
t("sse_andnps", "movaps %xmm0,%xmm2\nandnps %xmm1,%xmm2")
t("sse_rsqrtps", "rsqrtps %xmm1,%xmm2")
t("sse_rcpps", "rcpps %xmm1,%xmm2")
# Each result read, so that neither translator can drop the three of four the rows above overwrite.
t("sse_rsqrtps_used", "rsqrtps %xmm1,%xmm2\npxor %xmm2,%xmm6")
t("sse_rcpps_used", "rcpps %xmm1,%xmm2\npxor %xmm2,%xmm6")
t("sse_rsqrtss_used", "rsqrtss %xmm1,%xmm2\npxor %xmm2,%xmm6")
t("sse_rcpss_used", "rcpss %xmm1,%xmm2\npxor %xmm2,%xmm6")
t("sse_cvtsd2si", "cvtsd2si %xmm1,%rax")
t("sse_cvttsd2si", "cvttsd2si %xmm1,%rax")
t("sse_cvtsi2sd", "cvtsi2sdq %rbx,%xmm2")
t("sse_cvtps2dq", "cvtps2dq %xmm1,%xmm2")
t("sse_cvtdq2ps", "cvtdq2ps %xmm4,%xmm2")
t("sse_cvtss2sd", "cvtss2sd %xmm1,%xmm2")
t("sse_movmskps", "movmskps %xmm1,%eax")
t("sse_pmovmskb", "pmovmskb %xmm4,%eax")
t("sse_pshufd", "pshufd $0x1b,%xmm4,%xmm6")
t("sse_pshuflw", "pshuflw $0x1b,%xmm4,%xmm6")
t("sse_pshufd_bcast", "pshufd $0x00,%xmm4,%xmm6")
t("sse_pshufd_swap", "pshufd $0x4e,%xmm4,%xmm6")
t("sse_pshufd_odd", "pshufd $0x27,%xmm4,%xmm6")
t("sse_pshufd_self", "pshufd $0x1b,%xmm6,%xmm6")
t("sse_pshufd_f5", "pshufd $0xf5,%xmm4,%xmm6")
t("sse_pshuflw_alpha", "pshuflw $0xff,%xmm4,%xmm6")
t("sse_pshufhw_alpha", "pshufhw $0xff,%xmm4,%xmm6")
t("sse_pshufhw_odd", "pshufhw $0x27,%xmm4,%xmm6")
t("sse_shufps_bcast", "movaps %xmm0,%xmm2\nshufps $0x00,%xmm2,%xmm2")
t("sse_shufps_88", "movaps %xmm0,%xmm2\nshufps $0x88,%xmm1,%xmm2")
t("sse_shufps_odd", "movaps %xmm0,%xmm2\nshufps $0x93,%xmm1,%xmm2")
t("sse_shufps_chain", "shufps $0x1b,%xmm2,%xmm2")
t("sse_cvttss2si", "cvttss2si %xmm1,%eax")
t("sse_cvtss2si", "cvtss2si %xmm1,%eax")
t("sse_cvttsd2si_32", "cvttsd2si %xmm1,%eax")
t("sse_shufps", "movaps %xmm0,%xmm2\nshufps $0x1b,%xmm1,%xmm2")
t("sse_pmaddwd", "movdqa %xmm4,%xmm6\npmaddwd %xmm5,%xmm6")
t("sse_psadbw", "movdqa %xmm4,%xmm6\npsadbw %xmm5,%xmm6")
t("sse_pmulhw", "movdqa %xmm4,%xmm6\npmulhw %xmm5,%xmm6")
t("sse_pmuludq", "movdqa %xmm4,%xmm6\npmuludq %xmm5,%xmm6")
t("sse_packuswb", "movdqa %xmm4,%xmm6\npackuswb %xmm5,%xmm6")
t("sse_punpcklbw", "movdqa %xmm4,%xmm6\npunpcklbw %xmm5,%xmm6")
t("sse_pcmpeqb", "movdqa %xmm4,%xmm6\npcmpeqb %xmm5,%xmm6")
t("sse_psllq_imm", "movdqa %xmm4,%xmm6\npsllq $7,%xmm6")
t("sse_psllq_xmm", "movdqa %xmm4,%xmm6\npsllq %xmm7,%xmm6", setup="movl $7,%eax\nmovd %eax,%xmm7")
t("sse_psrldq", "movdqa %xmm4,%xmm6\npsrldq $3,%xmm6")
t("sse_paddusb", "movdqa %xmm4,%xmm6\npaddusb %xmm5,%xmm6")
t("sse_pavgb", "movdqa %xmm4,%xmm6\npavgb %xmm5,%xmm6")
t("sse_movntdq", "movntdq %xmm4,0x800(%r15)")
t("sse_movdqu_ls", "movdqu 0x441(%r15),%xmm6\nmovdqu %xmm6,0x801(%r15)")
t("sse_movq_gpr", "movq %xmm4,%rax\nmovq %rax,%xmm6")
t("sse_pextrw", "pextrw $3,%xmm4,%eax")
t("sse_pinsrw", "pinsrw $3,%ebx,%xmm6")
t("sse3_haddps", "movaps %xmm0,%xmm2\nhaddps %xmm1,%xmm2")
t("sse3_movddup", "movddup %xmm1,%xmm2")
t("ssse3_pshufb", "movdqa %xmm4,%xmm6\npshufb %xmm5,%xmm6")
t("ssse3_palignr", "movdqa %xmm4,%xmm6\npalignr $5,%xmm5,%xmm6")
t("ssse3_pabsb", "pabsb %xmm4,%xmm6")
t("ssse3_phaddw", "movdqa %xmm4,%xmm6\nphaddw %xmm5,%xmm6")
t("ssse3_pmulhrsw", "movdqa %xmm4,%xmm6\npmulhrsw %xmm5,%xmm6")
t("ssse3_psignb", "movdqa %xmm4,%xmm6\npsignb %xmm5,%xmm6")
t("ssse3_pmaddubsw", "movdqa %xmm4,%xmm6\npmaddubsw %xmm5,%xmm6")
t("sse41_pmulld", "movdqa %xmm4,%xmm6\npmulld %xmm5,%xmm6")
t("sse41_ptest", "ptest %xmm5,%xmm4\nsetz %r8b")
t("sse41_roundsd", "roundsd $1,%xmm1,%xmm2")
t("sse41_roundps", "roundps $0,%xmm1,%xmm2")
t("sse41_dpps", "movaps %xmm0,%xmm2\ndpps $0xf1,%xmm1,%xmm2")
t("sse41_pextrq", "pextrq $1,%xmm4,%rax")
t("sse41_pinsrq", "pinsrq $1,%rbx,%xmm6")
t("sse41_pextrb", "pextrb $5,%xmm4,%eax")
t("sse41_insertps", "movaps %xmm0,%xmm2\ninsertps $0x10,%xmm1,%xmm2")
t("sse41_blendvps", "movaps %xmm1,%xmm2\nblendvps %xmm0,%xmm3,%xmm2")
t("sse41_pblendw", "movdqa %xmm4,%xmm6\npblendw $0x5a,%xmm5,%xmm6")
t("sse41_pminsd", "movdqa %xmm4,%xmm6\npminsd %xmm5,%xmm6")
t("sse41_pmovzxbw", "pmovzxbw %xmm4,%xmm6")
t("sse41_pmovsxdq", "pmovsxdq %xmm4,%xmm6")
t("sse41_packusdw", "movdqa %xmm4,%xmm6\npackusdw %xmm5,%xmm6")
t("sse41_pcmpeqq", "movdqa %xmm4,%xmm6\npcmpeqq %xmm5,%xmm6")
t("sse41_phminposuw", "phminposuw %xmm4,%xmm6")
t("sse41_mpsadbw", "movdqa %xmm4,%xmm6\nmpsadbw $2,%xmm5,%xmm6")
t("sse41_pmuldq", "movdqa %xmm4,%xmm6\npmuldq %xmm5,%xmm6")
t("sse42_pcmpgtq", "movdqa %xmm4,%xmm6\npcmpgtq %xmm5,%xmm6")
t("sse42_pcmpistri", "pcmpistri $0x0c,%xmm5,%xmm4")
t("sse42_pcmpistrm", "pcmpistrm $0x0c,%xmm5,%xmm4", setup="movdqa %xmm0,%xmm8", teardown="")
t("sse42_pcmpestri", "movl $16,%eax\nmovl $16,%edx\npcmpestri $0x0c,%xmm5,%xmm4")
t("sse42_crc32q", "crc32q %rbx,%rax")
t("sse42_crc32b", "crc32b %bl,%eax")
t("aes_aesenc", "aesenc %xmm5,%xmm6")
t("aes_aesdec", "aesdec %xmm5,%xmm6")
t("aes_aesenclast", "aesenclast %xmm5,%xmm6")
t("aes_aesimc", "aesimc %xmm5,%xmm6")
t("aes_keygenassist", "aeskeygenassist $1,%xmm4,%xmm6")
t("pclmulqdq", "movdqa %xmm4,%xmm6\npclmulqdq $0x11,%xmm5,%xmm6")
# ---- AVX, AVX2, FMA, F16C ----
for name, body in [
    ("avx_vaddps_ymm", "vaddps %ymm1,%ymm0,%ymm2"),
    ("avx_vaddps_xmm", "vaddps %xmm1,%xmm0,%xmm2"),
    ("avx_vaddsd", "vaddsd %xmm1,%xmm0,%xmm2"),
    ("avx_vmulpd_ymm", "vmulpd %ymm1,%ymm0,%ymm2"),
    ("avx_vdivps_ymm", "vdivps %ymm1,%ymm0,%ymm2"),
    ("avx_vsqrtps_ymm", "vsqrtps %ymm1,%ymm2"),
    ("avx_vmovups_ls_ymm", "vmovups 0x400(%r15),%ymm2\nvmovups %ymm2,0x800(%r15)"),
    ("avx_vmovaps_rr_ymm", "vmovaps %ymm1,%ymm2"),
    ("avx_vxorps_ymm", "vxorps %ymm1,%ymm0,%ymm2"),
    ("avx_vcmpps_ymm", "vcmpltps %ymm1,%ymm0,%ymm2"),
    ("avx_vblendvps_ymm", "vblendvps %ymm0,%ymm1,%ymm0,%ymm2"),
    ("avx_vbroadcastss", "vbroadcastss 0x184(%r15),%ymm2"),
    ("avx_vperm2f128", "vperm2f128 $0x21,%ymm1,%ymm0,%ymm2"),
    ("avx_vextractf128", "vextractf128 $1,%ymm0,%xmm2"),
    ("avx_vinsertf128", "vinsertf128 $1,%xmm1,%ymm0,%ymm2"),
    ("avx_vshufps_ymm", "vshufps $0x1b,%ymm1,%ymm0,%ymm2"),
    ("avx_vpermilps_ymm", "vpermilps $0x1b,%ymm0,%ymm2"),
    ("avx_vcvtdq2ps_ymm", "vcvtdq2ps %ymm4,%ymm2"),
    ("avx_vcvtps2dq_ymm", "vcvtps2dq %ymm1,%ymm2"),
    ("avx_vmovmskps_ymm", "vmovmskps %ymm0,%eax"),
    ("avx_vptest_ymm", "vptest %ymm5,%ymm4\nsetz %r8b"),
    ("avx_vzeroupper", "vzeroupper"),
    ("fma_vfmadd231ps_ymm", "vfmadd231ps %ymm1,%ymm0,%ymm2"),
    ("fma_vfmadd231sd", "vfmadd231sd %xmm1,%xmm0,%xmm2"),
    ("avx2_vpaddd_ymm", "vpaddd %ymm5,%ymm4,%ymm6"),
    ("avx2_vpmulld_ymm", "vpmulld %ymm5,%ymm4,%ymm6"),
    ("avx2_vpshufb_ymm", "vpshufb %ymm5,%ymm4,%ymm6"),
    ("avx2_vpermd", "vpermd %ymm4,%ymm5,%ymm6"),
    ("avx2_vpermq", "vpermq $0x1b,%ymm4,%ymm6"),
    ("avx2_vperm2i128", "vperm2i128 $0x21,%ymm5,%ymm4,%ymm6"),
    ("avx2_vextracti128", "vextracti128 $1,%ymm4,%xmm6"),
    ("avx2_vinserti128", "vinserti128 $1,%xmm5,%ymm4,%ymm6"),
    ("avx2_vpbroadcastd", "vpbroadcastd %xmm4,%ymm6"),
    ("avx2_vpsllvd", "vpsllvd %ymm5,%ymm4,%ymm6"),
    ("avx2_vpsrlq_imm", "vpsrlq $7,%ymm4,%ymm6"),
    ("avx2_vpcmpeqb", "vpcmpeqb %ymm5,%ymm4,%ymm6"),
    ("avx2_vpmovmskb", "vpmovmskb %ymm4,%eax"),
    ("avx2_vpackuswb", "vpackuswb %ymm5,%ymm4,%ymm6"),
    ("avx2_vpunpcklbw", "vpunpcklbw %ymm5,%ymm4,%ymm6"),
    ("avx2_vpmaddwd", "vpmaddwd %ymm5,%ymm4,%ymm6"),
    ("avx2_vpalignr", "vpalignr $5,%ymm5,%ymm4,%ymm6"),
    ("avx2_vpblendd", "vpblendd $0x5a,%ymm5,%ymm4,%ymm6"),
    ("avx2_vpmovzxbw", "vpmovzxbw %xmm4,%ymm6"),
    ("avx2_vpgatherdd", "vpcmpeqd %ymm7,%ymm7,%ymm7\nvpgatherdd %ymm7,0x400(%r15,%ymm5,4),%ymm6"),
    ("f16c_vcvtph2ps", "vcvtph2ps %xmm4,%ymm6"),
]:
    t(name, body, setup=AVX, teardown="vzeroupper")


def generate():
    s = [".text", ".globl _cl_nop", "_cl_nop:", "    ret", ".globl _cl_frame", ".p2align 4", "_cl_frame:", "    pushq %rbp", "    movq %rsp,%rbp", "    pushq %r15", "    pushq %r14", "    pushq %rbx", "    pushq %rax", "    movq %rdi,%rax", "    popq %rax", "    popq %rbx", "    popq %r14", "    popq %r15", "    popq %rbp", "    ret"]
    c = ['#include "flatlibc.h"', "typedef void (*fn)(unsigned long);", "unsigned char cl_buf[16384] __attribute__((aligned(64)));"]
    for name, body, setup, teardown, unroll in T:
        s += [f".globl _cl_{name}", ".p2align 4", f"_cl_{name}:"]
        s += ["    pushq %rbx", "    pushq %rbp", "    pushq %r12", "    pushq %r13", "    pushq %r14", "    pushq %r15", "    subq $8,%rsp"]
        s += ["    movq %rdi,%r14", "    leaq _cl_buf(%rip),%r15", "    leaq 0x1000(%r15),%r13"]
        s += ["    movabsq $0x123456789abcdef1,%rax", "    movl $7,%ebx", "    movl $3,%ecx", "    xorl %edx,%edx", "    movl $1000003,%r9d"]
        s += ["    movl $5,%esi", "    movl $9,%edi", "    xorl %r8d,%r8d"]
        s += ["    movups 0x400(%r15),%xmm0", "    movups 0x410(%r15),%xmm1", "    movups 0x420(%r15),%xmm2", "    movups 0x430(%r15),%xmm3"]
        s += ["    movdqu 0x440(%r15),%xmm4", "    movdqu 0x480(%r15),%xmm5", "    movdqa %xmm4,%xmm6"]
        s += ["    " + l for l in setup.split("\n") if l]
        s += [".p2align 4", "1:"]
        for _ in range(unroll):
            s += ["    " + l if not l.endswith(":") else l for l in body.split("\n")]
        s += ["    subq $1,%r14", "    jnz 1b"]  # not dec: it keeps CF, and a loop of vector instructions then carries the flags round
        s += ["    " + l for l in teardown.split("\n") if l]
        s += ["    addq $8,%rsp", "    popq %r15", "    popq %r14", "    popq %r13", "    popq %r12", "    popq %rbp", "    popq %rbx", "    ret"]
        c.append(f"void cl_{name}(unsigned long);")
    c.append("static const struct { fn f; const char *name; unsigned unroll; } table[] = {")
    c += [f'    {{cl_{name}, "{name}", {unroll}}},' for name, _, _, _, unroll in T]
    c.append("};")
    c.append(r"""
static void fill(void) {
    for (int i = 0; i < 16384; i++) cl_buf[i] = 0;
    for (int half = 0; half < 2; half++) {
        unsigned char *b = cl_buf + half * 0x1000;
        for (int i = 0; i < 8; i++) ((uint64_t *)b)[i] = 0x0123456789abcdefULL * (i + 3);
        *(double *)(b + 0x100) = 1.5;
        *(double *)(b + 0x110) = 2.25;
        *(uint64_t *)(b + 0x140) = 0xC000000000000000ULL; // 1.5 as an 80-bit value
        *(uint16_t *)(b + 0x148) = 0x3FFF;
        *(int *)(b + 0x180) = 12345;
        *(float *)(b + 0x184) = 1.5f;
        for (int i = 0; i < 64; i++) b[0x200 + i] = i == 15 ? 0 : 'a';
        for (int i = 0; i < 256; i++) b[0x240 + i] = (unsigned char)(i * 7 + 1);
        for (int i = 0; i < 16; i++) ((float *)(b + 0x400))[i] = 1.0f + i * 0.25f;
        for (int i = 0; i < 64; i++) b[0x440 + i] = (unsigned char)(i * 13 + 5);
        for (int i = 0; i < 16; i++) ((int *)(b + 0x480))[i] = i & 7;
    }
}
static long now(void) {
    struct timeval t;
    gettimeofday(&t, 0);
    return t.tv_sec * 1000000L + t.tv_usec;
}
// a0: n+1 runs only form n. Prints picoseconds per body, best of three.
int flat_main(unsigned long a0, unsigned long a1) {
    for (unsigned long i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (a0 && i != a0 - 1) continue;
        fill();
        table[i].f(500);
        unsigned long n = 2000;
        long us;
        for (;;) {
            long t0 = now();
            table[i].f(n);
            us = now() - t0;
            if (us >= 20000 || n >= (1UL << 28)) break;
            n *= us < 2000 ? 8 : 2;
        }
        for (int r = 0; r < 2; r++) {
            fill();
            long t0 = now();
            table[i].f(n);
            long u = now() - t0;
            if (u < us) us = u;
        }
        printf("%s %lu\n", table[i].name, (unsigned long)us * 1000000UL / (n * table[i].unroll));
    }
    return 0;
}
""")
    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, "cliffs.s"), "w").write("\n".join(s) + "\n")
    open(os.path.join(out, "cliffs.c"), "w").write("\n".join(c) + "\n")


def build():
    flags = "-target x86_64-apple-macos10.9 -march=x86-64 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions -mno-red-zone -Wno-incompatible-library-redeclaration -Wno-format".split()
    x86 = os.path.join(here, "x86")
    run = lambda *a: subprocess.run(a, check=True)
    run("clang", *flags, "-I" + x86, "-c", os.path.join(out, "cliffs.c"), "-o", os.path.join(out, "cliffs.o"))
    run("clang", "-target", "x86_64-apple-macos10.9", "-c", os.path.join(out, "cliffs.s"), "-o", os.path.join(out, "cliffs_s.o"))
    run("ld", "-arch", "x86_64", "-preload", "-e", "_flat_start", "-no_uuid", "-pagezero_size", "0", "-segaddr", "__TEXT", "0x100000000000",
        "-segaddr", "__DATA", "0x100010000000", "-o", os.path.join(out, "cliffs"), os.path.join(out, "cliffs.o"), os.path.join(out, "cliffs_s.o"),
        os.path.join(images, "flatlibc.o"))


def one(cmd, env=None):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=40, env={**os.environ, **(env or {})})
    except subprocess.TimeoutExpired:
        return None, "timeout"
    for line in r.stdout.splitlines():
        p = line.split()
        if len(p) == 2 and p[1].isdigit():
            return int(p[1]) / 1000.0, ""
    err = (r.stderr.strip().splitlines() or ["rc %d" % r.returncode])[-1]
    return None, err[:60]


def main():
    generate()
    build()
    image = os.path.join(out, "cliffs")
    want = sys.argv[1:]
    rows = []
    for i, (name, *_rest) in enumerate(T):
        if want and not any(w in name for w in want):
            continue
        e, ee = one([engine, image, str(i + 1)])
        r, re_ = one(["arch", "-x86_64", os.path.join(images, "flatrun"), image, str(i + 1)])
        rows.append((name, e, r, ee, re_))
    rows.sort(key=lambda x: -(x[1] / x[2]) if x[1] and x[2] else (1 if x[1] is None else 0))
    print(f"{'form':28} {'engine ns':>10} {'rosetta ns':>10} {'ratio':>7}")
    for name, e, r, ee, re_ in rows:
        es = f"{e:10.2f}" if e is not None else f"{'-':>10}"
        rs = f"{r:10.2f}" if r is not None else f"{'-':>10}"
        ratio = f"{e / r:7.2f}" if e and r else f"{'':7}"
        note = (" engine: " + ee if ee else "") + (" rosetta: " + re_ if re_ else "")
        print(f"{name:28} {es} {rs} {ratio}{note}")


if __name__ == "__main__":
    main()
