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
// encode, so only the stack and mode checks apply.
static void load_inline(const Insn *in, bool raw80) {
    int fraction = in->sub == 1 ? 23 : 52, exponent = in->sub == 1 ? 8 : 11;
    u32 *slow[6];
    unsigned slows = raw80 ? 4 : 6;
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
    if (!raw80) {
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

// fst/fstp m64 and fstp m80 without the monitor, when that changes nothing but the value: modes as for loads, ST0
// valid, and for m64 a normal value the 53-bit format holds exactly (the low 11 significand bits zero, exponent in
// range), so no rounding, flag or C1. libm's floor results and fldl'd values are such. Leaves S0 (and S1 for m80)
// the value and S3 the state word, as the monitor does; returns the branch over the monitor call to patch.
static u32 *store_inline(const Insn *in, bool m80, bool pop) {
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
        // Exponent within binary64's normal range, one short of the top so that rounding up cannot overflow,
        // without touching NZCV (guest EFLAGS): e-15361 below 2048 and below 2045.
        ubfx(0, S5, S4, 0, 15);
        movimm(S1, 16383-1022);
        add_reg(0, 1, 0, S5, S5, S1, 0);
        lsr_imm(0, S1, S5, 11);
        slow[n++]=tr_cc; cbz(1, 0, S1, 0);
        add_imm(0, 0, 0, S1, S5, 3);
        lsr_imm(0, S1, S1, 11);
        slow[n++]=tr_cc; cbz(1, 0, S1, 0);
        // Round the 64-bit significand to 53 bits, ties to even, as to_fp does under RC nearest.
        // S4 ends as the flags: bit 0 inexact (PE), bit 1 rounded up (C1).
        ubfx(1, S1, S0, 0, 11); // dropped bits
        lsl_imm(1, S0, S0, 1);
        lsr_imm(1, S0, S0, 12); // 52-bit fraction
        u32 *exact=tr_cc; cbz(0, 1, S1, 0);
        u32 *noinc=tr_cc; tbz(0, S1, 10, 0); // below one half
        ubfx(1, S1, S1, 0, 10);
        u32 *inc1=tr_cc; cbz(1, 1, S1, 0); // above one half
        u32 *noinc2=tr_cc; tbz(0, S0, 0, 0); // exactly one half, even: stays
        x87_land(inc1);
        add_imm(1, 0, 0, S0, S0, 1);
        u32 *nocarry=tr_cc; tbz(0, S0, 52, 0);
        movimm(S1, 1ULL<<52);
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
        bfi(1, S0, S5, 52, 11);
        ubfx(0, S5, S4, 15, 1);
        bfi(1, S0, S5, 63, 1);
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

void emit_x87(const Insn *in) {
    if (in->rm_reg) {
        if (in->sub == 1 && in->opc == 0xFC) { // frndint
            u32 *done = rndint_inline(in);
            call_monitor(in);
            x87_land(done);
            return;
        }
        call_monitor(in);
        if (in->sub == 7 && in->opc == 0xE0) // fnstsw ax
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
        load_inline(in, false);
        return;
    }
    if(in->sub==3 && reg==5) { // fld m80
        load_inline(in, true);
        return;
    }
    u32 *fast = NULL;
    if(in->sub==5 && (reg==2 || reg==3)) // fst, fstp m64
        fast = store_inline(in, false, reg==3);
    else if(in->sub==3 && reg==7) // fstp m80
        fast = store_inline(in, true, true);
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
