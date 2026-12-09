// x87: memory operands move at EL0, so faults take the ordinary shadow/device
// path. Normal exact loads can widen inline; other operations use the monitor.
// Nothing commits before the last access that can fault. A store gets its value
// and new state word from the monitor, writes memory, then writes the word.
#include <stddef.h>
#include "tr_internal.h"

// Forward branches: point one at the current position, whatever its form (b, b.cond/cbz, tbz).
static void x87_land(u32 *at) {
    u32 words = (u32)(tr_cc - at), op = *at;
    if ((op & 0x7C000000u) == 0x14000000u) *at |= words & 0x3FFFFFFu;
    else if ((op & 0x7E000000u) == 0x36000000u) *at |= (words & 0x3FFFu) << 5;
    else *at |= (words & 0x7FFFFu) << 5;
}

enum { NONE, LOAD16, LOAD32, LOAD64, LOAD80, AREA_READ, AREA_WRITE, STORE16, STORE32, STORE64, STORE80 };

static int mem_kind(int esc, int reg) {
    static const u8 table[8][8] = {
        {LOAD32, LOAD32, LOAD32, LOAD32, LOAD32, LOAD32, LOAD32, LOAD32}, // D8
        {LOAD32, NONE, STORE32, STORE32, AREA_READ, LOAD16, AREA_WRITE, STORE16}, // D9
        {LOAD32, LOAD32, LOAD32, LOAD32, LOAD32, LOAD32, LOAD32, LOAD32}, // DA
        {LOAD32, STORE32, STORE32, STORE32, NONE, LOAD80, NONE, STORE80}, // DB
        {LOAD64, LOAD64, LOAD64, LOAD64, LOAD64, LOAD64, LOAD64, LOAD64}, // DC
        {LOAD64, STORE64, STORE64, STORE64, AREA_READ, NONE, AREA_WRITE, STORE16}, // DD
        {LOAD16, LOAD16, LOAD16, LOAD16, LOAD16, LOAD16, LOAD16, LOAD16}, // DE
        {LOAD16, STORE16, STORE16, STORE16, LOAD80, LOAD64, STORE80, STORE64}, // DF
    };
    return table[esc][reg];
}

static void call_monitor(const Insn *in) {
    svc(SVC_X87);
    E((u32)(in->sub == 8 ? 0xFFFF : in->sub << 8 | in->opc) | (u32)in->seg << 16 | (in->pfx == 0x66 ? 1u << 18 : 0));
    E((u32)in->rip);
    E((u32)(in->rip >> 32));
}

// A normal binary32/64 load widens EXACTLY to x87's existing 80-bit format.
// Avoid an EL0 -> EL1 service for this common case, not x87 precision or
// exception checks. All operand accesses precede these stores. Special values,
// full stacks, pending/unmasked exceptions and CR0.EM/TS retain x87_op.
// raw80: fld m80 (S0 significand, S1 sign and exponent). The monitor pushes those ten bytes unchanged, whatever they
// encode, so only the stack and mode checks apply. integer: fild of that many bytes, which from_int makes exact
// whatever they hold.
static void load_inline(const Insn *in, bool raw80, int integer) {
    int fraction = in->sub == 1 ? 23 : 52, exponent = in->sub == 1 ? 8 : 11;
    u32 *slow[6];
    unsigned slows = raw80 || integer ? 4 : 6;
    if (raw80)
        mov_reg(0, S4, S1);
    ldst(1, 8, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, cr0)});
    movimm(S5, 0xC);
    logic_reg(1, 0, 0, S1, S1, S5);
    slow[0]=tr_cc; cbz(1, 1, S1, 0);
    ldst(1, 2, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcw)});
    movimm(S5, 0x3F);
    logic_reg(0, 0, 0, S1, S1, S5);
    logic_reg(0, 2, 0, S1, S1, S5);
    slow[1]=tr_cc; cbz(1, 0, S1, 0);
    ldst(1, 4, S3, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fp_top)});
    slow[2]=tr_cc; tbz(1, S3, 23, 0); // FSW.ES, not a condition-code flag
    add_imm(0, 1, 0, S2, S3, 1);
    ubfx(0, S2, S2, 0, 3);
    movimm(S1, 1);
    var_shift(0, 0, S1, S1, S2);
    lsl_imm(0, S1, S1, 8);
    logic_reg(0, 0, 0, S5, S3, S1);
    slow[3]=tr_cc; cbz(1, 0, S5, 0);
    if (integer) {
        if (integer < 8)
            sbfx(1, S0, S0, 0, integer * 8);
        asr_imm(1, S5, S0, 63); // the magnitude, normalised, with 16383 + 63 - clz for its exponent
        logic_reg(1, 2, 0, S0, S0, S5);
        add_reg(1, 1, 0, S0, S0, S5, 0);
        clz(1, S4, S0);
        var_shift(1, 0, S0, S0, S4);
        add_reg(0, 1, 0, S4, XZR, S4, 0);
        add_imm_sh(0, 0, 0, S4, S4, 4, 1);
        add_imm(0, 0, 0, S4, S4, 62);
        bfi(0, S4, S5, 15, 1);
        u32 *nonzero=tr_cc; cbz(1, 1, S0, 0);
        movimm(S4, 0); // zero is all zeros
        x87_land(nonzero);
    } else if (!raw80) {
    ubfx(1, S4, S0, fraction, exponent);
    slow[4]=tr_cc; cbz(0, 0, S4, 0);
    movimm(S5, (1u<<exponent)-1);
    logic_reg(0, 2, 0, S5, S5, S4);
    slow[5]=tr_cc; cbz(0, 0, S5, 0);

    // Sign/exponent and significand use only integer operations: host FPCR,
    // MXCSR and x87 rounding/precision modes cannot affect widening.
    movimm(S5, 16383-((1<<(exponent-1))-1));
    add_reg(0, 0, 0, S4, S4, S5, 0);
    ubfx(1, S5, S0, fraction+exponent, 1);
    bfi(0, S4, S5, 15, 1);
    lsl_imm(1, S0, S0, 63-fraction);
    movimm(S5, 1ULL<<63);
    logic_reg(1, 1, 0, S0, S0, S5);
    }
    add_reg(1, 0, 0, S5, CTX, S2, 3);
    ldst(0, 8, S0, (Addr){.base=S5,.imm=offsetof(EngineCtx, mm)});
    add_reg(1, 0, 0, S5, CTX, S2, 1);
    ldst(0, 2, S4, (Addr){.base=S5,.imm=offsetof(EngineCtx, fp_exp)});
    movimm(S0, in->sub<<8 | in->opc);
    ldst(0, 2, S0, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fop)});
    movimm(S0, in->rip);
    ldst(0, 8, S0, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fip)});
    ldst(1, 2, S0, (Addr){.base=CTX,.imm=offsetof(EngineCtx, seg_sel)+2});
    ldst(0, 2, S0, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcs)});
    ldst(0, 8, AD, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fdp)});
    int segment=in->seg==1 ? 4 : in->seg==2 ? 5 : 3;
    ldst(1, 2, S0, (Addr){.base=CTX,.imm=offsetof(EngineCtx, seg_sel)+segment*2});
    ldst(0, 2, S0, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fds)});
    movimm(S0, (1u<<25)|7); // clear C1 and replace TOP; preserve every other flag
    logic_reg(0, 0, 1, S3, S3, S0);
    logic_reg(0, 1, 0, S3, S3, S2);
    logic_reg(0, 1, 0, S3, S3, S1);
    ldst(0, 4, S3, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fp_top)});
    u32 *done=tr_cc; b_rel(0);
    for(unsigned i=0;i<slows;i++)*slow[i]|=(u32)(tr_cc-slow[i])<<5;
    call_monitor(in);
    *done|=(u32)(tr_cc-done);
}

// fst/fstp m32 and m64 and fstp m80 without the monitor: modes as for loads, ST0 valid, and for m32 and m64 a
// normal value whose exponent the format holds, rounded to nearest as to_fp does with its PE and C1. Every i386
// function returning a float or double ends in one. Leaves S0 (and S1 for m80) the value and S3 the state word,
// as the monitor does; returns the branch over the monitor call to patch.
static u32 *store_inline(const Insn *in, bool m80, bool pop) {
    int fraction = in->sub == 1 ? 23 : 52, exponent = in->sub == 1 ? 8 : 11, drop = 63 - fraction;
    u32 *slow[12];
    unsigned n = 0;
    ldst(1, 8, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, cr0)});
    movimm(S5, 0xC);
    logic_reg(1, 0, 0, S1, S1, S5);
    slow[n++]=tr_cc; cbz(1, 1, S1, 0);
    ldst(1, 2, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcw)});
    movimm(S5, 0xC3F); // every exception masked and RC to nearest
    logic_reg(0, 0, 0, S1, S1, S5);
    movimm(S5, 0x3F);
    logic_reg(0, 2, 0, S1, S1, S5);
    slow[n++]=tr_cc; cbz(1, 0, S1, 0);
    ldst(1, 4, S3, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fp_top)});
    slow[n++]=tr_cc; tbz(1, S3, 23, 0); // FSW.ES
    ubfx(0, S2, S3, 0, 3); // TOP: ST0's physical register
    movimm(S1, 1);
    var_shift(0, 0, S1, S1, S2);
    lsl_imm(0, S1, S1, 8);
    logic_reg(0, 0, 0, S5, S3, S1);
    slow[n++]=tr_cc; cbz(0, 0, S5, 0); // empty: underflow
    add_reg(1, 0, 0, S5, CTX, S2, 3);
    ldst(1, 8, S0, (Addr){.base=S5,.imm=offsetof(EngineCtx, mm)});
    add_reg(1, 0, 0, S5, CTX, S2, 1);
    ldst(1, 2, S4, (Addr){.base=S5,.imm=offsetof(EngineCtx, fp_exp)});
    if (!m80) {
        slow[n++]=tr_cc; tbz(0, S0, 63, 0); // unnormal, denormal, zero, pseudo forms
        // Exponent within the format's normal range, one short of the top so that rounding up cannot overflow,
        // without touching NZCV (guest EFLAGS): for binary64, e-15361 below 2048 and below 2045.
        ubfx(0, S5, S4, 0, 15);
        movimm(S1, 16383-((1<<(exponent-1))-2));
        add_reg(0, 1, 0, S5, S5, S1, 0);
        lsr_imm(0, S1, S5, exponent);
        slow[n++]=tr_cc; cbz(1, 0, S1, 0);
        add_imm(0, 0, 0, S1, S5, 3);
        lsr_imm(0, S1, S1, exponent);
        slow[n++]=tr_cc; cbz(1, 0, S1, 0);
        // Round the 64-bit significand to the format's bits, ties to even, as to_fp does under RC nearest.
        // S4 ends as the flags: bit 0 inexact (PE), bit 1 rounded up (C1).
        ubfx(1, S1, S0, 0, drop); // dropped bits
        lsl_imm(1, S0, S0, 1);
        lsr_imm(1, S0, S0, drop+1); // the fraction
        u32 *exact=tr_cc; cbz(0, 1, S1, 0);
        u32 *noinc=tr_cc; tbz(0, S1, drop-1, 0); // below one half
        ubfx(1, S1, S1, 0, drop-1);
        u32 *inc1=tr_cc; cbz(1, 1, S1, 0); // above one half
        u32 *noinc2=tr_cc; tbz(0, S0, 0, 0); // exactly one half, even: stays
        x87_land(inc1);
        add_imm(1, 0, 0, S0, S0, 1);
        u32 *nocarry=tr_cc; tbz(0, S0, fraction, 0);
        movimm(S1, 1ULL<<fraction);
        logic_reg(1, 0, 1, S0, S0, S1);
        add_imm(0, 0, 0, S5, S5, 1);
        x87_land(nocarry);
        movimm(S1, 3);
        u32 *packed=tr_cc; b_rel(0);
        x87_land(noinc); x87_land(noinc2);
        movimm(S1, 1);
        u32 *packed2=tr_cc; b_rel(0);
        x87_land(exact);
        movimm(S1, 0);
        x87_land(packed); x87_land(packed2);
        add_imm(0, 0, 0, S5, S5, 1);
        bfi(1, S0, S5, fraction, exponent);
        ubfx(0, S5, S4, 15, 1);
        bfi(1, S0, S5, fraction+exponent, 1);
        mov_reg(0, S4, S1);
    }
    movimm(S5, 1u<<25); // C1
    logic_reg(0, 0, 1, S3, S3, S5);
    if (!m80) {
        ubfx(0, S5, S4, 0, 1);
        logic_sh(0, 1, 0, S3, S3, S5, 0, 21); // FSW.PE
        ubfx(0, S5, S4, 1, 1);
        logic_sh(0, 1, 0, S3, S3, S5, 0, 25); // FSW.C1: rounded up
    }
    if (pop) {
        movimm(S5, 1);
        var_shift(0, 0, S5, S5, S2);
        lsl_imm(0, S5, S5, 8);
        logic_reg(0, 0, 1, S3, S3, S5);
        add_imm(0, 0, 0, S2, S2, 1);
        ubfx(0, S2, S2, 0, 3);
        movimm(S5, 7);
        logic_reg(0, 0, 1, S3, S3, S5);
        logic_reg(0, 1, 0, S3, S3, S2);
    }
    movimm(S5, in->sub<<8 | in->opc);
    ldst(0, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fop)});
    movimm(S5, in->rip);
    ldst(0, 8, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fip)});
    ldst(1, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, seg_sel)+2});
    ldst(0, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcs)});
    ldst(0, 8, AD, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fdp)});
    int segment=in->seg==1 ? 4 : in->seg==2 ? 5 : 3;
    ldst(1, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, seg_sel)+segment*2});
    ldst(0, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fds)});
    if (m80)
        mov_reg(0, S1, S4);
    u32 *done=tr_cc; b_rel(0);
    for(unsigned i=0;i<n;i++) {
        bool test=(*slow[i]&0x7E000000u)==0x36000000u; // tbz/tbnz: imm14
        *slow[i]|=((u32)(tr_cc-slow[i])&(test?0x3FFFu:0x7FFFFu))<<5;
    }
    return done;
}

// frndint of a normal, finite ST0 under RC nearest with every exception masked and none pending, as f_rndint
// does: integral values unchanged, otherwise round half to even, PE, and C1 when rounded up. libm floor starts
// with one. Anything else takes the monitor. No flag-setting instruction: guest EFLAGS live in NZCV.
static u32 *rndint_inline(const Insn *in) {
    u32 *slow[9];
    unsigned n = 0;
    ldst(1, 8, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, cr0)});
    movimm(S5, 0xC);
    logic_reg(1, 0, 0, S1, S1, S5);
    slow[n++]=tr_cc; cbz(1, 1, S1, 0);
    ldst(1, 2, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcw)});
    movimm(S5, 0xC3F);
    logic_reg(0, 0, 0, S1, S1, S5);
    movimm(S5, 0x3F);
    logic_reg(0, 2, 0, S1, S1, S5);
    slow[n++]=tr_cc; cbz(1, 0, S1, 0);
    ldst(1, 4, S3, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fp_top)});
    slow[n++]=tr_cc; tbz(1, S3, 23, 0); // FSW.ES
    ubfx(0, S2, S3, 0, 3);
    movimm(S1, 1);
    var_shift(0, 0, S1, S1, S2);
    lsl_imm(0, S1, S1, 8);
    logic_reg(0, 0, 0, S5, S3, S1);
    slow[n++]=tr_cc; cbz(0, 0, S5, 0); // empty
    add_reg(1, 0, 0, S5, CTX, S2, 3);
    ldst(1, 8, S0, (Addr){.base=S5,.imm=offsetof(EngineCtx, mm)});
    add_reg(1, 0, 0, S5, CTX, S2, 1);
    ldst(1, 2, S4, (Addr){.base=S5,.imm=offsetof(EngineCtx, fp_exp)});
    slow[n++]=tr_cc; tbz(0, S0, 63, 0); // zero, denormal, unnormal, pseudo forms
    ubfx(0, S5, S4, 0, 15);
    slow[n++]=tr_cc; cbz(0, 0, S5, 0); // pseudo-denormal: DE
    add_imm(0, 0, 0, S1, S5, 1);
    slow[n++]=tr_cc; tbz(1, S1, 15, 0); // infinity, NaN
    // From here on it is ours. Clear C1; PE and C1 are ORed into S3 as decided. S0 and S5 end as the new
    // significand and sign-and-exponent.
    movimm(S1, 1u<<25);
    logic_reg(0, 0, 1, S3, S3, S1);
    movimm(S1, 16383+63);
    add_reg(0, 1, 0, S1, S5, S1, 0); // e - 16446
    u32 *integral=tr_cc; tbz(0, S1, 31, 0); // e >= 16446: already an integer
    movimm(S1, 16383+63);
    add_reg(0, 1, 0, S1, S1, S5, 0); // shift = 16446 - e, at least 1
    lsr_imm(0, S5, S1, 6);
    u32 *small=tr_cc; cbz(1, 0, S5, 0); // shift >= 64: |x| < 1
    var_shift(1, 1, S5, S0, S1); // v = m >> shift
    add_reg(0, 1, 0, S1, XZR, S1, 0); // -shift: lsl by it is lsl by 64 - shift
    var_shift(1, 0, S1, S0, S1); // rest, the bits shifted out, at the top
    u32 *exact=tr_cc; cbz(0, 1, S1, 0);
    u32 *noinc=tr_cc; tbz(0, S1, 63, 0);
    lsl_imm(1, S1, S1, 1);
    u32 *inc=tr_cc; cbz(1, 1, S1, 0);
    u32 *noinc2=tr_cc; tbz(0, S5, 0, 0);
    x87_land(inc);
    add_imm(1, 0, 0, S5, S5, 1);
    movimm(S1, 1u<<25);
    logic_reg(0, 1, 0, S3, S3, S1); // C1: rounded up
    x87_land(noinc); x87_land(noinc2);
    movimm(S1, 1u<<21);
    logic_reg(0, 1, 0, S3, S3, S1); // PE
    clz(1, S1, S5);
    var_shift(1, 0, S0, S5, S1);
    movimm(S5, 16383+63);
    add_reg(0, 1, 0, S5, S5, S1, 0);
    ubfx(0, S1, S4, 15, 1);
    bfi(0, S5, S1, 15, 1);
    u32 *write1=tr_cc; b_rel(0);
    x87_land(small); // 0.5 < |x| < 1 rounds to 1; |x| <= 0.5 to zero
    ubfx(0, S5, S4, 15, 1);
    lsl_imm(0, S5, S5, 15);
    add_imm(0, 1, 0, S1, S1, 64);
    u32 *zero=tr_cc; cbz(1, 0, S1, 0);
    lsl_imm(1, S1, S0, 1);
    u32 *zero2=tr_cc; cbz(0, 1, S1, 0);
    movimm(S0, 1ULL<<63);
    movimm(S1, 16383);
    logic_reg(0, 1, 0, S5, S5, S1);
    movimm(S1, (1u<<25) | (1u<<21));
    logic_reg(0, 1, 0, S3, S3, S1);
    u32 *write2=tr_cc; b_rel(0);
    x87_land(zero); x87_land(zero2);
    movimm(S0, 0);
    movimm(S1, 1u<<21);
    logic_reg(0, 1, 0, S3, S3, S1);
    u32 *write3=tr_cc; b_rel(0);
    x87_land(integral); x87_land(exact);
    mov_reg(0, S5, S4);
    x87_land(write1); x87_land(write2); x87_land(write3);
    add_reg(1, 0, 0, S1, CTX, S2, 3);
    ldst(0, 8, S0, (Addr){.base=S1,.imm=offsetof(EngineCtx, mm)});
    add_reg(1, 0, 0, S1, CTX, S2, 1);
    ldst(0, 2, S5, (Addr){.base=S1,.imm=offsetof(EngineCtx, fp_exp)});
    ldst(0, 4, S3, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fp_top)});
    movimm(S1, in->sub<<8 | in->opc);
    ldst(0, 2, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fop)});
    movimm(S1, in->rip);
    ldst(0, 8, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fip)});
    ldst(1, 2, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, seg_sel)+2});
    ldst(0, 2, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcs)});
    u32 *done=tr_cc; b_rel(0);
    for(unsigned i=0;i<n;i++)x87_land(slow[i]);
    return done;
}

// ---- What the fast paths below share. The state word (TOP, tags, FSW) is in S3 throughout, and S1 and S5 are
// scratch. None sets NZCV unless the instruction does: guest EFLAGS live there.

// No TS or EM, and for all but the control instructions every exception masked and none pending, as x87_one asks
// before it starts. Loads the state word.
static unsigned modes(u32 **slow, bool control) {
    unsigned n = 0;
    ldst(1, 8, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, cr0)});
    ubfx(1, S1, S1, 2, 2);
    slow[n++]=tr_cc; cbz(1, 0, S1, 0);
    if (!control) {
        ldst(1, 2, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcw)});
        ubfx(0, S1, S1, 0, 6);
        add_imm(0, 0, 0, S1, S1, 1);
        slow[n++]=tr_cc; tbz(0, S1, 6, 0);
    }
    ldst(1, 4, S3, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fp_top)});
    if (!control) {
        slow[n++]=tr_cc; tbz(1, S3, 23, 0); // FSW.ES
    }
    return n;
}

// The physical register of ST(i).
static void st_index(int rd, int i) {
    if (i)
        add_imm(0, 0, 0, rd, S3, (u32)i);
    ubfx(0, rd, i ? rd : S3, 0, 3);
}

// A branch taken when that register's tag is not what the operation needs: in use, or empty for a push.
static u32 *tag_test(int phys, bool empty) {
    lsr_imm(0, S5, S3, 8);
    var_shift(0, 1, S5, S5, phys);
    u32 *at=tr_cc; tbz(empty, S5, 0, 0);
    return at;
}

static void tag_set(int phys, bool used) {
    movimm(S5, 0x100);
    var_shift(0, 0, S5, S5, phys);
    logic_reg(0, used ? 1 : 0, !used, S3, S3, S5);
}

// A physical register's significand and sign-and-exponent, loaded or stored. t may be se on a load.
static void st_reg(int load, int m, int se, int phys, int t) {
    add_reg(1, 0, 0, t, CTX, phys, 3);
    ldst(load, 8, m, (Addr){.base=t,.imm=offsetof(EngineCtx, mm)});
    add_reg(1, 0, 0, t, CTX, phys, 1);
    ldst(load, 2, se, (Addr){.base=t,.imm=offsetof(EngineCtx, fp_exp)});
}

// Pops ST0, whose physical register is in S2.
static void st_pop(void) {
    tag_set(S2, false);
    add_imm(0, 0, 0, S2, S2, 1);
    bfi(0, S3, S2, 0, 3);
}

// The end of every fast path but a control instruction's: the pointers x87_one records, and the state word unless
// a store has yet to reach memory. Returns the branch over the monitor call, which is where the slow ones land.
static u32 *finish(const Insn *in, bool mem, bool commit, u32 **slow, unsigned n) {
    if (commit)
        ldst(0, 4, S3, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fp_top)});
    movimm(S5, in->sub<<8 | in->opc);
    ldst(0, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fop)});
    movimm(S5, in->rip);
    ldst(0, 8, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fip)});
    ldst(1, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, seg_sel)+2});
    ldst(0, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcs)});
    if (mem) {
        ldst(0, 8, AD, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fdp)});
        int segment=in->seg==1 ? 4 : in->seg==2 ? 5 : 3;
        ldst(1, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, seg_sel)+segment*2});
        ldst(0, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fds)});
    }
    u32 *done=tr_cc; b_rel(0);
    for (unsigned i = 0; i < n; i++)
        x87_land(slow[i]);
    return done;
}

// fist, fistp and fisttp, as to_int does them: zero, or a number with its top bit set and less than 2^63, rounded
// by RC (chop for fisttp) with PE and C1, when the result fits the integer. Out of range, infinities, NaNs and
// what has its top bit clear are the monitor's, which stores the indefinite and raises IE. Leaves S0 the value.
static u32 *fist_inline(const Insn *in, int bits, bool chop, bool pop) {
    u32 *slow[8];
    unsigned n = modes(slow, false);
    st_index(S2, 0);
    slow[n++]=tag_test(S2, false);
    st_reg(1, S0, S4, S2, S5);
    bfi(0, S3, XZR, 25, 1); // C1, set again below when rounding goes up
    ubfx(0, S5, S4, 0, 15);
    lsr_imm(0, S4, S4, 15); // the sign
    logic_reg(1, 1, 0, S1, S0, S5);
    u32 *zero=tr_cc; cbz(0, 1, S1, 0);
    slow[n++]=tr_cc; tbz(0, S0, 63, 0);
    // The significand shifts right by 16446 - e: 1 to 63 leaves an integer part, 64 and up is below one.
    movimm(S1, 16383+63);
    add_reg(0, 1, 0, S1, S1, S5, 0);
    add_imm(0, 1, 0, S5, S1, 1);
    slow[n++]=tr_cc; tbz(1, S5, 31, 0); // 2^63 and up, infinities and NaNs
    lsr_imm(0, S5, S1, 6);
    u32 *small=tr_cc; cbz(1, 0, S5, 0);
    var_shift(1, 1, S5, S0, S1);
    add_reg(0, 1, 0, S1, XZR, S1, 0);
    var_shift(1, 0, S1, S0, S1); // the bits shifted out, at the top
    mov_reg(1, S0, S5);
    u32 *round=tr_cc; b_rel(0);
    x87_land(small); // all of it is remainder: itself at 64, and under a half beyond that
    add_imm(0, 1, 0, S1, S1, 64);
    u32 *whole=tr_cc; cbz(0, 0, S1, 0);
    movimm(S0, 1);
    x87_land(whole);
    mov_reg(1, S1, S0);
    movimm(S0, 0);
    x87_land(round);
    u32 *exact=tr_cc; cbz(0, 1, S1, 0);
    movimm(S5, 1u<<21);
    logic_reg(0, 1, 0, S3, S3, S5); // PE
    if (!chop) {
        ldst(1, 2, S5, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcw)});
        ubfx(0, S5, S5, 10, 2);
        u32 *nearest=tr_cc; cbz(0, 0, S5, 0);
        // RC down adds one to a negative magnitude, up to a positive one, chop to neither.
        logic_sh(0, 2, 0, S1, S5, S5, 1, 1);
        logic_sh(0, 2, 0, S5, S4, S5, 1, 1);
        logic_reg(0, 0, 0, S5, S5, S1);
        ubfx(0, S5, S5, 0, 1);
        u32 *directed=tr_cc; b_rel(0);
        x87_land(nearest); // above a half, or a half and odd
        movimm(S5, 0);
        u32 *under=tr_cc; tbz(0, S1, 63, 0);
        lsl_imm(1, S1, S1, 1);
        u32 *over=tr_cc; cbz(1, 1, S1, 0);
        u32 *even=tr_cc; tbz(0, S0, 0, 0);
        x87_land(over);
        movimm(S5, 1);
        x87_land(under); x87_land(even); x87_land(directed);
        add_reg(1, 0, 0, S0, S0, S5, 0);
        logic_sh(0, 1, 0, S3, S3, S5, 0, 25); // C1: rounded up
    }
    x87_land(exact); x87_land(zero);
    // It fits below 2^(bits-1), or at exactly that when negative.
    lsr_imm(1, S5, S0, bits-1);
    u32 *fits=tr_cc; cbz(0, 1, S5, 0);
    logic_sh(1, 2, 0, S5, S0, S4, 0, bits-1);
    slow[n++]=tr_cc; cbz(1, 1, S5, 0);
    x87_land(fits);
    add_reg(1, 1, 0, S5, XZR, S4, 0);
    logic_reg(1, 2, 0, S0, S0, S5);
    add_reg(1, 1, 0, S0, S0, S5, 0);
    if (pop)
        st_pop();
    return finish(in, true, false, slow, n);
}

// fld st(i): a copy pushed, when the source is in use and there is room.
static u32 *fld_st_inline(const Insn *in) {
    u32 *slow[5];
    unsigned n = modes(slow, false);
    st_index(S1, in->opc & 7);
    slow[n++]=tag_test(S1, false);
    st_index(S2, 7); // the new TOP
    slow[n++]=tag_test(S2, true);
    st_reg(1, S0, S4, S1, S5);
    st_reg(0, S0, S4, S2, S5);
    tag_set(S2, true);
    bfi(0, S3, S2, 0, 3);
    bfi(0, S3, XZR, 25, 1);
    return finish(in, false, true, slow, n);
}

// fxch: two registers in use change places.
static u32 *fxch_inline(const Insn *in) {
    u32 *slow[5];
    unsigned n = modes(slow, false);
    st_index(S2, 0);
    slow[n++]=tag_test(S2, false);
    st_index(S1, in->opc & 7);
    slow[n++]=tag_test(S1, false);
    Addr a = {.base=S4,.imm=offsetof(EngineCtx, mm)}, b = {.base=S5,.imm=offsetof(EngineCtx, mm)};
    add_reg(1, 0, 0, S4, CTX, S2, 3);
    add_reg(1, 0, 0, S5, CTX, S1, 3);
    ldst(1, 8, S0, a);
    ldst(1, 8, AD, b);
    ldst(0, 8, AD, a);
    ldst(0, 8, S0, b);
    a.imm = b.imm = offsetof(EngineCtx, fp_exp);
    add_reg(1, 0, 0, S4, CTX, S2, 1);
    add_reg(1, 0, 0, S5, CTX, S1, 1);
    ldst(1, 2, S0, a);
    ldst(1, 2, AD, b);
    ldst(0, 2, AD, a);
    ldst(0, 2, S0, b);
    bfi(0, S3, XZR, 25, 1);
    return finish(in, false, true, slow, n);
}

// fchs and fabs: the sign of a register in use, whatever it holds.
static u32 *fchs_inline(const Insn *in) {
    u32 *slow[4];
    unsigned n = modes(slow, false);
    st_index(S2, 0);
    slow[n++]=tag_test(S2, false);
    Addr se = {.base=S5,.imm=offsetof(EngineCtx, fp_exp)};
    add_reg(1, 0, 0, S5, CTX, S2, 1);
    ldst(1, 2, S0, se);
    if (in->opc == 0xE0) {
        movimm(S1, 0x8000);
        logic_reg(0, 2, 0, S0, S0, S1);
    } else
        ubfx(0, S0, S0, 0, 15);
    ldst(0, 2, S0, se);
    bfi(0, S3, XZR, 25, 1);
    return finish(in, false, true, slow, n);
}

// fst and fstp st(i): ST0, in use, copied over the other, and popped for fstp.
static u32 *fst_st_inline(const Insn *in) {
    u32 *slow[4];
    unsigned n = modes(slow, false);
    st_index(S2, 0);
    slow[n++]=tag_test(S2, false);
    st_index(S1, in->opc & 7);
    st_reg(1, S0, S4, S2, S5);
    st_reg(0, S0, S4, S1, S5);
    tag_set(S1, true);
    if (in->opc >= 0xD8)
        st_pop();
    bfi(0, S3, XZR, 25, 1);
    return finish(in, false, true, slow, n);
}

// Lets through only zero or a normal finite number: the rest raise a flag or need the NaN rules.
static unsigned ordinary(int m, int se, u32 **slow) {
    u32 *clear=tr_cc; tbz(0, m, 63, 0);
    add_imm(0, 0, 0, S1, se, 1);
    ubfx(0, S1, S1, 1, 14);
    slow[0]=tr_cc; cbz(0, 0, S1, 0); // exponent all ones, or zero: a pseudo-denormal
    u32 *fine=tr_cc; b_rel(0);
    x87_land(clear);
    ubfx(0, S1, se, 0, 15);
    logic_reg(1, 1, 0, S1, S1, m);
    slow[1]=tr_cc; cbz(1, 1, S1, 0); // a denormal or an unsupported form
    x87_land(fine);
    return 2;
}

// The compares, as f_cmp orders two ordinary values: ST0 in S0 and S4 against the other in AD and S5 gives S0 one
// when ST0 is less and AD one when they are equal. fucomi and its kin put those in CF and ZF with the other flags
// clear, as set_rflags_cmp does; fcom and fucom put them in C0 and C3 and keep EFLAGS.
static u32 *compare_inline(const Insn *in, bool eflags, bool pop) {
    u32 *slow[9];
    unsigned n = modes(slow, false);
    st_index(S2, 0);
    slow[n++]=tag_test(S2, false);
    st_index(S1, in->opc & 7);
    slow[n++]=tag_test(S1, false);
    st_reg(1, S0, S4, S2, S5);
    st_reg(1, AD, S5, S1, S5);
    n += ordinary(S0, S4, slow + n);
    n += ordinary(AD, S5, slow + n);
    if (!eflags)
        mrs_nzcv(S2);
    logic_reg(0, 2, 0, S1, S4, S5);
    u32 *differ=tr_cc; tbz(1, S1, 15, 0);
    add_reg(1, 1, 1, XZR, S0, AD, 0); // signs alike: the 80-bit magnitudes, each way round
    adc(0, 1, 1, XZR, S4, S5);
    cset(S1, 3);
    add_reg(1, 1, 1, XZR, AD, S0, 0);
    adc(0, 1, 1, XZR, S5, S4);
    cset(S0, 3);
    logic_reg(0, 1, 0, AD, S1, S0);
    E(0x52000000u | AD << 5 | AD); // eor #1: equal when neither is less
    u32 *negative=tr_cc; tbz(1, S4, 15, 0); // where the greater magnitude is the lesser number
    mov_reg(0, S0, S1);
    x87_land(negative);
    u32 *alike=tr_cc; b_rel(0);
    x87_land(differ);
    logic_reg(1, 1, 0, S0, S0, AD);
    u32 *nonzero=tr_cc; cbz(1, 1, S0, 0);
    movimm(AD, 1); // two zeros are equal whatever their signs, and S0 is zero already
    u32 *zeros=tr_cc; b_rel(0);
    x87_land(nonzero);
    ubfx(0, S0, S4, 15, 1); // the negative one is less
    movimm(AD, 0);
    x87_land(alike); x87_land(zeros);
    if (eflags) {
        E(0x52000000u | S0 << 5 | S0); // the carry is kept inverted
        lsl_imm(1, S0, S0, 29);
        logic_sh(1, 1, 0, S0, S0, AD, 0, 30);
        msr_nzcv(S0);
        movimm(PFR, 1); // PF and AF clear, in their lazy forms
        mov_reg(1, AFR, PFR);
    } else {
        msr_nzcv(S2);
        movimm(S1, 0x45000000); // C0, C2, C3
        logic_reg(0, 0, 1, S3, S3, S1);
        logic_sh(0, 1, 0, S3, S3, S0, 0, 24);
        logic_sh(0, 1, 0, S3, S3, AD, 0, 30);
        st_index(S2, 0);
    }
    if (pop)
        st_pop(); // TOP is in S2 again
    bfi(0, S3, XZR, 25, 1);
    return finish(in, false, true, slow, n);
}

// ---- fadd, fsub, fsubr and fmul of two normal numbers at 64-bit precision, rounded to nearest: what x87 code under
// Mac OS X's control word does. f_add, f_mul and round_pack's 64-bit branch, in integers and without NZCV. Every check
// that can send the instruction to the monitor comes before the first change to the context or to a register the
// monitor reads. Zero, denormals, infinities, NaNs, other precisions or rounding, exponents within 8000 of the ends of
// the range, and sums whose exponents differ by 64 or more are the monitor's.
enum { ARITH_ADD, ARITH_MUL, ARITH_SUB, ARITH_SUBR };

// PC 64 bits and RC nearest.
static void pc64_nearest(u32 **slow, unsigned *n) {
    ldst(1, 2, S1, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcw)});
    ubfx(0, S1, S1, 8, 4);
    movimm(S5, 3);
    logic_reg(0, 2, 0, S1, S1, S5);
    slow[(*n)++]=tr_cc; cbz(1, 0, S1, 0);
}

// A sign-and-exponent whose unbiased exponent is within 8000 of zero: products and sums stay normal, with room to
// round. Uses LR.
static void exp_band(int se, int t, u32 **slow, unsigned *n) {
    ubfx(0, t, se, 0, 15);
    movimm(LR, 16383 - 8000);
    add_reg(0, 1, 0, t, t, LR, 0);
    slow[(*n)++]=tr_cc; tbz(1, t, 31, 0);
    movimm(LR, 16000);
    add_reg(0, 1, 0, t, t, LR, 0);
    slow[(*n)++]=tr_cc; tbz(0, t, 31, 0);
}

// For a sum: exponents no more than 63 apart. t1 ends as ea - eb.
static void exp_near(int sa, int sb, int t1, int t2, u32 **slow, unsigned *n) {
    ubfx(0, t1, sa, 0, 15);
    ubfx(0, t2, sb, 0, 15);
    add_reg(0, 1, 0, t1, t1, t2, 0);
    add_imm(0, 0, 0, t2, t1, 63); // d + 63 and d + 64 both under 128: -63 to 63, as shifts by 64 wrap
    lsr_imm(0, t2, t2, 7);
    slow[(*n)++]=tr_cc; cbz(1, 0, t2, 0);
    add_imm(0, 0, 0, t2, t1, 64);
    lsr_imm(0, t2, t2, 7);
    slow[(*n)++]=tr_cc; cbz(1, 0, t2, 0);
}

// Rounds hi:lo at bit 64 to nearest, ties to even, into hi and se, with PE and C1 ORed into the state word, as
// round_pack does: C1 when the value changed.
static void round64(int hi, int lo, int se, int t) {
    u32 *exact=tr_cc; cbz(0, 1, lo, 0);
    movimm(t, 1u<<21);
    logic_reg(0, 1, 0, S3, S3, t); // PE
    u32 *down=tr_cc; tbz(0, lo, 63, 0);
    lsl_imm(1, t, lo, 1);
    u32 *up=tr_cc; cbz(1, 1, t, 0);
    u32 *even=tr_cc; tbz(0, hi, 0, 0); // a tie, and even already
    x87_land(up);
    add_imm(1, 0, 0, hi, hi, 1);
    u32 *nocarry=tr_cc; cbz(1, 1, hi, 0);
    movimm(hi, 1ULL<<63);
    add_imm(0, 0, 0, se, se, 1);
    x87_land(nocarry);
    movimm(t, 1u<<25);
    logic_reg(0, 1, 0, S3, S3, t); // C1
    x87_land(exact); x87_land(down); x87_land(even);
}

// mA op mB into mA and sA. For a sum, d = ea - eb in t1, checked. Temporaries t1, t2, t3; mB and sB are lost.
static void arith_core(int op, int ma, int sa, int mb, int sb, int t1, int t2, int t3) {
    if (op == ARITH_MUL) {
        logic_reg(0, 2, 0, t3, sa, sb);
        ubfx(0, t1, sa, 0, 15);
        ubfx(0, t2, sb, 0, 15);
        add_reg(0, 0, 0, t1, t1, t2, 0);
        movimm(t2, 16383 - 1);
        add_reg(0, 1, 0, sa, t1, t2, 0); // ea + eb - BIAS + 1
        lsr_imm(0, t3, t3, 15);
        bfi(0, sa, t3, 15, 1); // the sign
        mul(1, t1, ma, mb);
        umulh(ma, ma, mb);
        u32 *top=tr_cc; tbz(1, ma, 63, 0);
        lsl_imm(1, ma, ma, 1);
        logic_sh(1, 1, 0, ma, ma, t1, 1, 63);
        lsl_imm(1, t1, t1, 1);
        add_imm(0, 1, 0, sa, sa, 1);
        x87_land(top);
        round64(ma, t1, sa, t2);
        return;
    }
    if (op == ARITH_SUB) {
        movimm(t2, 0x8000);
        logic_reg(0, 2, 0, sb, sb, t2);
    }
    // The larger exponent first.
    u32 *ordered=tr_cc; tbz(0, t1, 31, 0);
    logic_reg(1, 2, 0, ma, ma, mb); logic_reg(1, 2, 0, mb, mb, ma); logic_reg(1, 2, 0, ma, ma, mb);
    logic_reg(0, 2, 0, sa, sa, sb); logic_reg(0, 2, 0, sb, sb, sa); logic_reg(0, 2, 0, sa, sa, sb);
    add_reg(0, 1, 0, t1, XZR, t1, 0);
    x87_land(ordered);
    // y = mb shifted right by d, as hi (mb) and lo (t3).
    movimm(t3, 0);
    u32 *same_exp=tr_cc; cbz(0, 0, t1, 0);
    add_reg(0, 1, 0, t2, XZR, t1, 0);
    var_shift(1, 0, t3, mb, t2);
    x87_land(same_exp);
    var_shift(1, 1, mb, mb, t1);
    logic_reg(0, 2, 0, t2, sa, sb);
    u32 *differ=tr_cc; tbz(1, t2, 15, 0);
    // Like signs: ma + y, with the carry out at the top.
    add_reg(1, 0, 0, t2, ma, mb, 0);
    logic_reg(1, 0, 0, sb, ma, mb); // carry = (a & b | (a | b) & ~sum) >> 63
    logic_reg(1, 1, 0, ma, ma, mb);
    logic_reg(1, 0, 1, ma, ma, t2);
    logic_reg(1, 1, 0, ma, ma, sb);
    mov_reg(1, mb, t2);
    u32 *nocarry=tr_cc; tbz(0, ma, 63, 0);
    ubfx(1, t2, t3, 0, 1); // sticky
    lsr_imm(1, t3, t3, 1);
    logic_reg(1, 1, 0, t3, t3, t2);
    logic_sh(1, 1, 0, t3, t3, mb, 0, 63);
    lsr_imm(1, mb, mb, 1);
    movimm(t2, 1ULL<<63);
    logic_reg(1, 1, 0, mb, mb, t2);
    add_imm(0, 0, 0, sa, sa, 1);
    x87_land(nocarry);
    mov_reg(1, ma, mb);
    u32 *rounding=tr_cc; b_rel(0);
    // Unlike signs: ma - y, positive unless the exponents are equal.
    x87_land(differ);
    u32 *apart=tr_cc; cbz(1, 0, t1, 0);
    add_reg(1, 1, 0, ma, ma, mb, 0);
    u32 *zero=tr_cc; cbz(0, 1, ma, 0);
    u32 *positive=tr_cc; tbz(0, ma, 63, 0);
    add_reg(1, 1, 0, ma, XZR, ma, 0);
    movimm(t2, 0x8000);
    logic_reg(0, 2, 0, sa, sa, t2);
    x87_land(positive);
    u32 *normalise=tr_cc; b_rel(0);
    x87_land(apart);
    add_reg(1, 1, 0, ma, ma, mb, 0);
    u32 *noborrow=tr_cc; cbz(0, 1, t3, 0);
    add_imm(1, 1, 0, ma, ma, 1);
    add_reg(1, 1, 0, t3, XZR, t3, 0);
    x87_land(noborrow);
    u32 *upper=tr_cc; cbz(1, 1, ma, 0); // a gap of one can cancel the upper word: 2^63 - (2^64 - 1) / 2 is lo's top bit alone
    mov_reg(1, ma, t3);
    movimm(t3, 0);
    add_imm(0, 1, 0, sa, sa, 64);
    x87_land(upper);
    x87_land(normalise);
    clz(1, t1, ma);
    var_shift(1, 0, ma, ma, t1);
    lsr_imm(1, t2, t3, 1); // lo >> (64 - n), as (lo >> 1) >> (63 - n), right at n = 0 too
    movimm(mb, 63);
    add_reg(0, 1, 0, mb, mb, t1, 0);
    var_shift(1, 1, t2, t2, mb);
    logic_reg(1, 1, 0, ma, ma, t2);
    var_shift(1, 0, t3, t3, t1);
    add_reg(0, 1, 0, sa, sa, t1, 0);
    x87_land(rounding);
    round64(ma, t3, sa, t2);
    u32 *done=tr_cc; b_rel(0);
    x87_land(zero); // exact cancellation: +0 under RC nearest
    movimm(sa, 0);
    x87_land(done);
}

// D8 and DC register forms, and DE with a pop: ST0 op ST(i) into ST0 for D8, ST(i) op ST0 into ST(i) otherwise.
static u32 *arith_st_inline(const Insn *in, int op) {
    int i = in->opc & 7;
    bool to_st0 = in->sub == 0, pop = in->sub == 6;
    u32 *slow[16];
    unsigned n = modes(slow, false);
    pc64_nearest(slow, &n);
    st_index(S2, 0);
    slow[n++]=tag_test(S2, false);
    st_index(S1, i);
    slow[n++]=tag_test(S1, false);
    st_reg(1, S0, S4, S2, S4);
    st_reg(1, AD, S5, S1, S5);
    slow[n++]=tr_cc; tbz(0, S0, 63, 0);
    slow[n++]=tr_cc; tbz(0, AD, 63, 0);
    exp_band(S4, S1, slow, &n);
    exp_band(S5, S1, slow, &n);
    int ma = to_st0 ? S0 : AD, sa = to_st0 ? S4 : S5, mb = to_st0 ? AD : S0, sb = to_st0 ? S5 : S4;
    if (op == ARITH_SUBR) {
        int t = ma; ma = mb; mb = t;
        t = sa; sa = sb; sb = t;
        op = ARITH_SUB;
    }
    if (op != ARITH_MUL)
        exp_near(sa, sb, S1, S2, slow, &n);
    bfi(0, S3, XZR, 25, 1); // C1
    arith_core(op, ma, sa, mb, sb, S1, S2, LR);
    st_index(S1, to_st0 ? 0 : i);
    st_reg(0, ma, sa, S1, S2);
    if (pop) {
        st_index(S2, 0);
        st_pop();
    }
    return finish(in, false, true, slow, n);
}

// D8 m32 and DC m64: ST0 op the operand, which stays in S0, with its address in AD, until nothing can go to the monitor.
static u32 *arith_mem_inline(const Insn *in, int op) {
    int fraction = in->sub == 0 ? 23 : 52, exponent = in->sub == 0 ? 8 : 11;
    u32 *slow[16];
    unsigned n = modes(slow, false);
    pc64_nearest(slow, &n);
    st_index(S2, 0);
    slow[n++]=tag_test(S2, false);
    ubfx(1, S1, S0, fraction, exponent); // the operand normal: neither zero nor all ones
    slow[n++]=tr_cc; cbz(0, 0, S1, 0);
    movimm(S5, (1u<<exponent)-1);
    logic_reg(0, 2, 0, S5, S5, S1);
    slow[n++]=tr_cc; cbz(0, 0, S5, 0);
    movimm(S5, 16383-((1<<(exponent-1))-1)); // its sign and exponent at 80 bits
    add_reg(0, 0, 0, S1, S1, S5, 0);
    ubfx(1, S5, S0, fraction+exponent, 1);
    bfi(0, S1, S5, 15, 1);
    st_reg(1, S4, S5, S2, S5);
    slow[n++]=tr_cc; tbz(0, S4, 63, 0);
    exp_band(S5, S2, slow, &n);
    int ma = S4, sa = S5, mb = AD, sb = S1;
    if (op == ARITH_SUBR) {
        ma = AD; sa = S1; mb = S4; sb = S5;
        op = ARITH_SUB;
    }
    if (op != ARITH_MUL)
        exp_near(sa, sb, S2, LR, slow, &n);
    // Committed: the pointers x87_one would record, then the operand's significand where its address was.
    ldst(0, 8, AD, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fdp)});
    int segment=in->seg==1 ? 4 : in->seg==2 ? 5 : 3;
    ldst(1, 2, LR, (Addr){.base=CTX,.imm=offsetof(EngineCtx, seg_sel)+segment*2});
    ldst(0, 2, LR, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fds)});
    lsl_imm(1, AD, S0, 63-fraction);
    movimm(LR, 1ULL<<63);
    logic_reg(1, 1, 0, AD, AD, LR);
    mov_reg(0, S0, S2); // exp_near's difference, where the core wants it
    bfi(0, S3, XZR, 25, 1); // C1
    arith_core(op, ma, sa, mb, sb, S0, S2, LR);
    st_index(S2, 0);
    st_reg(0, ma, sa, S2, S0);
    return finish(in, false, true, slow, n);
}

// fnstcw and fnstsw, which only TS and EM stop. Leaves S0 the word, and S3 the state word as the stores expect it.
static u32 *control_store_inline(bool status) {
    u32 *slow[1];
    modes(slow, true);
    if (status) {
        lsr_imm(0, S0, S3, 16);
        ubfx(0, S5, S3, 0, 3);
        logic_sh(0, 1, 0, S0, S0, S5, 0, 11); // TOP is kept apart from the rest of the status word
    } else
        ldst(1, 2, S0, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcw)});
    u32 *done=tr_cc; b_rel(0);
    x87_land(slow[0]);
    return done;
}

// fldcw of a word (in S0) that unmasks no flag already raised: the word, with ES and B clear as x87_one leaves
// them. One that would make a flag pending is the monitor's.
static void fldcw_inline(const Insn *in) {
    u32 *slow[2];
    unsigned n = modes(slow, true);
    lsr_imm(0, S1, S3, 16);
    logic_reg(0, 0, 1, S1, S1, S0);
    ubfx(0, S1, S1, 0, 6);
    slow[n++]=tr_cc; cbz(1, 0, S1, 0);
    ldst(0, 2, S0, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fcw)});
    bfi(0, S3, XZR, 23, 1);
    bfi(0, S3, XZR, 31, 1);
    ldst(0, 4, S3, (Addr){.base=CTX,.imm=offsetof(EngineCtx, fp_top)});
    u32 *done=tr_cc; b_rel(0);
    x87_land(slow[0]); x87_land(slow[1]);
    call_monitor(in);
    x87_land(done);
}

void emit_x87(const Insn *in) {
    if (in->rm_reg) {
        u32 *done = NULL;
        int m = in->opc;
        if (in->sub == 1 && m == 0xFC) // frndint
            done = rndint_inline(in);
        else if (in->sub == 7 && m == 0xE0) // fnstsw ax
            done = control_store_inline(true);
        else if (in->sub == 1 && m < 0xC8)
            done = fld_st_inline(in);
        else if (in->sub == 1 && m < 0xD0)
            done = fxch_inline(in);
        else if (in->sub == 1 && (m == 0xE0 || m == 0xE1))
            done = fchs_inline(in);
        else if (in->sub == 5 && m >= 0xD0 && m < 0xE0)
            done = fst_st_inline(in);
        else if ((in->sub == 3 || in->sub == 7) && m >= 0xE8 && m < 0xF8) // fucomi, fcomi, fucomip, fcomip
            done = compare_inline(in, true, in->sub == 7);
        else if ((in->sub == 0 && m >= 0xD0 && m < 0xE0) || (in->sub == 5 && m >= 0xE0 && m < 0xF0)) // fcom, fcomp, fucom, fucomp
            done = compare_inline(in, false, m & 8);
        else if (in->sub == 0 || in->sub == 4 || (in->sub == 6 && m != 0xD9)) { // D8: ST0 op ST(i); DC and DE: ST(i) op ST0
            int reg = (m >> 3) & 7, op = reg == 0 ? ARITH_ADD : reg == 1 ? ARITH_MUL : reg == 4 ? ARITH_SUB : reg == 5 ? ARITH_SUBR : -1;
            if (in->sub != 0 && (op == ARITH_SUB || op == ARITH_SUBR)) // DC and DE swap them: arith(reg ^ 1, ...)
                op = op == ARITH_SUB ? ARITH_SUBR : ARITH_SUB;
            if (op >= 0)
                done = arith_st_inline(in, op);
        }
        call_monitor(in);
        if (done)
            x87_land(done);
        if (in->sub == 7 && in->opc == 0xE0)
            gpr_write(0, 2, false, S0);
        return;
    }
    int reg = (in->opc >> 3) & 7, kind = mem_kind(in->sub, reg);
    if (kind == NONE) {
        emit_stop(in->rip, "x87: reserved memory form");
        return;
    }
    E(0x4F00E400u | V_MEM); // movi v30.16b, #0: TS gives #NM ahead of any fault on the operand
    int r = addr_reg(in);
    if (r != AD)
        mov_reg(1, AD, r);
    Addr a = {.base = AD}, hi = {.base = AD, .imm = 8};
    switch (kind) {
        case LOAD16:
            ldst(1, 2, S0, a);
            break;
        case LOAD32:
            ldst(1, 4, S0, a);
            break;
        case LOAD64:
            ldst(1, 8, S0, a);
            break;
        case LOAD80:
            ldst(1, 8, S0, a);
            ldst(1, 2, S1, hi);
            break;
        case AREA_READ:
        case AREA_WRITE: {
            // fldenv, fnstenv, frstor, fnsave: the monitor copies these through its walker, so make sure both ends are
            // there and writable.
            int bytes = in->sub == 1 ? (in->pfx == 0x66 ? 14 : 28) : (in->pfx == 0x66 ? 94 : 108);
            Addr last = {.base = AD, .imm = bytes - 1};
            ldst(1, 1, S0, a);
            ldst(1, 1, S1, last);
            if (kind == AREA_WRITE) {
                ldst(0, 1, S0, a);
                ldst(0, 1, S1, last);
            }
            break;
        }
        default:
            break;
    }
    if((in->sub==1 || in->sub==5) && reg==0) {
        load_inline(in, false, 0);
        return;
    }
    if(in->sub==3 && reg==5) { // fld m80
        load_inline(in, true, 0);
        return;
    }
    if(in->sub==1 && reg==5) {
        fldcw_inline(in);
        return;
    }
    if((in->sub==3 && reg==0) || (in->sub==7 && (reg==0 || reg==5))) { // fild m32, m16, m64
        load_inline(in, false, in->sub==3 ? 4 : reg==0 ? 2 : 8);
        return;
    }
    u32 *fast = NULL;
    if((in->sub==1 || in->sub==5) && (reg==2 || reg==3)) // fst, fstp m32 and m64
        fast = store_inline(in, false, reg==3);
    else if(in->sub==3 && reg==7) // fstp m80
        fast = store_inline(in, true, true);
    else if((in->sub==3 || in->sub==7) && reg>=1 && reg<=3) // fisttp, fist, fistp m32 and m16
        fast = fist_inline(in, in->sub==3 ? 32 : 16, reg==1, reg!=2);
    else if((in->sub==5 && reg==1) || (in->sub==7 && reg==7)) // fisttp, fistp m64
        fast = fist_inline(in, 64, reg==1, true);
    else if((in->sub==1 || in->sub==5) && reg==7) // fnstcw, fnstsw
        fast = control_store_inline(in->sub==5);
    else if((in->sub==0 || in->sub==4) && (reg==0 || reg==1 || reg==4 || reg==5)) // fadd, fmul, fsub, fsubr m32 and m64
        fast = arith_mem_inline(in, reg==0 ? ARITH_ADD : reg==1 ? ARITH_MUL : reg==4 ? ARITH_SUB : ARITH_SUBR);
    call_monitor(in);
    if (fast)
        *fast|=(u32)(tr_cc-fast)&0x3FFFFFFu;
    if (kind < STORE16)
        return;
    switch (kind) {
        case STORE16:
            ldst(0, 2, S0, a);
            break;
        case STORE32:
            ldst(0, 4, S0, a);
            break;
        case STORE64:
            ldst(0, 8, S0, a);
            break;
        default:
            // A fault on either page must leave both as they were: write the first eight bytes back, then the last two,
            // then the first eight for real.
            ldst(1, 8, S2, a);
            ldst(0, 8, S2, a);
            ldst(0, 2, S1, hi);
            ldst(0, 8, S0, a);
            break;
    }
    Addr state = {.base = CTX, .imm = offsetof(EngineCtx, fp_top)};
    ldst(0, 4, S3, state);
}

// fxsave and fxrstor without the monitor, which costs them a round trip each at every context switch. All they move is
// in reach here: the x87 state in the context, FPSR and FPCR, the vector registers, and the image through its own
// address, which the caller has probed at both ends. A save onto a frame holding page tables still goes to TCG, as when
// the monitor wrote the image past the store traps: the caller's probes are sttr, which the monitor takes for that. On a
// device no access here decodes, so that goes to TCG too. The monitor keeps what needs it: #NM, the CR4 and EFER
// settings it leaves to QEMU, and an MXCSR image it must refuse. S0: the image. Returns the branch over the monitor
// call, for the caller to land.
u32 *emit_fx_inline(bool save, bool wide) {
    enum { MRS_FPSR = 0xD53B4420u, MSR_FPSR = 0xD51B4420u, MSR_FPCR = 0xD51B4400u, STP = 0xA9000000u, LDP = 0xA9400000u, STR_Q = 0x3D800000u, LDR_Q = 0x3DC00000u };
    Addr state = {.base = CTX, .imm = offsetof(EngineCtx, fp_top)}; // top, tags, fsw, fcw and fop: eight bytes together
    Addr fip = {.base = CTX, .imm = offsetof(EngineCtx, fip)}, fdp = {.base = CTX, .imm = offsetof(EngineCtx, fdp)};
    Addr fcs = {.base = CTX, .imm = offsetof(EngineCtx, fcs)}, fds = {.base = CTX, .imm = offsetof(EngineCtx, fds)};
    Addr mxcsr = {.base = CTX, .imm = offsetof(EngineCtx, mxcsr)};
    _Static_assert(offsetof(EngineCtx, fp_tags) == offsetof(EngineCtx, fp_top) + 1 && offsetof(EngineCtx, fsw) == offsetof(EngineCtx, fp_top) + 2 &&
                       offsetof(EngineCtx, fcw) == offsetof(EngineCtx, fp_top) + 4 && offsetof(EngineCtx, fop) == offsetof(EngineCtx, fp_top) + 6,
                   "emit_fx_inline moves these as one word");
    u32 *slow[5];
    unsigned slows = 0;
    ldst(1, 8, S1, (Addr){.base = CTX, .imm = offsetof(EngineCtx, cr0)});
    ubfx(1, S1, S1, 2, 2); // EM, TS
    slow[slows++] = tr_cc;
    cbz(1, 1, S1, 0);
    if (tr_hybrid) {
        ldst(1, 8, S1, (Addr){.base = CTX, .imm = offsetof(EngineCtx, cr4)});
        slow[slows++] = tr_cc;
        tbz(0, S1, 9, 0); // OSFXSR
        ldst(1, 8, S1, (Addr){.base = CTX, .imm = offsetof(EngineCtx, efer)});
        slow[slows++] = tr_cc;
        tbz(1, S1, 14, 0); // FFXSR
    }
    if (save) {
        ldst(1, 8, S3, state);
        ubfx(1, S1, S3, 32, 16); // fcw
        ubfx(1, S2, S3, 16, 16); // fsw, its TOP bits clear
        ubfx(1, S4, S3, 0, 3);
        logic_sh(1, 1, 0, S2, S2, S4, 0, 11);
        logic_sh(1, 1, 0, S1, S1, S2, 0, 16);
        ubfx(1, S2, S3, 8, 8); // the abridged tags
        logic_sh(1, 1, 0, S1, S1, S2, 0, 32);
        lsr_imm(1, S2, S3, 48); // fop
        logic_sh(1, 1, 0, S1, S1, S2, 0, 48);
        ldst(1, wide ? 8 : 4, S2, fip);
        if (!wide) {
            ldst(1, 2, S5, fcs);
            logic_sh(1, 1, 0, S2, S2, S5, 0, 32);
        }
        E(STP | S2 << 10 | S0 << 5 | S1);
        ldst(1, wide ? 8 : 4, S1, fdp);
        if (!wide) {
            ldst(1, 2, S5, fds);
            logic_sh(1, 1, 0, S1, S1, S5, 0, 32);
        }
        ldst(1, 4, S2, mxcsr); // the control bits; the flags are FPSR's IOC DZC OFC UFC IXC, and IDC at bit 7
        E(MRS_FPSR | S5);
        ubfx(0, AD, S5, 0, 1);
        logic_reg(0, 1, 0, S2, S2, AD);
        ubfx(0, AD, S5, 1, 4);
        logic_sh(0, 1, 0, S2, S2, AD, 0, 2);
        ubfx(0, AD, S5, 7, 1);
        logic_sh(0, 1, 0, S2, S2, AD, 0, 1);
        movimm(AD, 0xFFFFULL << 32); // MXCSR_MASK
        logic_reg(1, 1, 0, S2, S2, AD);
        E(STP | 2u << 15 | S2 << 10 | S0 << 5 | S1);
    } else {
        ldst(1, 4, S1, (Addr){.base = S0, .imm = 24});
        lsr_imm(0, S3, S1, 16);
        slow[slows++] = tr_cc;
        cbz(1, 0, S3, 0); // reserved MXCSR bits: #GP
        if (!tr_hybrid) {
            movimm(S3, 0x1F80);
            logic_reg(0, 0, 1, S3, S3, S1);
            slow[slows++] = tr_cc;
            cbz(1, 0, S3, 0); // an unmasked exception could not trap: the monitor stops
        }
        E(LDP | S4 << 10 | S0 << 5 | S3);
        ubfx(1, S5, S3, 27, 3); // TOP
        ubfx(1, AD, S3, 32, 8);
        logic_sh(1, 1, 0, S5, S5, AD, 0, 8);
        ubfx(1, AD, S3, 16, 16);
        movimm(S2, 0x3800);
        logic_reg(1, 0, 1, AD, AD, S2);
        logic_sh(1, 1, 0, S5, S5, AD, 0, 16);
        ubfx(1, AD, S3, 0, 16);
        logic_sh(1, 1, 0, S5, S5, AD, 0, 32);
        ubfx(1, AD, S3, 48, 11);
        logic_sh(1, 1, 0, S5, S5, AD, 0, 48);
        ldst(1, 8, AD, (Addr){.base = S0, .imm = 16});
        ldst(0, 8, S5, state);
        ubfx(1, S2, S5, 0, 3);
        if (wide) {
            ldst(0, 8, S4, fip);
            ldst(0, 8, AD, fdp);
        } else {
            ubfx(1, S5, S4, 0, 32);
            ldst(0, 8, S5, fip);
            lsr_imm(1, S5, S4, 32);
            ldst(0, 2, S5, fcs);
            ubfx(1, S5, AD, 0, 32);
            ldst(0, 8, S5, fdp);
            lsr_imm(1, S5, AD, 32);
            ldst(0, 2, S5, fds);
        }
    }
    // ST(i) is physical register (TOP + i) & 7. Its slot in the image: the significand, the sign and exponent, six bytes of zero.
    int top = save ? S4 : S2, mm = S3, exp = save ? S2 : S4;
    movimm(mm, offsetof(EngineCtx, mm));
    add_reg(1, 0, 0, mm, CTX, mm, 0);
    add_imm(1, 0, 0, exp, mm, offsetof(EngineCtx, fp_exp) - offsetof(EngineCtx, mm));
    for (u32 i = 0; i < 8; i++) {
        Addr m = {.base = mm, .index = top, .shift = 1, .reg_form = true}, e = {.base = exp, .index = top, .shift = 1, .reg_form = true};
        if (save) {
            ldst(1, 8, S1, m);
            ldst(1, 2, S5, e);
            E(STP | (4 + 2 * i) << 15 | S5 << 10 | S0 << 5 | S1);
        } else {
            E(LDP | (4 + 2 * i) << 15 | AD << 10 | S0 << 5 | S5);
            ldst(0, 8, S5, m);
            ldst(0, 2, AD, e);
        }
        if (i < 7) {
            add_imm(0, 0, 0, top, top, 1);
            ubfx(0, top, top, 0, 3);
        }
    }
    for (u32 i = 0; i < 16; i++)
        E((save ? STR_Q : LDR_Q) | (10 + i) << 10 | S0 << 5 | i);
    if (!save) { // as the monitor's mxcsr_apply: FIZ from DAZ, FZ, RMode with RC's two bits the other way round, always AH and NEP
        movimm(S4, 6);
        ubfx(0, AD, S1, 6, 1);
        logic_reg(0, 1, 0, S4, S4, AD);
        ubfx(0, AD, S1, 15, 1);
        logic_sh(0, 1, 0, S4, S4, AD, 0, 24);
        ubfx(0, AD, S1, 13, 1);
        logic_sh(0, 1, 0, S4, S4, AD, 0, 23);
        ubfx(0, AD, S1, 14, 1);
        logic_sh(0, 1, 0, S4, S4, AD, 0, 22);
        E(MSR_FPCR | S4);
        ubfx(0, S4, S1, 0, 1);
        ubfx(0, AD, S1, 2, 4);
        logic_sh(0, 1, 0, S4, S4, AD, 0, 1);
        ubfx(0, AD, S1, 1, 1);
        logic_sh(0, 1, 0, S4, S4, AD, 0, 7);
        E(MSR_FPSR | S4);
        lsr_imm(0, S4, S1, 6);
        lsl_imm(0, S4, S4, 6);
        ldst(0, 4, S4, mxcsr);
    }
    u32 *done = tr_cc;
    b_rel(0);
    for (unsigned i = 0; i < slows; i++)
        x87_land(slow[i]);
    return done;
}
