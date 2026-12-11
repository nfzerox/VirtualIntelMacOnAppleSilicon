// SSE and SSE2 to NEON. Where supported, FPCR.AH selects alternate FP behavior for min/max and NaNs.
// MXCSR status lives in FPSR. Unmasked FP exceptions cannot be trapped on this hardware, so the monitor stops on them.
#include "engine_api.h"
#include "recip.h"
#include "tr_internal.h"

// kind: 2 s, 3 d, 4 q
static void vldst(int kind, bool load, int rt, Addr a) {
    u32 size = kind == 4 ? 0 : (u32)kind;
    u32 opc = kind == 4 ? (load ? 3 : 2) : (load ? 1 : 0);
    int bytes = 1 << kind;
    if (a.reg_form) {
        E(size << 30 | 0x3C200800u | opc << 22 | a.index << 16 | 3u << 13 | (a.shift ? 1u : 0) << 12 | a.base << 5 | rt);
    } else if (a.imm >= 0 && !(a.imm & (bytes - 1)) && (a.imm >> kind) < 4096) {
        E(size << 30 | 0x3D000000u | opc << 22 | (u32)(a.imm >> kind) << 10 | a.base << 5 | rt);
    } else if (a.imm >= -256 && a.imm < 256) {
        E(size << 30 | 0x3C000000u | opc << 22 | ((u32)a.imm & 0x1ff) << 12 | a.base << 5 | rt);
    } else {
        movimm(S4, (u64)a.imm);
        E(size << 30 | 0x3C200800u | opc << 22 | S4 << 16 | 3u << 13 | a.base << 5 | rt);
    }
}

// #GP(0) unless 16-byte aligned, as every legacy SSE memory operand of that size requires.
static void align16(int r) {
    ubfx(1, S0, r, 0, 4);
    cbz(0, 1, S0, 2);
    svc(SVC_GP0);
}

// Alignments this block has checked already, by address form, kept while nothing can have written a general register: see tr_alignment_keeps and the
// block loop in translate.c. A later operand whose displacement differs by a multiple of the alignment is aligned too and needs no check of its
// own. Unrolled vector loops are mostly these, and each check is a branch.
static struct {
    u8 base, index, scale, seg, form, low, bits; // low: the displacement's low five bits. bits: 4 after a 16-byte check, 5 after a 32-byte one
} aligned_seen[4];
static int aligned_count;

void tr_alignment_forget(void) { aligned_count = 0; }

// Plain vector instructions, none of which writes a general register or a segment base.
bool tr_alignment_keeps(const Insn *in) {
    int o = in->opc;
    if (in->op == OP_VEX && in->vex_map != 1) // of the 0F38 and 0F3A maps only the extracts and the string compares write one
        return in->vex_map == 2 || !((o >= 0x14 && o <= 0x17) || (o >= 0x60 && o <= 0x63));
    if (in->op != OP_VEX && (in->op != OP_SSE || in->sub))
        return false;
    return (o >= 0x10 && o <= 0x17) || o == 0x28 || o == 0x29 || o == 0x2B || (o >= 0x51 && o <= 0x7D) || o == 0x7F || o == 0xC2 || o == 0xC6 ||
           (o >= 0xD0 && o != 0xD7);
}

// bits: 4 for a 16-byte alignment, 5 for 32. A 32-byte check answers for 16 as well.
static bool aligned_already(const Insn *in, int bits) {
    u8 form = (u8)(in->no_base | in->no_index << 1 | in->addr32 << 2 | in->addr16 << 3), low = (u8)(in->disp & 31);
    for (int i = 0; i < aligned_count && i < 4; i++)
        if (aligned_seen[i].base == in->base && aligned_seen[i].index == in->index && aligned_seen[i].scale == in->scale &&
            aligned_seen[i].seg == in->seg && aligned_seen[i].form == form && aligned_seen[i].bits >= bits &&
            !((aligned_seen[i].low ^ low) & ((1 << bits) - 1)))
            return true;
    aligned_seen[aligned_count++ & 3] = (typeof(aligned_seen[0])){in->base, in->index, in->scale, in->seg, form, low, (u8)bits};
    return false;
}

static Addr mem16(const Insn *in, bool check) {
    int r = addr_reg(in);
    // RIP-relative addresses without FS/GS have known low bits. Address-size
    // truncation preserves them, so an aligned constant cannot take #GP here.
    bool aligned_constant = in->riprel && !in->seg && !((in->next + (u64)in->disp) & 15);
    if (check && !aligned_constant && (in->riprel || !aligned_already(in, 4)))
        align16(r);
    Addr a = {.base = r};
    return a;
}

// Returns the v-reg holding the rm operand, loading kind-sized memory into V_MEM.
static int src_op(const Insn *in, int kind, bool check) {
    if (in->rm_reg)
        return in->rm;
    if (kind == 4) {
        vldst(4, true, V_MEM, mem16(in, check));
    } else {
        vldst(kind, true, V_MEM, addr_prepare(in, 1 << kind));
    }
    return V_MEM;
}

#define RRR(base, rd, rn, rm) E((u32)(base) | (u32)(rm) << 16 | (u32)(rn) << 5 | (rd))
#define RR(base, rd, rn) E((u32)(base) | (u32)(rn) << 5 | (rd))

static void vmov(int rd, int rn) {
    if (rd != rn)
        E(0x4EA01C00u | rn << 16 | rn << 5 | rd);
}
// ins: lane sizes 1,2,4,8 bytes
static void ins_elem(int rd, int di, int rn, int si, int bytes) {
    int ls = log2sz(bytes);
    u32 imm5 = (u32)(di << (ls + 1)) | (1u << ls);
    u32 imm4 = (u32)si << ls;
    E(0x6E000400u | imm5 << 16 | imm4 << 11 | rn << 5 | rd);
}

// Legacy scalar SSE replaces only the low lane. On hosts without FEAT_AFP
// (including M1), NEP reads as zero and a scalar ARM result clears upper lanes.
// With NEP a scalar result written straight to dest waits for dest's old value, so a run of them into one register runs one after another
// at the full latency of the operation. Into a zeroed scratch register first, as Rosetta does, only the insert waits. In place costs nothing.
static void scalar_fp_result(u32 opcode, int dest, int src, int bytes, bool src_vec) {
    if (tr_fpcr_merges_scalar && src_vec && src == dest) {
        RR(opcode, dest, src);
        return;
    }
    if (tr_fpcr_merges_scalar)
        E(0x6F00E400u | V_S0); // movi #0
    RR(opcode, V_S0, src);
    ins_elem(dest, 0, V_S0, 0, bytes);
}

static void umov_d(int rd, int rn, int lane) { E(0x4E083C00u | (u32)lane << 20 | rn << 5 | rd); }

static void bad(const Insn *in, const char *why) { emit_stop(in->rip, why); }

// Floating-point arithmetic, packed and scalar. sel: pfx-derived. Encoded as (packed 4s base, scalar s base).
typedef struct {
    u32 packed, scalar;
} FpOp;
static const FpOp fp_add = {0x4E20D400u, 0x1E202800u}, fp_sub = {0x4EA0D400u, 0x1E203800u}, fp_mul = {0x6E20DC00u, 0x1E200800u},
                  fp_div = {0x6E20FC00u, 0x1E201800u}, fp_min = {0x4EA0F400u, 0x1E205800u}, fp_max = {0x4E20F400u, 0x1E204800u};

static void fp_arith(const Insn *in, FpOp op) {
    int kind = in->pfx == 0xF3 ? 2 : in->pfx == 0xF2 ? 3 : 4;
    int s = src_op(in, kind, true);
    if (kind == 4) {
        u32 enc = in->pfx == 0x66 ? op.packed | 1u << 22 : op.packed;
        RRR(enc, in->reg, in->reg, s);
    } else {
        u32 enc = kind == 3 ? op.scalar | 1u << 22 : op.scalar;
        RRR(enc, tr_fpcr_merges_scalar ? in->reg : V_S0, in->reg, s);
        if (!tr_fpcr_merges_scalar)
            ins_elem(in->reg, 0, V_S0, 0, 1 << kind);
    }
}

// x86 cmpps predicates.
static void emit_cmp_pred(const Insn *in) {
    int kind = in->pfx == 0xF3 ? 2 : in->pfx == 0xF2 ? 3 : 4;
    int s = src_op(in, kind, true), d = in->reg, pred = (int)in->imm & 7;
    if (in->imm & ~7LL) {
        bad(in, "cmpps with an immediate above 7");
        return;
    }
    bool isd = kind == 3 || (kind == 4 && in->pfx == 0x66);
    u32 sz = isd ? 1u << 22 : 0;
    u32 eq = (kind == 4 ? 0x4E20E400u : 0x5E20E400u) | sz, ge = (kind == 4 ? 0x6E20E400u : 0x7E20E400u) | sz,
        gt = (kind == 4 ? 0x6EA0E400u : 0x7EA0E400u) | sz;
    int t = V_S0;
    switch (pred) {
        case 0:
            RRR(eq, t, d, s);
            break;
        case 1:
            RRR(gt, t, s, d);
            break;
        case 2:
            RRR(ge, t, s, d);
            break;
        case 3:
        case 7:
            RRR(eq, t, d, d);
            RRR(eq, V_S1, s, s);
            E(0x4E201C00u | V_S1 << 16 | t << 5 | t); // and
            if (pred == 3)
                E(0x6E205800u | t << 5 | t); // mvn
            break;
        case 4:
            RRR(eq, t, d, s);
            E(0x6E205800u | t << 5 | t);
            break;
        case 5:
            RRR(gt, t, s, d);
            E(0x6E205800u | t << 5 | t);
            break;
        case 6:
            RRR(ge, t, s, d);
            E(0x6E205800u | t << 5 | t);
            break;
    }
    if (kind == 4)
        vmov(d, t);
    else
        ins_elem(d, 0, t, 0, kind == 2 ? 4 : 8);
}

static void emit_shift_xmm(const Insn *in, int esize, int kind) { // kind 0 left, 1 logical right, 2 arithmetic right
    int s = src_op(in, 4, true), d = in->reg;
    u32 sz = esize == 16 ? 1 : esize == 32 ? 2 : 3;
    umov_d(S0, s, 0);
    // Counts above the element width behave as the element width.
    movimm(S1, (u64)esize);
    lsr_imm(1, S2, S0, esize == 16 ? 4 : esize == 32 ? 5 : 6);
    cbz(0, 1, S2, 2); // below the width, keep the count
    mov_reg(1, S0, S1);
    if (kind)
        add_reg(1, 1, 0, S0, XZR, S0, 0);
    // dup v24.<T>, x16
    u32 imm5 = esize == 16 ? 2 : esize == 32 ? 4 : 8;
    E(0x4E000C00u | imm5 << 16 | S0 << 5 | V_S0);
    if (kind == 2)
        RRR(0x4E204400u | sz << 22, d, d, V_S0); // sshl
    else
        RRR(0x6E204400u | sz << 22, d, d, V_S0); // ushl
}

static void emit_shift_imm(const Insn *in, int esize, int kind) {
    int d = in->rm, n = (int)(in->imm & 0xff);
    if (!in->rm_reg) {
        emit_stop(in->rip, "shift immediate group with a memory operand");
        return;
    }
    if (kind != 2 && n >= esize) {
        E(0x6E201C00u | d << 16 | d << 5 | d); // eor: zero
        return;
    }
    if (kind == 2 && n >= esize)
        n = esize - 1;
    if (kind == 0) {
        u32 immhb = (u32)(esize + n);
        E(0x4F005400u | immhb << 16 | d << 5 | d);
    } else {
        u32 immhb = (u32)(2 * esize - n);
        if (n == 0)
            return; // an ARM right shift of zero does not exist; x86 leaves the value
        E((kind == 1 ? 0x6F000400u : 0x4F000400u) | immhb << 16 | d << 5 | d);
    }
}

static void pack(const Insn *in, u32 base, u32 base2) {
    int s = src_op(in, 4, true), d = in->reg;
    RR(base, V_S0, d);
    RR(base2, V_S0, s);
    vmov(d, V_S0);
}

// Shuffles by immediate, with no constant and no chain of inserts through a scratch register: consecutive shuffles then run side by side.
// A half is the low or the high 64 bits of a register. NEON has most pairs of lanes in one instruction, and one more joins two halves.
typedef struct {
    int reg;
    bool high;
} Half;

static Half lane_pair(int x, int i, int j, int tmp) {
    static const struct {
        u8 i, j, high;
        u32 op;
    } one[] = {
        {0, 0, 0, 0x4E803800u}, // zip1: 0 0 1 1
        {1, 1, 0, 0x4E806800u}, // trn2: 1 1 3 3
        {2, 2, 0, 0x4E807800u}, // zip2: 2 2 3 3
        {3, 3, 1, 0x4E807800u},
        {0, 2, 0, 0x4E801800u}, // uzp1: 0 2 0 2
        {1, 3, 0, 0x4E805800u}, // uzp2: 1 3 1 3
    };
    if (j == i + 1 && !(i & 1))
        return (Half){x, i == 2};
    for (unsigned k = 0; k < sizeof one / sizeof one[0]; k++)
        if (one[k].i == i && one[k].j == j) {
            RRR(one[k].op, tmp, x, x);
            return (Half){tmp, one[k].high};
        }
    if ((i ^ j) == 1) { // rev64: 1 0 3 2
        RR(0x4EA00800u, tmp, x);
        return (Half){tmp, i == 3};
    }
    if (j == ((i + 1) & 3)) { // ext #4: 1 2 3 0
        E(0x6E002000u | (u32)x << 16 | (u32)x << 5 | (u32)tmp);
        return (Half){tmp, i == 3};
    }
    E(0x4E040400u | (u32)i << 19 | (u32)x << 5 | (u32)tmp); // dup, then the one lane that differs
    ins_elem(tmp, 1, x, j, 4);
    return (Half){tmp, false};
}

// rd = {a[imm 1:0], a[imm 3:2], b[imm 5:4], b[imm 7:6]}, 32-bit lanes: shufps, and pshufd with a and b the same.
static void shuffle32(int rd, int a, int b, int imm) {
    int i0 = imm & 3, i1 = imm >> 2 & 3, i2 = imm >> 4 & 3, i3 = imm >> 6 & 3;
    if (a == b) {
        if (i0 == i1 && i1 == i2 && i2 == i3) {
            E(0x4E040400u | (u32)i0 << 19 | (u32)a << 5 | (u32)rd); // dup
            return;
        }
        if (i1 == ((i0 + 1) & 3) && i2 == ((i0 + 2) & 3) && i3 == ((i0 + 3) & 3)) { // a rotation, the identity among them
            if (i0 == 0)
                vmov(rd, a);
            else
                E(0x6E000000u | (u32)a << 16 | (u32)(4 * i0) << 11 | (u32)a << 5 | (u32)rd);
            return;
        }
        u32 op = imm == 0x50 ? 0x4E803800u : imm == 0xFA ? 0x4E807800u : imm == 0xA0 ? 0x4E802800u : imm == 0xF5 ? 0x4E806800u : 0; // zip1, zip2, trn1, trn2
        if (op) {
            RRR(op, rd, a, a);
            return;
        }
        if (imm == 0xB1) {
            RR(0x4EA00800u, rd, a); // rev64
            return;
        }
        int idx[4] = {i0, i1, i2, i3}, kept = 0;
        for (int k = 0; k < 4; k++)
            kept += idx[k] == k;
        if (rd != a && kept >= 2) { // a copy and an insert per lane that moved, as Rosetta does it: three at most
            vmov(rd, a);
            for (int k = 0; k < 4; k++)
                if (idx[k] != k)
                    ins_elem(rd, k, a, idx[k], 4);
            return;
        }
    }
    if (imm == 0x88 || imm == 0xDD) {
        RRR(imm == 0x88 ? 0x4E801800u : 0x4E805800u, rd, a, b); // uzp1, uzp2
        return;
    }
    Half l = lane_pair(a, i0, i1, V_S0), h = lane_pair(b, i2, i3, V_S1);
    if (l.high == h.high) {
        RRR(l.high ? 0x4EC07800u : 0x4EC03800u, rd, l.reg, h.reg); // zip2.2d, zip1.2d
    } else if (l.high) {
        E(0x6E004000u | (u32)h.reg << 16 | (u32)l.reg << 5 | (u32)rd); // ext #8: the high half of l, then the low half of h
    } else if (rd == h.reg) {
        ins_elem(rd, 0, l.reg, 0, 8);
    } else {
        vmov(rd, l.reg);
        ins_elem(rd, 1, h.reg, 1, 8);
    }
}

// pshuflw and pshufhw: four 16-bit lanes of one half, the other half kept.
static void shuffle16(int rd, int s, int imm, bool high) {
    int idx[4] = {imm & 3, imm >> 2 & 3, imm >> 4 & 3, imm >> 6 & 3}, base = high ? 4 : 0;
    if (imm == 0xE4) {
        vmov(rd, s);
        return;
    }
    u32 op = imm == 0x1B   ? 0x0E600800u // rev64.4h
             : imm == 0xB1 ? 0x2E600800u // rev32.4h
             : imm == 0x50 ? 0x0E403800u // zip1
             : imm == 0xFA ? 0x0E407800u // zip2
             : imm == 0x88 ? 0x0E401800u // uzp1
             : imm == 0xDD ? 0x0E405800u // uzp2
             : imm == 0xA0 ? 0x0E402800u // trn1
             : imm == 0xF5 ? 0x0E406800u // trn2
                           : 0;
    int rot = imm == 0x39 ? 2 : imm == 0x4E ? 4 : imm == 0x93 ? 6 : 0;
    if (idx[0] == idx[1] && idx[1] == idx[2] && idx[2] == idx[3]) {
        E(0x0E020400u | (u32)(base + idx[0]) << 18 | (u32)s << 5 | V_S0); // dup.4h
    } else if (op || rot) {
        int x = s;
        if (high) {
            E(0x6E004000u | (u32)s << 16 | (u32)s << 5 | V_S1); // the high half, low
            x = V_S1;
        }
        if (rot)
            E(0x2E000000u | (u32)x << 16 | (u32)rot << 11 | (u32)x << 5 | V_S0); // ext.8b
        else if (imm == 0x1B || imm == 0xB1)
            RR(op, V_S0, x);
        else
            RRR(op, V_S0, x, x);
    } else {
        E(0x0E020400u | (u32)(base + idx[0]) << 18 | (u32)s << 5 | V_S0);
        for (int k = 1; k < 4; k++)
            if (idx[k] != idx[0])
                ins_elem(V_S0, k, s, base + idx[k], 2);
    }
    vmov(rd, s);
    ins_elem(rd, high, V_S0, 0, 8);
}

// pmovmskb, movmskps and movmskpd: gather sign bits through a multiply, no NZCV.
static void emit_pmovmskb(int rd, int s) {
    u32 enc;
    logimm(0x8080808080808080ULL, 1, &enc);
    movimm(S2, 0x0002040810204081ULL);
    umov_d(S0, s, 0);
    umov_d(S1, s, 1);
    E(0x92000000u | enc | S0 << 5 | S0);
    E(0x92000000u | enc | S1 << 5 | S1);
    mul(1, S0, S0, S2);
    mul(1, S1, S1, S2);
    lsr_imm(1, S0, S0, 56);
    lsr_imm(1, S1, S1, 56);
    logic_sh(1, 1, 0, rd, S0, S1, 0, 8);
}

// SSSE3: opcode from the 0F 38 or 0F 3A map, 66 prefix checked by the decoder.
static void emit_ssse3(const Insn *in) {
    int opc = in->opc, d = in->reg;
    int s = src_op(in, 4, true);
    if (in->sub == 2) { // palignr
        int n = (int)(in->imm & 0xff);
        if (n >= 32) {
            E(0x6E201C00u | d << 16 | d << 5 | d);
        } else if (n >= 16) {
            E(0x6E201C00u | V_S0 << 16 | V_S0 << 5 | V_S0);
            if (n > 16)
                E(0x6E000000u | V_S0 << 16 | (u32)(n - 16) << 11 | d << 5 | d);
        } else if (n == 0) {
            vmov(d, s);
        } else {
            E(0x6E000000u | d << 16 | (u32)n << 11 | s << 5 | d);
        }
        return;
    }
    u32 sz = opc <= 0x0B && opc != 0 ? 0 : 0;
    switch (opc) {
        case 0x00: // pshufb: bit 7 clears the byte, otherwise the low nibble picks one. tbl reads 0 for an index out of range.
            E(0x4F04E400u | 15 << 5 | V_S0); // movi v24.16b, #0x8f
            E(0x4E201C00u | V_S0 << 16 | s << 5 | V_S0);
            E(0x4E000000u | V_S0 << 16 | d << 5 | d);
            return;
        case 0x01: // phaddw
        case 0x02: // phaddd
            sz = opc == 1 ? 1 : 2;
            RRR(0x4E20BC00u | sz << 22, d, d, s);
            return;
        case 0x03: // phaddsw
        case 0x05: // phsubw
        case 0x06: // phsubd
        case 0x07: // phsubsw
            sz = opc == 6 ? 2 : 1;
            RRR(0x4E001800u | sz << 22, V_S0, d, s); // uzp1
            RRR(0x4E005800u | sz << 22, V_S1, d, s); // uzp2
            if (opc == 3)
                RRR(0x4E200C00u | sz << 22, d, V_S0, V_S1); // sqadd
            else if (opc == 7)
                RRR(0x4E202C00u | sz << 22, d, V_S0, V_S1); // sqsub
            else
                RRR(0x6E208400u | sz << 22, d, V_S0, V_S1); // sub
            return;
        case 0x04: // pmaddubsw: unsigned bytes of d by signed bytes of s, pairs added with saturation
            RR(0x2F08A400u, V_S0, d); // ushll
            RR(0x6F08A400u, V_S1, d); // ushll2
            RR(0x0F08A400u, V_S2, s); // sshll
            RR(0x4F08A400u, 27, s); // sshll2
            RRR(0x4E609C00u, V_S0, V_S0, V_S2); // mul
            RRR(0x4E609C00u, V_S1, V_S1, 27);
            RRR(0x4E401800u, V_S2, V_S0, V_S1); // uzp1
            RRR(0x4E405800u, 27, V_S0, V_S1); // uzp2
            RRR(0x4E600C00u, d, V_S2, 27); // sqadd
            return;
        case 0x08: // psignb
        case 0x09: // psignw
        case 0x0A: // psignd
            sz = (u32)(opc - 8);
            RR(0x6E20B800u | sz << 22, V_S0, d); // neg
            RR(0x4E20A800u | sz << 22, V_S1, s); // cmlt #0
            RRR(0x6EA01C00u, d, V_S0, V_S1); // bit: take the negated lane where s is negative
            RR(0x4E209800u | sz << 22, V_S1, s); // cmeq #0
            RRR(0x4E601C00u, d, d, V_S1); // bic: clear where s is zero
            return;
        case 0x0B: // pmulhrsw: as hardware, -32768 squared wraps to 0x8000 where sqrdmulh would saturate
            RRR(0x0E60C000u, V_S0, d, s); // smull
            RRR(0x4E60C000u, V_S1, d, s); // smull2
            E(0x4F002400u | 49u << 16 | V_S0 << 5 | V_S0); // srshr .4s, #15
            E(0x4F002400u | 49u << 16 | V_S1 << 5 | V_S1);
            RRR(0x4E401800u, d, V_S0, V_S1); // uzp1 .8h: the low half of each
            return;
        case 0x1C: // pabsb
        case 0x1D: // pabsw
        case 0x1E: // pabsd
            sz = (u32)(opc - 0x1C);
            RR(0x4E20B800u | sz << 22, d, s);
            return;
        default:
            svc(SVC_UD);
    }
}

// addsubps and addsubpd, lane by lane, so that no lane raises an FP flag for the operation it does not perform.
static void emit_addsub(const Insn *in) {
    bool isd = in->pfx == 0x66;
    int s = src_op(in, 4, true), d = in->reg, bytes = isd ? 8 : 4, lanes = 16 / bytes;
    u32 ftype = isd ? 1u << 22 : 0;
    for (int i = 0; i < lanes; i++) {
        ins_elem(V_S0, 0, d, i, bytes);
        ins_elem(V_S1, 0, s, i, bytes);
        RRR((i & 1 ? 0x1E202800u : 0x1E203800u) | ftype, V_S2, V_S0, V_S1);
        ins_elem(27, i, V_S2, 0, bytes);
    }
    vmov(d, 27);
}

static void fmov_to_d(int v, int x) { RR(0x9E670000u, v, x); }
static void ins_x(int v, int lane, int x) { E(0x4E081C00u | (u32)lane << 20 | (u32)x << 5 | v); } // ins v.d[lane], x

// Extract 16-bit bitmask from a 16-byte NEON comparison result (0xFF/0x00 per lane).
// Caller has loaded 0x8040201008040201 duplicated in v27. Clobbers v_mask.
static void emit_neon_cmp_mask16(int x_dst, int v_mask) {
    RRR(0x4E201C00u, v_mask, v_mask, 27);     // and v.16b, v.16b, v27.16b
    RRR(0x4E20BC00u, v_mask, v_mask, v_mask); // addp v.16b, v.16b, v.16b (pairs)
    RRR(0x4E20BC00u, v_mask, v_mask, v_mask); // addp v.16b, v.16b, v.16b (quads)
    RRR(0x4E20BC00u, v_mask, v_mask, v_mask); // addp v.16b, v.16b, v.16b (octets -> bytes 0..1)
    E(0x0E023C00u | (u32)v_mask << 5 | x_dst); // umov w_dst, v.h[0]
}

// Inline NEON lowering for byte-mode EQUAL_EACH pcmpistri ((imm & 0x0D) == 0x08),
// covering macOS libsystem_platform strlen/strnlen/strcmp/strncmp/strcpy with zero monitor traps.
static void emit_pcmpistri_eq_each(int d, int s, int imm, int live) {
    int polarity = (imm >> 4) & 3;
    bool msb = (imm & 0x40) != 0;

    movimm(S4, 0x8040201008040201ULL);
    fmov_to_d(27, S4);
    ins_x(27, 1, S4);

    // z_a = zero bytes in d (S0), z_b = zero bytes in s (S1), eq = (d == s) (S2)
    RR(0x4E209800u, V_S0, d);        // cmeq V_S0.16b, d.16b, #0
    RR(0x4E209800u, V_S1, s);        // cmeq V_S1.16b, s.16b, #0
    RRR(0x6E208C00u, V_S2, d, s);    // cmeq V_S2.16b, d.16b, s.16b
    emit_neon_cmp_mask16(S0, V_S0);
    emit_neon_cmp_mask16(S1, V_S1);
    emit_neon_cmp_mask16(S2, V_S2);

    // valid_a = ((z_a | 0x10000) & -(z_a | 0x10000)) - 1 in S3 (bits 0..la-1)
    movimm(S4, 0x10000ULL);
    logic_reg(0, 1, 0, S3, S0, S4);  // orr wS3, wS0, #0x10000
    add_reg(0, 1, 0, S4, XZR, S3, 0); // neg wS4, wS3
    logic_reg(0, 0, 0, S3, S3, S4);  // and wS3, wS3, wS4
    add_imm(0, 1, 0, S3, S3, 1);     // sub wS3, wS3, #1

    // valid_b = ((z_b | 0x10000) & -(z_b | 0x10000)) - 1 in S4 (bits 0..lb-1)
    movimm(1, 0x10000ULL);           // temp in ECX (will be overwritten with index below)
    logic_reg(0, 1, 0, S4, S1, 1);   // orr wS4, wS1, #0x10000
    add_reg(0, 1, 0, 1, XZR, S4, 0); // neg w1, wS4
    logic_reg(0, 0, 0, S4, S4, 1);   // and wS4, wS4, w1
    add_imm(0, 1, 0, S4, S4, 1);     // sub wS4, wS4, #1

    // IntRes1 = (eq & valid_a & valid_b) | ((~(valid_a | valid_b)) & 0xFFFF)
    logic_reg(0, 0, 0, 1, S3, S4);   // w1 = valid_a & valid_b
    logic_reg(0, 0, 0, S2, S2, 1);   // wS2 = eq & both_valid
    logic_reg(0, 1, 0, S3, S3, S4);  // wS3 = valid_a | valid_b
    movimm(1, 0xFFFFULL);
    logic_reg(0, 0, 1, S3, 1, S3);   // bic wS3, #0xFFFF, wS3  => neither_valid
    logic_reg(0, 1, 0, S2, S2, S3);  // wS2 = IntRes1

    if (polarity == 1) {
        logic_reg(0, 2, 0, S2, S2, 1); // eor wS2, wS2, #0xFFFF
    } else if (polarity == 3) {
        logic_reg(0, 2, 0, S2, S2, S4); // eor wS2, wS2, valid_b
    }

    // ECX (reg 1) = res ? (msb ? 31 - clz(res) : ctz(res)) : 16
    if (!msb) {
        E(0x5AC00000u | (u32)S2 << 5 | S3); // rbit wS3, wS2
        E(0x5AC01000u | (u32)S3 << 5 | S3); // clz wS3, wS3
    } else {
        E(0x5AC01000u | (u32)S2 << 5 | S3); // clz wS3, wS2
        movimm(S4, 31ULL);
        add_reg(0, 1, 0, S3, S4, S3, 0);    // sub wS3, #31, wS3
    }
    movimm(S4, 16ULL);
    add_imm(0, 1, 1, XZR, S2, 0);          // cmp wS2, #0
    csel(0, 1, S3, S4, 1);                 // csel w1 (ECX), wS3, #16, ne

    // Exact flags matching h_pcmpistri(): N=(z_a!=0), Z=(z_b!=0), C=(res==0, inverted CF), V=(res&1)
    if (live & F_NZCV) {
        add_imm(0, 1, 1, XZR, S0, 0);      // cmp wS0, #0
        cset(S3, 1);                       // ne -> 1 if la < 16
        lsl_imm(1, S3, S3, 31);            // NZCV.N

        add_imm(0, 1, 1, XZR, S1, 0);      // cmp wS1, #0
        cset(S4, 1);                       // ne -> 1 if lb < 16
        logic_sh(1, 1, 0, S3, S3, S4, 0, 30); // NZCV.Z

        add_imm(0, 1, 1, XZR, S2, 0);      // cmp wS2, #0
        cset(S4, 0);                       // eq -> 1 if res == 0 (inverted CF)
        logic_sh(1, 1, 0, S3, S3, S4, 0, 29); // NZCV.C

        ubfx(1, S4, S2, 0, 1);             // res & 1
        logic_sh(1, 1, 0, S3, S3, S4, 0, 28); // NZCV.V
        msr_nzcv(S3);
    }
    if (live & (F_P | F_A)) {
        movimm(R_PF, 1);
        mov_reg(1, R_AF, R_PF);
    }
}

static void vzero(int v);

// Shared 128-bit dot-product helper for DPPS/DPPD and VDPPS/VDPPD.
static void emit_dp_128(int out, int a, int b, bool dbl, int imm) {
    int n = dbl ? 2 : 4, bytes = dbl ? 8 : 4;
    u32 ftype = dbl ? 1u << 22 : 0;
    RRR(0x6E20DC00u | ftype, V_S0, a, b); // fmul
    vzero(V_S1); // sum = +0.0
    for (int i = 0; i < n; i++) {
        if ((imm >> (4 + i)) & 1) {
            ins_elem(V_S2, 0, V_S0, i, bytes);
            RRR(0x1E202800u | ftype, V_S1, V_S1, V_S2); // scalar fadd
        }
    }
    vzero(out);
    for (int i = 0; i < n; i++)
        if ((imm >> i) & 1)
            ins_elem(out, i, V_S1, 0, bytes);
}

// PHMINPOSUW / VPHMINPOSUW: 8x u16 horizontal min + lowest index in lane 0/1, lanes 2..7 zeroed.
static void emit_phminposuw(int out, int src) {
    vmov(V_S0, src);
    RR(0x6E71A800u, V_S1, V_S0);             // uminv.8h h_s1, v_s0
    RR(0x4E020400u, V_S2, V_S1);             // dup.8h v_s2, v_s1[0]
    RRR(0x6E608C00u, V_S2, V_S0, V_S2);      // cmeq.8h v_s2, v_s0, v_s2
    RR(0x0E212800u, V_S2, V_S2);             // xtn.8b v_s2, v_s2
    E(0x4E083C00u | (u32)V_S2 << 5 | S0);    // umov.d x16, v_s2[0]
    E(0x0E023C00u | (u32)V_S1 << 5 | S1);    // umov.h w17, v_s1[0]
    E(0xDAC00000u | (u32)S0 << 5 | S0);      // rbit x16, x16
    E(0xDAC01000u | (u32)S0 << 5 | S0);      // clz x16, x16
    lsr_imm(1, S0, S0, 3);                   // lowest matching lane index 0..7
    logic_sh(1, 1, 0, S1, S1, S0, 0, 16);    // min_val | (min_idx << 16)
    fmov_to_d(out, S1);                      // writes low 64 bits and zeroes bits 127:64
}

// MPSADBW / VMPSADBW per 128-bit lane: 8x u16 sums of 4 byte absolute differences.
static void emit_mpsadbw_128(int out, int a, int b, int imm) {
    int src_off = (imm & 3) * 4;
    int dst_off = ((imm >> 2) & 1) * 4;
    for (int k = 0; k < 4; k++) {
        E(0x0E010400u | (u32)(src_off + k) << 17 | (u32)b << 5 | V_S1); // dup.8b v_s1, b[src_off+k]
        int a_shifted = a;
        if (dst_off + k != 0) {
            E(0x6E000000u | (u32)a << 16 | (u32)(dst_off + k) << 11 | (u32)a << 5 | V_S2); // ext.16b
            a_shifted = V_S2;
        }
        RRR(0x2E207400u, V_S1, a_shifted, V_S1); // uabd.8b v_s1, a_shifted, v_s1
        if (k == 0)
            RR(0x2F08A400u, V_S0, V_S1);         // uxtl.8h v_s0, v_s1
        else
            RRR(0x2E201000u, V_S0, V_S0, V_S1);  // uaddw.8h v_s0, v_s0, v_s1
    }
    vmov(out, V_S0);
}

// MASKMOVDQU / VMASKMOVDQU (16 bytes) and MASKMOVQ (8 bytes): conditional byte stores to [RDI/EDI], zero flag clobber.
static void emit_maskmov_bytes(const Insn *in, int src_v, int mask_v, bool is_128) {
    mov_reg(in->addr32 ? 0 : 1, AD, 7); // RDI or zero-extended EDI
    if (in->seg)
        add_reg(1, 0, 0, AD, AD, in->seg == 1 ? R_FS : R_GS, 0);
    for (int h = 0; h < (is_128 ? 2 : 1); h++) {
        umov_d(S0, mask_v, h);
        umov_d(S1, src_v, h);
        movimm(S2, 8);
        u32 *loop = tr_cc;
        tbz(0, S0, 7, 2);
        E(0x39000000u | (u32)AD << 5 | S1); // strb w17, [x20]
        add_imm(1, 0, 0, AD, AD, 1);
        lsr_imm(1, S0, S0, 8);
        lsr_imm(1, S1, S1, 8);
        add_imm(0, 1, 0, S2, S2, 1);
        cbz(1, 0, S2, (int)(loop - tr_cc));
    }
}

// SSE4.1, AES and PCLMUL, the forms libraries and kexts reach for, each with an exact NEON or crypto counterpart.
static void emit_sse41(const Insn *in, int live) {
    int opc = in->opc, d = in->reg, imm = (int)(in->imm & 0xff);
    if (in->sub == 5) {
        int s = src_op(in, 4, false);
        if (opc == 0x63 && (imm & 0x0D) == 0x08) {
            emit_pcmpistri_eq_each(d, s, imm, live);
            return;
        }
        bool is_e = (opc == 0x60 || opc == 0x61);
        bool is_m = (opc == 0x60 || opc == 0x62);
        umov_d(S0, d, 0);
        umov_d(S1, d, 1);
        umov_d(S2, s, 0);
        umov_d(S3, s, 1);
        u64 ctrl = (u64)imm | (is_e ? 0x100ULL : 0) | (is_m ? 0x200ULL : 0) | (in->sz == 8 ? 0x400ULL : 0);
        movimm(S4, ctrl);
        svc(SVC_H_PCMPISTRI);
        if (is_m) {
            fmov_to_d(0, S0);
            ins_x(0, 1, S1);
        } else {
            mov_reg(0, 1, S0);
        }
        msr_nzcv(S2);
        mov_reg(1, R_PF, S3);
        mov_reg(1, R_AF, S4);
        return;
    }
    if (in->sub == 4) {
        switch (opc) {
            case 0x08:
            case 0x09:
            case 0x0A:
            case 0x0B: {
                // Bit 2 takes the mode from MXCSR, which FPCR follows. Bit 3 suppresses the precision flag. NEON's fixed-mode rounds never set it, so
                // to report it an frintx runs first, its result unused: whether a value is whole does not depend on the mode.
                static const u32 fixed[4] = {0, 2, 1, 3}; // x86 nearest, down, up, zero; ARM rmode N, M is 2, P is 1, Z
                u32 rmode = (imm & 4) ? ((imm & 8) ? 7 : 6) : fixed[imm & 3];
                bool dbl = opc & 1, report = !(imm & 4) && !(imm & 8);
                if (opc >= 0x0A) {
                    int s = src_op(in, dbl ? 3 : 2, false);
                    if (report)
                        E(0x1E244000u | (dbl ? 1u << 22 : 0) | 6u << 15 | (u32)s << 5 | V_S1);
                    E(0x1E244000u | (dbl ? 1u << 22 : 0) | rmode << 15 | (u32)s << 5 | V_S0);
                    ins_elem(d, 0, V_S0, 0, dbl ? 8 : 4);
                } else {
                    int s = src_op(in, 4, true);
                    static const u32 packed[8] = {0x4E218800u, 0x4EA18800u, 0x4E219800u, 0x4EA19800u, 0, 0, 0x6E219800u, 0x6EA19800u};
                    if (report)
                        RR(packed[6] | (dbl ? 1u << 22 : 0), V_S1, s);
                    RR(packed[rmode] | (dbl ? 1u << 22 : 0), d, s);
                }
                return;
            }
            case 0x0C:
            case 0x0D:
            case 0x0E: {
                int s = src_op(in, 4, true), bytes = opc == 0x0C ? 4 : opc == 0x0D ? 8 : 2;
                for (int i = 0; i < 16 / bytes; i++)
                    if ((imm >> i) & 1)
                        ins_elem(d, i, s, i, bytes);
                return;
            }
            case 0x14:
            case 0x15:
            case 0x16:
            case 0x17: {
                int bytes = opc == 0x14 ? 1 : opc == 0x15 ? 2 : (opc == 0x16 && in->sz == 8) ? 8 : 4, lane = imm & (16 / bytes - 1);
                u32 umov = (bytes == 8 ? 0x4E003C00u : 0x0E003C00u) | (u32)(lane << (log2sz(bytes) + 1) | bytes) << 16 | (u32)d << 5;
                if (in->rm_reg) {
                    E(umov | (u32)in->rm);
                } else {
                    Addr a = addr_prepare(in, bytes);
                    E(umov | S0);
                    ldst(0, bytes, S0, a);
                }
                return;
            }
            case 0x20:
            case 0x22: {
                int bytes = opc == 0x20 ? 1 : in->sz == 8 ? 8 : 4, lane = imm & (16 / bytes - 1), s = in->rm;
                if (!in->rm_reg) {
                    ldst(1, bytes, S0, addr_prepare(in, bytes));
                    s = S0;
                }
                E(0x4E001C00u | (u32)(lane << (log2sz(bytes) + 1) | bytes) << 16 | (u32)s << 5 | d);
                return;
            }
            case 0x21: { // insertps: count_s, count_d, zero mask
                int s = src_op(in, 2, false);
                ins_elem(V_S0, 0, s, in->rm_reg ? (imm >> 6) & 3 : 0, 4);
                ins_elem(d, (imm >> 4) & 3, V_S0, 0, 4);
                for (int i = 0; i < 4; i++)
                    if ((imm >> i) & 1)
                        E(0x4E041C00u | (u32)i << 19 | (u32)XZR << 5 | d);
                return;
            }
            case 0x40:
            case 0x41: { // dpps / dppd
                int s = src_op(in, 4, true);
                emit_dp_128(d, d, s, opc == 0x41, imm);
                return;
            }
            case 0x42: { // mpsadbw
                int s = src_op(in, 4, true);
                emit_mpsadbw_128(d, d, s, imm);
                return;
            }
            case 0x44: { // pclmulqdq
                int s = src_op(in, 4, true);
                ins_elem(V_S0, 0, d, imm & 1, 8);
                ins_elem(V_S1, 0, s, (imm >> 4) & 1, 8);
                RRR(0x0EE0E000u, d, V_S0, V_S1);
                return;
            }
            case 0xDF: { // aeskeygenassist: aese does ShiftRows and SubBytes, and the table puts each byte back where the x86 result wants it
                int s = src_op(in, 4, true);
                E(0x6E201C00u | V_S0 << 16 | V_S0 << 5 | V_S0);
                vmov(V_S1, s);
                RR(0x4E284800u, V_S1, V_S0);
                movimm(S0, 0x040B0E010B0E0104ULL);
                fmov_to_d(V_S2, S0);
                movimm(S0, 0x0C0306090306090CULL);
                ins_x(V_S2, 1, S0);
                RRR(0x4E000000u, d, V_S1, V_S2); // tbl
                movimm(S0, (u64)imm << 32);
                fmov_to_d(V_S0, S0);
                ins_x(V_S0, 1, S0);
                RRR(0x6E201C00u, d, d, V_S0);
                return;
            }
        }
        svc(SVC_UD);
        return;
    }
    if ((opc >= 0x20 && opc <= 0x25) || (opc >= 0x30 && opc <= 0x35)) { // pmovsx, pmovzx: widen by one step at a time
        static const u8 kind[6] = {3, 2, 1, 3, 2, 3}, from[6] = {0, 0, 0, 1, 1, 2}, to[6] = {1, 2, 3, 2, 3, 3};
        int k = opc & 7, s = src_op(in, kind[k], false);
        u32 base = opc < 0x30 ? 0x0F00A400u : 0x2F00A400u;
        vmov(V_S0, s);
        for (int w = from[k]; w < to[k]; w++)
            RR(base | 1u << (19 + w), V_S0, V_S0);
        vmov(d, V_S0);
        return;
    }
    if (opc == 0x2A) { // movntdqa
        if (in->rm_reg)
            svc(SVC_UD);
        else
            vldst(4, true, d, mem16(in, true));
        return;
    }
    int s = src_op(in, 4, true);
    switch (opc) {
        case 0x10:
        case 0x14:
        case 0x15:
            RR(opc == 0x10 ? 0x4E20A800u : opc == 0x14 ? 0x4EA0A800u : 0x4EE0A800u, V_S0, 0); // cmlt #0 of xmm0: each lane's top bit picks
            RRR(0x6EA01C00u, d, s, V_S0); // bit
            return;
        case 0x17: { // ptest: ZF from d AND s, CF from NOT d AND s, the rest clear
            RRR(0x4E201C00u, V_S0, d, s);
            RRR(0x4E601C00u, V_S1, s, d); // bic
            umov_d(S0, V_S0, 0);
            umov_d(S1, V_S0, 1);
            logic_sh(1, 1, 0, S0, S0, S1, 0, 0);
            umov_d(S1, V_S1, 0);
            umov_d(S2, V_S1, 1);
            logic_sh(1, 1, 0, S1, S1, S2, 0, 0);
            add_imm(1, 1, 1, XZR, S0, 0);
            cset(S0, 0);
            add_imm(1, 1, 1, XZR, S1, 0);
            cset(S1, 1); // the engine keeps x86 CF inverted in C
            lsl_imm(1, S0, S0, 30);
            logic_sh(1, 1, 0, S0, S0, S1, 0, 29);
            E(0xD51B4200u | S0); // msr nzcv
            if (live & (F_P | F_A)) {
                movimm(R_PF, 1); // an odd low byte: PF clear
                mov_reg(1, R_AF, R_PF);
            }
            return;
        }
        case 0x28: // pmuldq: the low half of each 64-bit lane, signed
            RR(0x0EA12800u, V_S0, d);
            RR(0x0EA12800u, V_S1, s);
            RRR(0x0EA0C000u, d, V_S0, V_S1);
            return;
        case 0x29:
            RRR(0x6EE08C00u, d, d, s);
            return;
        case 0x2B: // packusdw
            RR(0x2E612800u, V_S0, d);
            RR(0x6E612800u, V_S0, s);
            vmov(d, V_S0);
            return;
        case 0x37:
            RRR(0x4EE03400u, d, d, s);
            return;
        case 0x38:
            RRR(0x4E206C00u, d, d, s);
            return;
        case 0x39:
            RRR(0x4EA06C00u, d, d, s);
            return;
        case 0x3A:
            RRR(0x6E606C00u, d, d, s);
            return;
        case 0x3B:
            RRR(0x6EA06C00u, d, d, s);
            return;
        case 0x3C:
            RRR(0x4E206400u, d, d, s);
            return;
        case 0x3D:
            RRR(0x4EA06400u, d, d, s);
            return;
        case 0x3E:
            RRR(0x6E606400u, d, d, s);
            return;
        case 0x3F:
            RRR(0x6EA06400u, d, d, s);
            return;
        case 0x40:
            RRR(0x4EA09C00u, d, d, s);
            return;
        case 0x41:
            emit_phminposuw(d, s);
            return;
        case 0xDB:
            RR(0x4E287800u, d, s); // aesimc
            return;
        case 0xDC:
        case 0xDD:
        case 0xDE:
        case 0xDF: { // the x86 forms xor the round key last, the ARM ones first: give ARM a zero key
            bool dec = opc >= 0xDE, last = opc & 1;
            E(0x6E201C00u | V_S0 << 16 | V_S0 << 5 | V_S0);
            vmov(V_S1, d);
            RR(dec ? 0x4E285800u : 0x4E284800u, V_S1, V_S0);
            if (!last)
                RR(dec ? 0x4E287800u : 0x4E286800u, V_S1, V_S1);
            RRR(0x6E201C00u, d, V_S1, s);
            return;
        }
    }
    svc(SVC_UD);
}

// MMX: the operands in vectors whose upper halves are zero, the xmm form of the operation on those, and the low half written back. Every
// path touches NEON first, so CR0.TS gives #NM as it does for SSE. Like TCG this raises no #MF for a pending x87 exception.
static void mm_ldst(bool load, int v, int mm) {
    Addr a = {.base = CTX, .imm = (i64)__builtin_offsetof(EngineCtx, mm) + mm * 8};
    vldst(3, load, v, a);
    if (load)
        return;
    // An MMX write leaves the register reading as a NaN to x87 code, whatever it held.
    Addr e = {.base = CTX, .imm = (i64)__builtin_offsetof(EngineCtx, fp_exp) + mm * 2};
    movimm(S1, 0xFFFF);
    ldst(0, 2, S1, e);
}
// TOP cleared and every tag valid; emms empties every tag and leaves TOP.
static void mmx_enter(void) {
    Addr a = {.base = CTX, .imm = __builtin_offsetof(EngineCtx, fp_top)};
    movimm(S1, 0xFF00);
    ldst(0, 2, S1, a);
}
static void mmx_emms(void) {
    Addr a = {.base = CTX, .imm = __builtin_offsetof(EngineCtx, fp_tags)};
    ldst(0, 1, XZR, a);
}
void emit_sse(const Insn *in, int live);
static void emit_mmx(const Insn *in, int live) {
    enum { A = 28, B = 29 }; // the operations use v24-v27 and V_MEM
    int opc = in->opc, dm = in->reg & 7, sm = in->rm & 7, write = dm;
    Insn t = *in;
    t.pfx = 0x66;
    switch (opc) {
        case 0x77:
            mm_ldst(true, A, 0);
            mmx_emms();
            return;
        case 0xF7:
            if (!in->rm_reg) {
                svc(SVC_UD);
                return;
            }
            mm_ldst(true, A, dm);
            mm_ldst(true, B, sm);
            emit_maskmov_bytes(in, A, B, false);
            mmx_enter();
            return;
        case 0x6C:
        case 0x6D:
        case 0xD6:
        case 0xF0:
            svc(SVC_UD);
            return;
        case 0x6E:
            t.reg = A;
            emit_sse(&t, live);
            break;
        case 0x7E:
            mm_ldst(true, A, dm);
            t.reg = A;
            emit_sse(&t, live);
            mmx_enter();
            return;
        case 0x6F:
            if (in->rm_reg)
                mm_ldst(true, A, sm);
            else
                vldst(3, true, A, addr_prepare(in, 8));
            break;
        case 0xE7:
        case 0x7F:
            if (opc == 0xE7 && in->rm_reg) {
                svc(SVC_UD);
                return;
            }
            mm_ldst(true, A, dm);
            if (in->rm_reg) {
                mm_ldst(false, A, sm);
            } else {
                vldst(3, false, A, addr_prepare(in, 8));
            }
            mmx_enter();
            return;
        case 0x71:
        case 0x72:
        case 0x73:
            if (opc == 0x73 && ((in->reg & 7) == 3 || (in->reg & 7) == 7)) { // psrldq and pslldq have no MMX form
                svc(SVC_UD);
                return;
            }
            mm_ldst(true, A, sm);
            t.rm = A;
            emit_sse(&t, live);
            write = sm;
            break;
        case 0xC4:
            mm_ldst(true, A, dm);
            t.reg = A;
            t.imm &= 3;
            emit_sse(&t, live);
            break;
        case 0xC5:
        case 0xD7:
            if (!in->rm_reg) {
                svc(SVC_UD);
                return;
            }
            mm_ldst(true, B, sm);
            t.rm = B;
            t.imm &= 3;
            emit_sse(&t, live); // the destination is a general register
            mmx_enter();
            return;
        default: { // two operands, the second register or memory
            mm_ldst(true, A, dm);
            if (in->rm_reg)
                mm_ldst(true, B, sm);
            else {
                // Low MMX unpack reads only the low 32 bits of its source.
                int size = opc >= 0x60 && opc <= 0x62 ? 2 : 3;
                vldst(size, true, B, addr_prepare(in, 1 << size));
            }
            t.reg = A;
            t.rm = B;
            t.rm_reg = true;
            if (opc == 0x70) {
                t.pfx = 0xF2; // pshuflw treats the low half as pshufw does
            } else if (opc >= 0x68 && opc <= 0x6A) { // the 64-bit "high half" is what punpckl takes after a shift
                E(0x7F600400u | A << 5 | A);
                E(0x7F600400u | B << 5 | B);
                t.opc = opc - 8;
            } else if (opc == 0x63 || opc == 0x67 || opc == 0x6B) { // the xmm form packs each register apart: pack them as one
                ins_elem(A, 1, B, 0, 8);
            }
            emit_sse(&t, live);
        }
    }
    mm_ldst(false, A, write);
    mmx_enter();
}

static void movi32(int rd, u32 imm8, int lsl) { E(0x4F000400u | (u32)(lsl / 8) << 13 | (imm8 >> 5) << 16 | (imm8 & 31) << 5 | (u32)rd); } // movi v.4s
static void logic_imm_w(u32 op, int rd, int rn, u32 imm) { // op: 0x12000000 and, 0x52000000 eor. imm must encode
    u32 enc;
    logimm(imm, 0, &enc);
    E(op | enc | (u32)rn << 5 | (u32)rd);
}

// rcpps, rsqrtps and their scalar forms as recip.h has them, which is as Rosetta does. With FEAT_AFP that is what frecpe and frsqrte compute
// under FPCR.AH, raising nothing, and NEP keeps a scalar's other lanes. A host without it, an M1, gets the same from the tables: all integer
// work, so FPSR is not touched, the mantissa by a load a lane, then the exponent and every special case for all four lanes at once.
static void emit_recip(int d, int s, bool rsqrt, bool scalar) {
    enum { BODY = V_S0, EXP = V_S1, A = V_S2, B = 27 };
    if (tr_fpcr_merges_scalar && !tr_recip_tables) {
        u32 op = (scalar ? 0x5EA1D800u : 0x4EA1D800u) | (rsqrt ? 1u << 29 : 0);
        if (scalar && d != s)
            scalar_fp_result(op, d, s, 4, true);
        else
            RR(op, d, s);
        return;
    }
    int lsb = rsqrt ? 13 : 12;
    movimm(S5, PRIV_VA + OFF_CONST + (rsqrt ? RECIP_ENTRIES * 4 : 0));
    if (scalar) {
        RR(0x1E260000u, S0, s); // fmov w, s
        ubfx(0, S1, S0, lsb, 11);
        E(0xB8607800u | S1 << 16 | S5 << 5 | S1); // ldr w, [table, index, lsl #2]
        RR(0x1E270000u, BODY, S1); // fmov s, w
    } else {
        for (int half = 0; half < 2; half++) {
            umov_d(S0, s, half);
            ubfx(0, S1, S0, lsb, 11);
            ubfx(1, S2, S0, 32 + lsb, 11);
            E(0xB8607800u | S1 << 16 | S5 << 5 | S1);
            E(0xB8607800u | S2 << 16 | S5 << 5 | S2);
            logic_sh(1, 1, 0, S1, S1, S2, 0, 32);
            if (half)
                E(0x4E081C00u | 1u << 20 | S1 << 5 | BODY); // ins v.d[1], x
            else
                RR(0x9E670000u, BODY, S1); // fmov d, x
        }
    }
    E(0x4F215400u | (u32)s << 5 | EXP); // shl #1, ushr #24: the exponent
    E(0x6F280400u | EXP << 5 | EXP);
    if (rsqrt) {
        E(0x6F3F2400u | EXP << 5 | A); // urshr #1: 190 - (e + 1) / 2 is (380 - e) / 2
        movi32(B, 190, 0);
        RRR(0x6EA08400u, A, B, A);
    } else {
        movi32(A, 253, 0);
        RRR(0x6EA08400u, A, A, EXP); // 253 - e
    }
    E(0x4F375400u | A << 5 | A); // shl #23
    RRR(0x4EA01C00u, BODY, BODY, A);
    movi32(A, rsqrt ? 254 : 252, 0); // infinity, and for rcp any result too small for a normal number: zero
    RRR(0x6EA03400u, A, EXP, A); // cmhi
    RRR(0x4E601C00u, BODY, BODY, A); // bic
    E(0x4EA09800u | EXP << 5 | A); // cmeq #0. Zero and denormals: infinity, 7f800000 out of the mask
    RRR(0x4E601C00u, BODY, BODY, A);
    E(0x4F385400u | A << 5 | B); // shl #24
    E(0x6F3F0400u | B << 5 | B); // ushr #1
    RRR(0x4EA01C00u, BODY, BODY, B);
    movi32(B, 0x80, 24); // the sign
    RRR(0x4E201C00u, B, B, s);
    RRR(0x4EA01C00u, BODY, BODY, B);
    if (rsqrt) { // below zero: the default NaN, ffc00000 out of the mask
        E(0x4EA0A800u | (u32)s << 5 | B); // cmlt #0
        RRR(0x4E601C00u, B, B, A); // but not the zeros
        RRR(0x4E601C00u, BODY, BODY, B);
        E(0x4F365400u | B << 5 | B); // shl #22
        RRR(0x4EA01C00u, BODY, BODY, B);
    }
    E(0x4F215400u | (u32)s << 5 | A); // a NaN comes back quiet, with its sign and payload
    movi32(B, 0xff, 24);
    RRR(0x6EA03400u, A, A, B); // cmhi: above infinity once the sign is shifted out
    movi32(B, 0x40, 16);
    RRR(0x4EA01C00u, B, B, s);
    RRR(0x6EA01C00u, BODY, B, A); // bit
    if (scalar)
        ins_elem(d, 0, BODY, 0, 4);
    else
        vmov(d, BODY);
}

void emit_sse(const Insn *in, int live) {
    int opc = in->opc, pfx = in->pfx, d = in->reg;
    if (in->op == OP_SSE && in->sub >= 3) {
        emit_sse41(in, live);
        return;
    }
    if (in->op == OP_SSE && in->sub) {
        emit_ssse3(in);
        return;
    }
    // MXCSR as the monitor's mxcsr_apply and mxcsr_read keep it: control bits in the context, status in FPSR, rounding and the flush bits in FPCR.
    // Under CR0.TS the first mrs or msr of those here traps as any FP instruction does, which is #NM, and nothing has changed by then.
    Addr control = {.base = CTX, .imm = (i64)__builtin_offsetof(EngineCtx, mxcsr)};
    if (in->op == OP_LDMXCSR) {
        ldst(1, 4, S0, addr_prepare(in, 4));
        // Here: every exception masked and no reserved bit, as nearly every load has it. The rest is the monitor's: #GP, and what an unmasked one means.
        logic_imm_w(0x52000000u, S1, S0, 0x1F80);
        logic_imm_w(0x12000000u, S2, S1, 0x1F80);
        logic_sh(0, 1, 0, S2, S2, S1, 1, 16);
        u32 *slow = tr_cc;
        cbz(1, 0, S2, 0);
        ldst(1, 4, S1, control); // FPCR only when rounding, FZ or DAZ change: writing it costs as much as the rest together
        logic_reg(0, 2, 0, S1, S1, S0);
        logic_imm_w(0x12000000u, S2, S1, 0xE000);
        logic_imm_w(0x12000000u, S1, S1, 0x40);
        logic_reg(0, 1, 0, S2, S2, S1);
        u32 *same = tr_cc;
        cbz(0, 0, S2, 0);
        movimm(S2, 2 | 4); // AH and NEP, then FIZ from DAZ, FZ, and RMode, whose two bits are RC's the other way round
        ubfx(0, S1, S0, 6, 1);
        logic_reg(0, 1, 0, S2, S2, S1);
        ubfx(0, S1, S0, 15, 1);
        logic_sh(0, 1, 0, S2, S2, S1, 0, 24);
        ubfx(0, S1, S0, 13, 1);
        logic_sh(0, 1, 0, S2, S2, S1, 0, 23);
        ubfx(0, S1, S0, 14, 1);
        logic_sh(0, 1, 0, S2, S2, S1, 0, 22);
        E(0xD51B4400u | S2); // msr fpcr
        *same |= ((u32)(tr_cc - same) & 0x7ffff) << 5;
        lsr_imm(0, S2, S0, 1); // FPSR: ZE, OE, UE and PE one place down, IE where it is, DE in bit 7
        logic_imm_w(0x12000000u, S2, S2, 0x1E);
        logic_imm_w(0x12000000u, S1, S0, 1);
        logic_reg(0, 1, 0, S2, S2, S1);
        ubfx(0, S1, S0, 1, 1);
        logic_sh(0, 1, 0, S2, S2, S1, 0, 7);
        E(0xD51B4420u | S2); // msr fpsr
        logic_imm_w(0x12000000u, S1, S0, 0xFFC0);
        ldst(0, 4, S1, control);
        u32 *done = tr_cc;
        b_rel(0);
        *slow |= ((u32)(tr_cc - slow) & 0x7ffff) << 5;
        svc(SVC_LDMXCSR);
        *done |= (u32)(tr_cc - done) & 0x3ffffff;
        return;
    }
    if (in->op == OP_STMXCSR) {
        Addr a = addr_prepare(in, 4);
        E(0xD53B4420u | S0); // mrs fpsr, before the store: #NM comes first, as it did through the monitor
        ldst(1, 4, S1, control);
        logic_imm_w(0x12000000u, S2, S0, 0x1F); // IE stays, the four above it go one place up: x + (x & 0x1e)
        logic_imm_w(0x12000000u, S3, S0, 0x1E);
        add_reg(0, 0, 0, S2, S2, S3, 0);
        ubfx(0, S3, S0, 7, 1); // IDC is DE
        logic_sh(0, 1, 0, S2, S2, S3, 0, 1);
        logic_reg(0, 1, 0, S0, S1, S2);
        ldst(0, 4, S0, a);
        return;
    }
    // Integer vector opcodes without a 66 prefix are MMX.
    bool intop = (opc >= 0x60 && opc <= 0x76) || (opc >= 0xD1 && opc <= 0xFE && opc != 0xE6);
    if (pfx == 0 && (intop || opc == 0x77 || opc == 0x7E || opc == 0x7F || opc == 0xC4 || opc == 0xC5)) {
        emit_mmx(in, live);
        return;
    }
    if (intop && pfx != 0x66 && !(opc == 0x6F || opc == 0x70 || opc == 0xD6 || opc == 0xF0)) {
        bad(in, "unsupported prefix on an integer SSE opcode");
        return;
    }
    switch (opc) {
        case 0x10:
        case 0x11: {
            bool load = opc == 0x10;
            int kind = pfx == 0xF3 ? 2 : pfx == 0xF2 ? 3 : 4;
            if (in->rm_reg) {
                int rd = load ? d : in->rm, rn = load ? in->rm : d;
                if (kind == 4)
                    vmov(rd, rn);
                else
                    ins_elem(rd, 0, rn, 0, kind == 2 ? 4 : 8);
            } else if (kind == 4)
                vldst(4, load, d, addr_prepare(in, 16));
            else
                vldst(kind, load, d, addr_prepare(in, 1 << kind));
            break;
        }
        case 0x12:
        case 0x13:
            if (opc == 0x12 && pfx == 0xF3) { // movsldup
                int s = src_op(in, 4, true);
                RRR(0x4E802800u, d, s, s); // trn1 .4s
            } else if (opc == 0x12 && pfx == 0xF2) { // movddup
                int s = src_op(in, 3, false);
                E(0x4E080400u | (u32)s << 5 | d);
            } else if (pfx == 0xF3 || pfx == 0xF2) {
                svc(SVC_UD);
            } else if (in->rm_reg) {
                if (opc == 0x12 && pfx == 0)
                    ins_elem(d, 0, in->rm, 1, 8); // movhlps
                else
                    svc(SVC_UD);
            } else if (opc == 0x12) {
                vldst(3, true, V_MEM, addr_prepare(in, 8));
                ins_elem(d, 0, V_MEM, 0, 8);
            } else
                vldst(3, false, d, addr_prepare(in, 8));
            break;
        case 0x14:
        case 0x15: {
            if (pfx != 0 && pfx != 0x66) {
                svc(SVC_UD);
                break;
            }
            int s = src_op(in, 4, true);
            u32 sz = pfx == 0x66 ? 3 : 2;
            RRR((opc == 0x14 ? 0x4E003800u : 0x4E007800u) | sz << 22, d, d, s);
            break;
        }
        case 0x16:
        case 0x17:
            if (opc == 0x16 && pfx == 0xF3) { // movshdup
                int s = src_op(in, 4, true);
                RRR(0x4E806800u, d, s, s); // trn2 .4s
            } else if (pfx == 0xF3 || pfx == 0xF2) {
                svc(SVC_UD);
            } else if (in->rm_reg) {
                if (opc == 0x16 && pfx == 0)
                    ins_elem(d, 1, in->rm, 0, 8); // movlhps
                else
                    svc(SVC_UD);
            } else if (opc == 0x16) {
                vldst(3, true, V_MEM, addr_prepare(in, 8));
                ins_elem(d, 1, V_MEM, 0, 8);
            } else {
                Addr a = addr_prepare(in, 8);
                ins_elem(V_S0, 0, d, 1, 8);
                vldst(3, false, V_S0, a);
            }
            break;
        case 0x28:
        case 0x29:
            if (pfx != 0 && pfx != 0x66) {
                svc(SVC_UD);
                break;
            }
            if (in->rm_reg) {
                if (opc == 0x28)
                    vmov(d, in->rm);
                else
                    vmov(in->rm, d);
            } else
                vldst(4, opc == 0x28, d, mem16(in, true));
            break;
        case 0x2A: {
            if (pfx == 0 || pfx == 0x66) { // cvtpi2ps / cvtpi2pd (MMX/m64 -> XMM)
                if (in->rm_reg)
                    mm_ldst(true, V_S0, in->rm & 7);
                else
                    vldst(3, true, V_S0, addr_prepare(in, 8));
                if (pfx == 0) {
                    RR(0x0E21D800u, V_S0, V_S0); // scvtf.2s
                    ins_elem(d, 0, V_S0, 0, 8);
                } else {
                    RR(0x0F20A400u, V_S0, V_S0); // sxtl.2d
                    RR(0x4E61D800u, d, V_S0);    // scvtf.2d
                }
                if (in->rm_reg)
                    mmx_enter();
                break;
            }
            bool x = in->sz == 8;
            int s = in->rm;
            if (!in->rm_reg) {
                ldst(1, x ? 8 : 4, S0, addr_prepare(in, x ? 8 : 4));
                s = S0;
            }
            bool dbl = pfx == 0xF2;
            scalar_fp_result((x ? 0x9E220000u : 0x1E220000u) | (dbl ? 1u << 22 : 0), d, s, dbl ? 8 : 4, false);
            break;
        }
        case 0x2B:
            if (in->rm_reg || (pfx != 0 && pfx != 0x66))
                svc(SVC_UD);
            else
                vldst(4, false, d, mem16(in, true));
            break;
        case 0x2C:
        case 0x2D: {
            if (pfx == 0 || pfx == 0x66) { // cvttps2pi/cvtps2pi / cvttpd2pi/cvtpd2pi (XMM/m -> MMX)
                if (pfx == 0) {
                    int s = src_op(in, 3, false);
                    RR(opc == 0x2C ? 0x0E21E800u : 0x2E21E800u, V_S0, s); // frint32z/x.2s
                    RR(0x0EA1B800u, V_S0, V_S0);                           // fcvtzs.2s
                } else {
                    int s = src_op(in, 4, true);
                    RR(opc == 0x2C ? 0x4E61E800u : 0x6E61E800u, V_S0, s); // frint32z/x.2d
                    RR(0x4EE1B800u, V_S0, V_S0);                           // fcvtzs.2d
                    RR(0x0EA12800u, V_S0, V_S0);                           // xtn.2s
                }
                mm_ldst(false, V_S0, d & 7);
                mmx_enter();
                break;
            }
            bool x = in->sz == 8, isd = pfx == 0xF2;
            int s = src_op(in, isd ? 3 : 2, false);
            u32 frint = (opc == 0x2C ? (x ? 0x1E294000u : 0x1E284000u) : (x ? 0x1E29C000u : 0x1E28C000u)) | (isd ? 1u << 22 : 0);
            if (tr_fpcr_merges_scalar)
                E(0x6F00E400u | V_S0); // movi #0: under NEP a scalar result keeps its register's upper lanes, which would chain every conversion to the one before
            RR(frint, V_S0, s);
            RR((x ? 0x9E380000u : 0x1E380000u) | (isd ? 1u << 22 : 0), S0, V_S0);
            if (x)
                mov_reg(1, d, S0);
            else
                mov_reg(0, d, S0);
            break;
        }
        case 0x2E:
        case 0x2F: {
            bool isd = pfx == 0x66;
            if (pfx != 0 && pfx != 0x66) {
                svc(SVC_UD);
                break;
            }
            int s = src_op(in, isd ? 3 : 2, false);
            // fcmp is quiet, fcmpe signals on every NaN: ucomis and comis respectively.
            E((opc == 0x2E ? 0x1E202000u : 0x1E202010u) | (isd ? 1u << 22 : 0) | (u32)s << 16 | (u32)d << 5);
            if (live & F_P)
                cset(R_PF, 7); // vc: ordered gives an odd byte, PF clear; unordered gives 0, PF set
            axflag();
            if (live & F_A)
                mov_reg(1, R_AF, R_PF);
            break;
        }
        case 0x50: {
            if (!in->rm_reg) {
                svc(SVC_UD);
                break;
            }
            umov_d(S0, in->rm, 0);
            umov_d(S1, in->rm, 1);
            if (pfx == 0) {
                ubfx(1, S2, S0, 31, 1);
                lsr_imm(1, S0, S0, 63);
                logic_sh(1, 1, 0, S2, S2, S0, 0, 1);
                ubfx(1, S0, S1, 31, 1);
                logic_sh(1, 1, 0, S2, S2, S0, 0, 2);
                lsr_imm(1, S1, S1, 63);
                logic_sh(1, 1, 0, d, S2, S1, 0, 3);
            } else {
                lsr_imm(1, S0, S0, 63);
                lsr_imm(1, S1, S1, 63);
                logic_sh(1, 1, 0, d, S0, S1, 0, 1);
            }
            break;
        }
        case 0x51: {
            int kind = pfx == 0xF3 ? 2 : pfx == 0xF2 ? 3 : 4;
            int s = src_op(in, kind, true);
            if (kind == 4)
                RR(pfx == 0x66 ? 0x6EE1F800u : 0x6EA1F800u, d, s);
            else
                scalar_fp_result(kind == 3 ? 0x1E61C000u : 0x1E21C000u, d, s, 1 << kind, true);
            break;
        }
        case 0x52:
        case 0x53: {
            if (pfx != 0 && pfx != 0xF3) {
                svc(SVC_UD);
                break;
            }
            emit_recip(d, src_op(in, pfx == 0xF3 ? 2 : 4, pfx != 0xF3), opc == 0x52, pfx == 0xF3);
            break;
        }
        case 0x54:
        case 0x55:
        case 0x56:
        case 0x57: {
            if (pfx != 0 && pfx != 0x66) {
                svc(SVC_UD);
                break;
            }
            int s = src_op(in, 4, true);
            if (opc == 0x54)
                RRR(0x4E201C00u, d, d, s);
            else if (opc == 0x55)
                RRR(0x4E601C00u, d, s, d); // bic d, s, d: ~d & s
            else if (opc == 0x56)
                RRR(0x4EA01C00u, d, d, s);
            else
                RRR(0x6E201C00u, d, d, s);
            break;
        }
        case 0x58:
            fp_arith(in, fp_add);
            break;
        case 0x59:
            fp_arith(in, fp_mul);
            break;
        case 0x5A:
            if (pfx == 0xF3) {
                int s = src_op(in, 2, false);
                scalar_fp_result(0x1E22C000u, d, s, 8, true);
            } else if (pfx == 0xF2) {
                int s = src_op(in, 3, false);
                scalar_fp_result(0x1E624000u, d, s, 4, true);
            } else if (pfx == 0) {
                int s = src_op(in, 3, false);
                RR(0x0E617800u, d, s); // fcvtl
            } else {
                int s = src_op(in, 4, true);
                RR(0x0E616800u, d, s); // fcvtn, clears the top half
            }
            break;
        case 0x5B: {
            int s = src_op(in, 4, true);
            if (pfx == 0)
                RR(0x4E21D800u, d, s);
            else {
                RR(pfx == 0x66 ? 0x6E21E800u : 0x4E21E800u, V_S0, s); // frint32x, frint32z
                RR(0x4EA1B800u, d, V_S0); // fcvtzs
            }
            break;
        }
        case 0x5C:
            fp_arith(in, fp_sub);
            break;
        case 0x5D:
            fp_arith(in, fp_min);
            break;
        case 0x5E:
            fp_arith(in, fp_div);
            break;
        case 0x5F:
            fp_arith(in, fp_max);
            break;
        case 0x7C: // haddpd, haddps
        case 0x7D: { // hsubpd, hsubps
            if (pfx != 0x66 && pfx != 0xF2) {
                svc(SVC_UD);
                break;
            }
            int s = src_op(in, 4, true);
            u32 fsz = pfx == 0x66 ? 1u << 22 : 0;
            if (opc == 0x7C)
                RRR(0x6E20D400u | fsz, d, d, s); // faddp
            else {
                u32 zsz = pfx == 0x66 ? 3u << 22 : 2u << 22;
                RRR(0x4E001800u | zsz, V_S0, d, s);
                RRR(0x4E005800u | zsz, V_S1, d, s);
                RRR(0x4EA0D400u | fsz, d, V_S0, V_S1); // fsub, even minus odd
            }
            break;
        }
        case 0xD0: // addsubpd, addsubps
            if (pfx != 0x66 && pfx != 0xF2)
                svc(SVC_UD);
            else
                emit_addsub(in);
            break;
        case 0xF0: // lddqu
            if (pfx != 0xF2 || in->rm_reg)
                svc(SVC_UD);
            else
                vldst(4, true, d, addr_prepare(in, 16));
            break;
        // punpck
        case 0x60:
        case 0x61:
        case 0x62:
        case 0x6C:
        case 0x68:
        case 0x69:
        case 0x6A:
        case 0x6D: {
            int s = src_op(in, 4, true);
            u32 sz = opc == 0x60 || opc == 0x68 ? 0 : opc == 0x61 || opc == 0x69 ? 1 : opc == 0x62 || opc == 0x6A ? 2 : 3;
            bool hi = opc >= 0x68 && opc != 0x6C;
            RRR((hi ? 0x4E007800u : 0x4E003800u) | sz << 22, d, d, s);
            break;
        }
        case 0x63:
            pack(in, 0x0E214800u, 0x4E214800u);
            break; // packsswb
        case 0x6B:
            pack(in, 0x0E614800u, 0x4E614800u);
            break; // packssdw
        case 0x67:
            pack(in, 0x2E212800u, 0x6E212800u);
            break; // packuswb
        case 0x64:
        case 0x65:
        case 0x66: {
            int s = src_op(in, 4, true);
            RRR(0x4E203400u | (u32)(opc - 0x64) << 22, d, d, s);
            break;
        }
        case 0x6E: {
            bool x = in->sz == 8;
            if (in->rm_reg)
                RR(x ? 0x9E670000u : 0x1E270000u, d, in->rm);
            else
                vldst(x ? 3 : 2, true, d, addr_prepare(in, x ? 8 : 4));
            break;
        }
        case 0x6F:
        case 0x7F: {
            if (pfx == 0) {
                bad(in, "MMX instruction");
                break;
            }
            if (pfx != 0x66 && pfx != 0xF3) {
                svc(SVC_UD);
                break;
            }
            if (in->rm_reg) {
                if (opc == 0x6F)
                    vmov(d, in->rm);
                else
                    vmov(in->rm, d);
            } else
                vldst(4, opc == 0x6F, d, mem16(in, pfx == 0x66));
            break;
        }
        case 0x70: {
            if (pfx == 0) {
                bad(in, "pshufw (MMX)");
                break;
            }
            int s = src_op(in, 4, true), imm = (int)in->imm & 0xff;
            if (pfx == 0x66)
                shuffle32(d, s, s, imm);
            else
                shuffle16(d, s, imm, pfx == 0xF3);
            break;
        }
        case 0x71:
        case 0x72:
        case 0x73: {
            int sub = d & 7;
            int esize = opc == 0x71 ? 16 : opc == 0x72 ? 32 : 64;
            if (opc == 0x73 && (sub == 3 || sub == 7)) {
                int n = (int)(in->imm & 0xff), rm = in->rm;
                if (n > 15) {
                    E(0x6E201C00u | rm << 16 | rm << 5 | rm);
                    break;
                }
                E(0x6E201C00u | V_S0 << 16 | V_S0 << 5 | V_S0);
                if (n == 0)
                    break;
                if (sub == 3)
                    E(0x6E000000u | V_S0 << 16 | (u32)n << 11 | rm << 5 | rm); // psrldq
                else
                    E(0x6E000000u | (u32)rm << 16 | (u32)(16 - n) << 11 | V_S0 << 5 | rm); // pslldq
                break;
            }
            int kind = sub == 6 ? 0 : sub == 2 ? 1 : sub == 4 && opc != 0x73 ? 2 : -1;
            if (kind < 0) {
                svc(SVC_UD);
                break;
            }
            emit_shift_imm(in, esize, kind);
            break;
        }
        case 0x74:
        case 0x75:
        case 0x76: {
            int s = src_op(in, 4, true);
            RRR(0x6E208C00u | (u32)(opc - 0x74) << 22, d, d, s);
            break;
        }
        case 0x7E:
            if (pfx == 0xF3) { // movq xmm, xmm/m64
                if (in->rm_reg)
                    RR(0x1E604000u, d, in->rm);
                else
                    vldst(3, true, d, addr_prepare(in, 8));
            } else if (pfx == 0x66) {
                bool x = in->sz == 8;
                if (in->rm_reg)
                    RR(x ? 0x9E660000u : 0x1E260000u, in->rm, d);
                else
                    vldst(x ? 3 : 2, false, d, addr_prepare(in, x ? 8 : 4));
            } else
                bad(in, "MMX instruction");
            break;
        case 0xC2:
            emit_cmp_pred(in);
            break;
        case 0xC4: {
            if (pfx != 0x66) {
                bad(in, "pinsrw (MMX)");
                break;
            }
            int s = in->rm;
            if (!in->rm_reg) {
                ldst(1, 2, S0, addr_prepare(in, 2));
                s = S0;
            }
            E(0x4E021C00u | ((u32)(in->imm & 7) << 18) | (u32)s << 5 | d); // ins v.h[i], w
            break;
        }
        case 0xC5: {
            if (pfx != 0x66 || !in->rm_reg) {
                bad(in, "pextrw form");
                break;
            }
            E(0x0E023C00u | ((u32)(in->imm & 7) << 18) | (u32)in->rm << 5 | d); // umov w, v.h[i]
            break;
        }
        case 0xC6: {
            if (pfx != 0 && pfx != 0x66) {
                svc(SVC_UD);
                break;
            }
            int s = src_op(in, 4, true);
            if (pfx == 0)
                shuffle32(d, d, s, (int)in->imm & 0xff);
            else {
                ins_elem(V_S0, 0, d, (int)in->imm & 1, 8);
                ins_elem(V_S0, 1, s, ((int)in->imm >> 1) & 1, 8);
                vmov(d, V_S0);
            }
            break;
        }
        case 0xD1:
            emit_shift_xmm(in, 16, 1);
            break;
        case 0xD2:
            emit_shift_xmm(in, 32, 1);
            break;
        case 0xD3:
            emit_shift_xmm(in, 64, 1);
            break;
        case 0xE1:
            emit_shift_xmm(in, 16, 2);
            break;
        case 0xE2:
            emit_shift_xmm(in, 32, 2);
            break;
        case 0xF1:
            emit_shift_xmm(in, 16, 0);
            break;
        case 0xF2:
            emit_shift_xmm(in, 32, 0);
            break;
        case 0xF3:
            emit_shift_xmm(in, 64, 0);
            break;
        case 0xD6:
            if (pfx == 0xF3) { // movq2dq xmm, mm
                if (!in->rm_reg) {
                    svc(SVC_UD);
                    break;
                }
                mm_ldst(true, V_S0, in->rm & 7);
                RR(0x1E604000u, d, V_S0); // fmov d_d, d_s0 (zeroes upper 64 bits)
                mmx_enter();
            } else if (pfx == 0xF2) { // movdq2q mm, xmm
                if (!in->rm_reg) {
                    svc(SVC_UD);
                    break;
                }
                mm_ldst(false, in->rm, d & 7);
                mmx_enter();
            } else if (pfx != 0x66) {
                svc(SVC_UD);
            } else if (in->rm_reg)
                RR(0x1E604000u, in->rm, d);
            else
                vldst(3, false, d, addr_prepare(in, 8));
            break;
        case 0xD7:
            if (!in->rm_reg)
                svc(SVC_UD);
            else
                emit_pmovmskb(d, in->rm);
            break;
        case 0xE4:
        case 0xE5: {
            int s = src_op(in, 4, true);
            u32 lo = opc == 0xE4 ? 0x2E60C000u : 0x0E60C000u, hi = opc == 0xE4 ? 0x6E60C000u : 0x4E60C000u;
            RRR(lo, V_S0, d, s);
            RRR(hi, V_S1, d, s);
            RRR(0x4E405800u, d, V_S0, V_S1); // uzp2 .8h
            break;
        }
        case 0xE6: {
            if (pfx == 0xF3) {
                int s = src_op(in, 3, false);
                E(0x0F20A400u | (u32)s << 5 | V_S0); // sshll
                RR(0x4E61D800u, d, V_S0);
            } else if (pfx == 0x66 || pfx == 0xF2) {
                int s = src_op(in, 4, true);
                RR(pfx == 0x66 ? 0x4E61E800u : 0x6E61E800u, V_S0, s); // frint32z, frint32x
                RR(0x4EE1B800u, V_S0, V_S0); // fcvtzs .2d
                RR(0x0EA12800u, d, V_S0); // xtn
            } else
                svc(SVC_UD);
            break;
        }
        case 0xE7:
            if (in->rm_reg)
                svc(SVC_UD);
            else
                vldst(4, false, d, mem16(in, true));
            break;
        case 0xF4: {
            int s = src_op(in, 4, true);
            RR(0x0EA12800u, V_S0, d);
            RR(0x0EA12800u, V_S1, s);
            RRR(0x2EA0C000u, d, V_S0, V_S1);
            break;
        }
        case 0xF5: {
            int s = src_op(in, 4, true);
            RRR(0x0E60C000u, V_S0, d, s);
            RRR(0x4E60C000u, V_S1, d, s);
            RRR(0x4EA0BC00u, d, V_S0, V_S1);
            break;
        }
        case 0xF6: {
            int s = src_op(in, 4, true);
            RRR(0x6E207400u, V_S0, d, s);
            RR(0x6E202800u, V_S0, V_S0);
            RR(0x6E602800u, V_S0, V_S0);
            RR(0x6EA02800u, d, V_S0);
            break;
        }
        case 0xF7:
            if (pfx != 0x66 || !in->rm_reg)
                svc(SVC_UD);
            else
                emit_maskmov_bytes(in, d, in->rm, true);
            break;
        default: {
            // The plain three-register integer table. 0 means no such opcode here.
            u32 enc = 0;
            switch (opc) {
                case 0xD4:
                    enc = 0x4EE08400u;
                    break;
                case 0xD5:
                    enc = 0x4E609C00u;
                    break;
                case 0xD8:
                    enc = 0x6E202C00u;
                    break;
                case 0xD9:
                    enc = 0x6E602C00u;
                    break;
                case 0xDA:
                    enc = 0x6E206C00u;
                    break;
                case 0xDB:
                    enc = 0x4E201C00u;
                    break;
                case 0xDC:
                    enc = 0x6E200C00u;
                    break;
                case 0xDD:
                    enc = 0x6E600C00u;
                    break;
                case 0xDE:
                    enc = 0x6E206400u;
                    break;
                case 0xE0:
                    enc = 0x6E201400u;
                    break;
                case 0xE3:
                    enc = 0x6E601400u;
                    break;
                case 0xE8:
                    enc = 0x4E202C00u;
                    break;
                case 0xE9:
                    enc = 0x4E602C00u;
                    break;
                case 0xEA:
                    enc = 0x4E606C00u;
                    break;
                case 0xEB:
                    enc = 0x4EA01C00u;
                    break;
                case 0xEC:
                    enc = 0x4E200C00u;
                    break;
                case 0xED:
                    enc = 0x4E600C00u;
                    break;
                case 0xEE:
                    enc = 0x4E606400u;
                    break;
                case 0xEF:
                    enc = 0x6E201C00u;
                    break;
                case 0xF8:
                    enc = 0x6E208400u;
                    break;
                case 0xF9:
                    enc = 0x6E608400u;
                    break;
                case 0xFA:
                    enc = 0x6EA08400u;
                    break;
                case 0xFB:
                    enc = 0x6EE08400u;
                    break;
                case 0xFC:
                    enc = 0x4E208400u;
                    break;
                case 0xFD:
                    enc = 0x4E608400u;
                    break;
                case 0xFE:
                    enc = 0x4EA08400u;
                    break;
                case 0xDF: {
                    int s = src_op(in, 4, true);
                    RRR(0x4E601C00u, d, s, d);
                    return;
                }
                default:
                    bad(in, "untranslated SSE opcode");
                    return;
            }
            int s = src_op(in, 4, true);
            RRR(enc, d, d, s);
        }
    }
}

// ---- AVX / AVX2 / FMA3 / F16C (OP_VEX) ----
// ymm0-15 have their low halves in v0-v15. The upper halves of ymm0-7 are v16-v23 (YMM_PINNED and V_YMM_HI in engine_abi.h) and those of
// ymm8-15 are in EngineCtx.ymm_hi. V_VA, V_VB and V_VC are registers emit_sse never touches, so they hold operands across a lane handed to
// it. V_VD, V_V0 and V_V1 are emit_sse's own scratch under other names: nothing in them outlives a call into emit_sse, nor V_V0 one into a
// helper that uses V_S2 (emit_dp_128, emit_mpsadbw_128, emit_vex_vshift_lane).
enum { V_VA = 28, V_VB = 29, V_VC = 31, V_VD = V_MEM, V_V0 = V_S2, V_V1 = 27 };

static void vzero(int v) { E(0x4F00E400u | (u32)v); } // movi: an eor of a register with itself still waits for that register

static bool ymm_pinned(int ymm) { return ymm < YMM_PINNED; }

// An upper half copied to or from v: a move for a register that has its own, the context for the rest.
static void ymm_hi_ldst(bool load, int v, int ymm) {
    if (ymm_pinned(ymm)) {
        if (load)
            vmov(v, V_YMM_HI + ymm);
        else
            vmov(V_YMM_HI + ymm, v);
        return;
    }
    Addr a = {.base = CTX, .imm = (i64)__builtin_offsetof(EngineCtx, ymm_hi) + ymm * 16};
    vldst(4, load, v, a);
}

static void ymm_hi_zero(int ymm) {
    int v = ymm_pinned(ymm) ? V_YMM_HI + ymm : V_V0;
    vzero(v);
    ymm_hi_ldst(false, v, ymm);
}

// The register an upper half can be read from: its own, or tmp loaded.
static int ymm_hi_in(int ymm, int tmp) {
    if (ymm_pinned(ymm))
        return V_YMM_HI + ymm;
    ymm_hi_ldst(true, tmp, ymm);
    return tmp;
}

// The register to build an upper half in: its own, or tmp, which ymm_hi_ldst then stores.
static int ymm_hi_at(int ymm, int tmp) { return ymm_pinned(ymm) ? V_YMM_HI + ymm : tmp; }

static void align32(int r) {
    ubfx(1, S0, r, 0, 5);
    cbz(0, 1, S0, 2);
    svc(SVC_GP0);
}

// Load 128-bit (L=0) or 256-bit (L=1) rm operand into (lo_v, hi_v).
// For memory operands with check==true, enforces 16-byte (L=0) or 32-byte (L=1) alignment.
// Uses atomic LDP for 256-bit memory loads.
static void vex_load_rm(const Insn *in, int lo_v, int hi_v, bool check) {
    if (in->rm_reg) {
        vmov(lo_v, in->rm);
        if (in->vex_l)
            ymm_hi_ldst(true, hi_v, in->rm);
        return;
    }
    int r = addr_reg(in);
    if (check) {
        if (in->vex_l) align32(r);
        else align16(r);
    }
    if (in->vex_l)
        E(0xAD400000u | (u32)hi_v << 10 | (u32)r << 5 | (u32)lo_v); // ldp q_lo, q_hi, [r]
    else
        vldst(4, true, lo_v, (Addr){.base = r});
}

typedef struct {
    int lo, hi;
} Halves;

// Where the halves of the rm operand are, with nothing copied: its own registers, or tmp_lo and tmp_hi after the one load of a memory
// operand. An upper half kept in the context comes into tmp_hi.
static Halves vex_rm(const Insn *in, int tmp_lo, int tmp_hi) {
    if (in->rm_reg)
        return (Halves){in->rm, in->vex_l ? ymm_hi_in(in->rm, tmp_hi) : -1};
    vex_load_rm(in, tmp_lo, tmp_hi, false);
    return (Halves){tmp_lo, tmp_hi};
}

// Full 32-predicate AVX FP comparison (vcmpps/vcmppd/vcmpss/vcmpsd) on a single 128-bit or scalar lane.
static void emit_vex_cmp_lane(int dst, int a, int b, int kind, bool isd, int pred) {
    u32 sz = isd ? 1u << 22 : 0;
    u32 eq = (kind == 4 ? 0x4E20E400u : 0x5E20E400u) | sz;
    u32 ge = (kind == 4 ? 0x6E20E400u : 0x7E20E400u) | sz;
    u32 gt = (kind == 4 ? 0x6EA0E400u : 0x7EA0E400u) | sz;
    int t = V_S0;
    switch (pred & 15) {
        case 0: // EQ_O
            RRR(eq, t, a, b);
            break;
        case 1: // LT_O
            RRR(gt, t, b, a);
            break;
        case 2: // LE_O
            RRR(ge, t, b, a);
            break;
        case 3: // UNORD
        case 7: // ORD
            RRR(eq, t, a, a);
            RRR(eq, V_S1, b, b);
            RRR(0x4E201C00u, t, t, V_S1); // and
            if ((pred & 15) == 3)
                RR(0x6E205800u, t, t); // mvn
            break;
        case 4: // NEQ_U: !(a == b)
            RRR(eq, t, a, b);
            RR(0x6E205800u, t, t);
            break;
        case 5: // NLT_U: !(a < b)
            RRR(gt, t, b, a);
            RR(0x6E205800u, t, t);
            break;
        case 6: // NLE_U: !(a <= b)
            RRR(ge, t, b, a);
            RR(0x6E205800u, t, t);
            break;
        case 8: // EQ_U: unordered || (a == b) == !((a < b) || (a > b))
            RRR(gt, t, a, b);
            RRR(gt, V_S1, b, a);
            RRR(0x4EA01C00u, t, t, V_S1); // orr
            RR(0x6E205800u, t, t);        // mvn
            break;
        case 9: // NGE_U: !(a >= b)
            RRR(ge, t, a, b);
            RR(0x6E205800u, t, t);
            break;
        case 10: // NGT_U: !(a > b)
            RRR(gt, t, a, b);
            RR(0x6E205800u, t, t);
            break;
        case 11: // FALSE
            vzero(t);
            break;
        case 12: // NEQ_O: (a < b) || (a > b)
            RRR(gt, t, a, b);
            RRR(gt, V_S1, b, a);
            RRR(0x4EA01C00u, t, t, V_S1);
            break;
        case 13: // GE_O
            RRR(ge, t, a, b);
            break;
        case 14: // GT_O
            RRR(gt, t, a, b);
            break;
        case 15: // TRUE
            vzero(t);
            RR(0x6E205800u, t, t);
            break;
    }
    if (kind == 4)
        vmov(dst, t);
    else {
        vmov(dst, a);
        ins_elem(dst, 0, t, 0, kind == 2 ? 4 : 8);
    }
}

// Emit VEX ptest / vtestps / vtestpd flags from accumulated (and_v, bic_v) vectors.
static void emit_vex_ptest_flags(int and_v, int bic_v, int live) {
    umov_d(S0, and_v, 0);
    umov_d(S1, and_v, 1);
    logic_sh(1, 1, 0, S0, S0, S1, 0, 0);
    umov_d(S1, bic_v, 0);
    umov_d(S2, bic_v, 1);
    logic_sh(1, 1, 0, S1, S1, S2, 0, 0);
    add_imm(1, 1, 1, XZR, S0, 0);
    cset(S0, 0); // ZF = (and == 0)
    add_imm(1, 1, 1, XZR, S1, 0);
    cset(S1, 1); // ARM C = !CF = (bic != 0)
    lsl_imm(1, S0, S0, 30);
    logic_sh(1, 1, 0, S0, S0, S1, 0, 29);
    E(0xD51B4200u | S0); // msr nzcv
    if (live & (F_P | F_A)) {
        movimm(R_PF, 1);
        mov_reg(1, R_AF, R_PF);
    }
}

// AVX2 variable shift on one 128-bit lane: dst = src << / >> cnt.
// kind: 0 = left (vpsllv), 1 = logical right (vpsrlv), 2 = arithmetic right (vpsravd).
static void emit_vex_vshift_lane(int dst, int src, int cnt, bool is64, int kind) {
    if (!is64) {
        // Clamp each 32-bit unsigned shift count to 32 (so USHL/SSHL yields 0 / sign-bit).
        movimm(S0, 0x0000002000000020ULL);
        fmov_to_d(V_S0, S0);
        ins_x(V_S0, 1, S0);
        RRR(0x6EA06C00u, V_S1, cnt, V_S0); // umin .4s
        if (kind)
            RR(0x6EA0B800u, V_S1, V_S1); // neg .4s
        RRR((kind == 2 ? 0x4EA04400u : 0x6EA04400u), dst, src, V_S1);
    } else {
        // 64-bit lanes: clamp unsigned count to 64 via cmhi + bit.
        movimm(S0, 64);
        fmov_to_d(V_S0, S0);
        ins_x(V_S0, 1, S0);
        RRR(0x6EE03400u, V_S2, cnt, V_S0); // cmhi .2d (cnt > 64)
        vmov(V_S1, cnt);
        RRR(0x6EA01C00u, V_S1, V_S0, V_S2); // bit: replace >64 with 64
        if (kind)
            RR(0x6EE0B800u, V_S1, V_S1); // neg .2d
        RRR(0x6EE04400u, dst, src, V_S1); // ushl .2d
    }
}

// FMA3 single 128-bit packed lane: computes +/- (a * b) +/- c into dst. NEON accumulates in place, so c goes into dst first: a result moved
// out of a scratch register afterwards would add a register move to every chain of these, at two cycles each.
static void emit_vex_fma_packed_lane(int dst, int a, int b, int c, int var, bool dbl) {
    u32 sz = dbl ? 1u << 22 : 0;
    bool alternate = var == 6 || var == 7, negate = var == 0xA || var == 0xE;
    if ((a == dst || b == dst) && (dst != c || alternate || negate)) { // dst is about to change under an operand
        vmov(V_S1, dst);
        if (a == dst) a = V_S1;
        if (b == dst) b = V_S1;
        if (c == dst) c = V_S1;
    }
    if (alternate) {
        // fmaddsub (6): even = a*b - c, odd = a*b + c
        // fmsubadd (7): even = a*b + c, odd = a*b - c
        if (dbl) {
            movimm(S0, var == 6 ? 0x8000000000000000ULL : 0ULL);
            fmov_to_d(V_S0, S0);
            movimm(S0, var == 6 ? 0ULL : 0x8000000000000000ULL);
            ins_x(V_S0, 1, S0);
        } else {
            movimm(S0, var == 6 ? 0x0000000080000000ULL : 0x8000000000000000ULL);
            fmov_to_d(V_S0, S0);
            ins_x(V_S0, 1, S0);
        }
        RRR(0x4E20E400u | sz, V_S2, c, c); // fcmeq: a NaN addend passes through with its sign, as on a CPU, so only numbers are negated
        RRR(0x4E201C00u, V_S0, V_S0, V_S2);
        RRR(0x6E201C00u, dst, c, V_S0); // eor sign bits
    } else if (negate) {
        RR(0x6EA0F800u | sz, dst, c); // fneg
    } else {
        vmov(dst, c);
    }
    bool sub_ab = (var == 0xC || var == 0xE);
    RRR((sub_ab ? 0x4EA0CC00u : 0x4E20CC00u) | sz, dst, a, b); // fmls or fmla
}

// 256-bit vpermd / vpermps: indices in idx_v, 32-byte table in {V_V0, V_V1}, which tbl needs consecutive.
static void emit_vex_permd_lane(int dst, int idx_v) {
    // Convert 4 x 32-bit indices (each & 7) into 16 byte indices for 2-reg TBL over {V_V0, V_V1}.
    // Step 1: mask low 3 bits and multiply by 4 (byte offset of each dword).
    movimm(S0, 0x0000000700000007ULL);
    fmov_to_d(V_S0, S0);
    ins_x(V_S0, 1, S0);
    RRR(0x4E201C00u, V_S1, idx_v, V_S0); // and .16b
    E(0x4F225400u | (u32)V_S1 << 5 | (u32)V_S1); // shl .4s, #2
    // Step 2: broadcast byte 0->0..3, byte 4->4..7, byte 8->8..11, byte 12->12..15 via TBL.
    movimm(S0, 0x0404040400000000ULL);
    fmov_to_d(V_S0, S0);
    movimm(S0, 0x0C0C0C0C08080808ULL);
    ins_x(V_S0, 1, S0);
    RRR(0x4E000000u, V_S1, V_S1, V_S0); // tbl V_S1.16b, {V_S1.16b}, V_S0.16b
    // Step 3: add {0,1,2,3} to each dword.
    movimm(S0, 0x0302010003020100ULL);
    fmov_to_d(V_S0, S0);
    ins_x(V_S0, 1, S0);
    RRR(0x4E208400u, V_S1, V_S1, V_S0); // add .16b
    // Step 4: 2-register TBL from {V_V0, V_V1}.
    E(0x4E002000u | (u32)V_S1 << 16 | (u32)V_V0 << 5 | (u32)dst);
}

// Helper: emit 16-bit/32-bit/64-bit widening for one lane of vpmovsx/vpmovzx.
static void emit_vex_pmovx_lane(int dst, int src, int k, bool is_zx) {
    static const u8 from[6] = {0, 0, 0, 1, 1, 2}, to[6] = {1, 2, 3, 2, 3, 3};
    u32 base = is_zx ? 0x2F00A400u : 0x0F00A400u;
    vmov(V_S0, src);
    for (int w = from[k]; w < to[k]; w++)
        RR(base | 1u << (19 + w), V_S0, V_S0);
    vmov(dst, V_S0);
}

// One lane through emit_sse: dst = a op b, whichever of the three are one register. tmp is neither a nor b. A chain of register moves
// costs two cycles a link here, so the lane runs in place wherever it can.
static void vex_lane(const Insn *in, int sse_sub, int live, int dst, int a, int b, int tmp) {
    int t = dst == b && dst != a ? tmp : dst;
    Insn x = *in;
    x.op = OP_SSE;
    x.sub = (u8)sse_sub;
    x.reg = (u8)t;
    x.rm = (u8)b;
    x.rm_reg = true;
    vmov(t, a);
    emit_sse(&x, live);
    vmov(dst, t);
}

// The in-lane forms, d = vvvv op rm, a lane at a time. hi is the instruction for the upper lane: in itself, but for vshufpd.
static void vex_lanes(const Insn *in, const Insn *hi, int sse_sub, int live) {
    int d = in->reg, a = in->vvvv;
    Halves b = vex_rm(in, V_VA, V_VB);
    vex_lane(in, sse_sub, live, d, a, b.lo, V_VA); // V_VA is free whenever d can be b.lo, which is then a register
    if (!in->vex_l) {
        ymm_hi_zero(d);
        return;
    }
    int hd = ymm_hi_at(d, V_VC), ha = ymm_hi_in(a, V_VC);
    vex_lane(hi, sse_sub, live, hd, ha, b.hi, V_VA);
    ymm_hi_ldst(false, hd, d);
}

void emit_vex(const Insn *in, int live) {
    int map = in->vex_map, opc = in->opc, pfx = in->pfx;
    int d = in->reg, vvvv = in->vvvv;
    bool L = in->vex_l, W = in->vex_w;

    // Touch NEON immediately so CR0.TS=1 always traps #NM before any memory/GPR/GP side effect.
    E(0x4F00E400u | V_V0); // movi #0

    // ---- Map 1 (0F) ----
    if (map == 1) {
        if (opc == 0x77) { // vzeroupper (L=0) / vzeroall (L=1)
            if (L) {
                for (int i = 0; i < 16; i++)
                    vzero(i);
            }
            for (int i = 0; i < YMM_PINNED; i++)
                vzero(V_YMM_HI + i);
            // The upper halves kept in the context, by paired 32-byte stores.
            movimm(S0, (u64)__builtin_offsetof(EngineCtx, ymm_hi) + YMM_PINNED * 16);
            add_reg(1, 0, 0, S0, CTX, S0, 0);
            for (int i = 0; i < 16 - YMM_PINNED; i += 2) // stp at i * 16 bytes
                E(0xAD000000u | (u32)i << 15 | (u32)V_V0 << 10 | (u32)S0 << 5 | (u32)V_V0);
            return;
        }

        // Fast-path zeroing idioms: vpxor / vxorps / vxorpd with rm_reg && vvvv == rm
        if (in->rm_reg && vvvv == in->rm &&
            ((opc == 0xEF && pfx == 0x66) || (opc == 0x57 && (pfx == 0 || pfx == 0x66)))) {
            vzero(d);
            ymm_hi_zero(d);
            return;
        }

        // Moves: vmovups/upd/dqu/aps/apd/dqa/lddqu/movnt*
        if (opc == 0x10 || opc == 0x11 || opc == 0x28 || opc == 0x29 || opc == 0x6F || opc == 0x7F ||
            opc == 0x2B || opc == 0xE7 || opc == 0xF0) {
            // Scalar vmovss / vmovsd (0x10 / 0x11 with F3 / F2)
            if ((opc == 0x10 || opc == 0x11) && (pfx == 0xF3 || pfx == 0xF2)) {
                int kind = pfx == 0xF3 ? 2 : 3;
                int bytes = pfx == 0xF3 ? 4 : 8;
                if (in->rm_reg) {
                    int dst = opc == 0x10 ? d : in->rm;
                    int lo_src = opc == 0x10 ? in->rm : d;
                    int t = dst == lo_src && dst != vvvv ? V_VA : dst;
                    vmov(t, vvvv);
                    ins_elem(t, 0, lo_src, 0, bytes);
                    vmov(dst, t);
                    ymm_hi_zero(dst);
                } else if (opc == 0x10) {
                    vldst(kind, true, d, addr_prepare(in, bytes));
                    ymm_hi_zero(d);
                } else {
                    vldst(kind, false, d, addr_prepare(in, bytes));
                }
                return;
            }
            bool load = (opc == 0x10 || opc == 0x28 || opc == 0x6F || opc == 0xF0);
            bool aligned = (opc == 0x28 || opc == 0x29 || opc == 0x2B || opc == 0xE7 ||
                            ((opc == 0x6F || opc == 0x7F) && pfx == 0x66));
            if (in->rm_reg) {
                if (opc == 0x2B || opc == 0xE7 || opc == 0xF0) { svc(SVC_UD); return; }
                int dst = load ? d : in->rm;
                int src = load ? in->rm : d;
                vmov(dst, src);
                if (L)
                    ymm_hi_ldst(false, ymm_hi_in(src, V_VA), dst);
                else
                    ymm_hi_zero(dst);
                return;
            }
            int r = addr_reg(in);
            if (aligned && (in->riprel || !aligned_already(in, L ? 5 : 4))) {
                if (L) align32(r);
                else align16(r);
            }
            if (load) {
                if (L) {
                    int h = ymm_hi_at(d, V_VA);
                    E(0xAD400000u | (u32)h << 10 | (u32)r << 5 | (u32)d); // ldp
                    ymm_hi_ldst(false, h, d);
                } else {
                    vldst(4, true, d, (Addr){.base = r});
                    ymm_hi_zero(d);
                }
            } else {
                if (L)
                    E(0xAD000000u | (u32)ymm_hi_in(d, V_VA) << 10 | (u32)r << 5 | (u32)d); // stp
                else
                    vldst(4, false, d, (Addr){.base = r});
            }
            return;
        }

        // vmovlps/lpd/hlps/sldup/ddup (0x12, 0x13), vmovhps/hpd/lhps/shdup (0x16, 0x17)
        if (opc == 0x12 || opc == 0x13 || opc == 0x16 || opc == 0x17) {
            if (opc == 0x12 && pfx == 0xF3) { // vmovsldup (in-lane unary)
                vex_load_rm(in, V_VA, V_VB, false);
                RRR(0x4E802800u, d, V_VA, V_VA);
                if (L) { RRR(0x4E802800u, V_VB, V_VB, V_VB); ymm_hi_ldst(false, V_VB, d); }
                else ymm_hi_zero(d);
                return;
            }
            if (opc == 0x16 && pfx == 0xF3) { // vmovshdup (in-lane unary)
                vex_load_rm(in, V_VA, V_VB, false);
                RRR(0x4E806800u, d, V_VA, V_VA);
                if (L) { RRR(0x4E806800u, V_VB, V_VB, V_VB); ymm_hi_ldst(false, V_VB, d); }
                else ymm_hi_zero(d);
                return;
            }
            if (opc == 0x12 && pfx == 0xF2) { // vmovddup
                if (!L) {
                    if (in->rm_reg) vmov(V_VA, in->rm);
                    else vldst(3, true, V_VA, addr_prepare(in, 8));
                    E(0x4E080400u | (u32)V_VA << 5 | (u32)d);
                    ymm_hi_zero(d);
                } else {
                    vex_load_rm(in, V_VA, V_VB, false);
                    E(0x4E080400u | (u32)V_VA << 5 | (u32)d);
                    E(0x4E080400u | (u32)V_VB << 5 | (u32)V_VB);
                    ymm_hi_ldst(false, V_VB, d);
                }
                return;
            }
            if (opc == 0x13) { // vmovlps/vmovlpd store m64
                if (in->rm_reg) { svc(SVC_UD); return; }
                vldst(3, false, d, addr_prepare(in, 8));
                return;
            }
            if (opc == 0x17) { // vmovhps/vmovhpd store m64
                if (in->rm_reg) { svc(SVC_UD); return; }
                Addr a = addr_prepare(in, 8);
                ins_elem(V_VA, 0, d, 1, 8);
                vldst(3, false, V_VA, a);
                return;
            }
            // opc == 0x12 (vmovlps/lpd/hlps) or opc == 0x16 (vmovhps/hpd/lhps): 128-bit, dst=reg, src1=vvvv
            if (in->rm_reg) {
                vmov(V_VA, vvvv);
                if (opc == 0x12) ins_elem(V_VA, 0, in->rm, 1, 8); // vmovhlps
                else ins_elem(V_VA, 1, in->rm, 0, 8);              // vmovlhps
            } else {
                vldst(3, true, V_VB, addr_prepare(in, 8));
                vmov(V_VA, vvvv);
                ins_elem(V_VA, opc == 0x12 ? 0 : 1, V_VB, 0, 8);
            }
            vmov(d, V_VA);
            ymm_hi_zero(d);
            return;
        }

        // Scalar int <-> FP conversions: 0x2A (vcvtsi2ss/sd), 0x2C (vcvttss2si/sd2si), 0x2D (vcvtss2si/sd2si)
        if (opc == 0x2A || opc == 0x2C || opc == 0x2D) {
            if (pfx != 0xF3 && pfx != 0xF2) { svc(SVC_UD); return; }
            if (opc == 0x2A) {
                int bytes = W ? 8 : 4;
                int s = in->rm;
                if (!in->rm_reg) { ldst(1, bytes, S0, addr_prepare(in, bytes)); s = S0; }
                bool dbl = pfx == 0xF2;
                if (tr_fpcr_merges_scalar)
                    vzero(V_VB); // under NEP the result keeps V_VB's upper lanes, and would wait for whatever wrote them
                RR((W ? 0x9E220000u : 0x1E220000u) | (dbl ? 1u << 22 : 0), V_VB, s);
                vmov(d, vvvv);
                ins_elem(d, 0, V_VB, 0, dbl ? 8 : 4);
                ymm_hi_zero(d);
            } else {
                Insn t = *in;
                t.op = OP_SSE;
                t.sz = W ? 8 : 4;
                emit_sse(&t, live);
            }
            return;
        }

        // vucomiss/sd, vcomiss/sd (0x2E, 0x2F)
        if (opc == 0x2E || opc == 0x2F) {
            Insn t = *in;
            t.op = OP_SSE;
            emit_sse(&t, live);
            return;
        }

        // vmaskmovdqu (0xF7, 128-bit only)
        if (opc == 0xF7) {
            if (L || !in->rm_reg || pfx != 0x66 || vvvv != 0) { svc(SVC_UD); return; }
            emit_maskmov_bytes(in, d, in->rm, true);
            return;
        }

        // vmovmskps / vmovmskpd (0x50) and vpmovmskb (0xD7)
        if (opc == 0x50 || opc == 0xD7) {
            if (!in->rm_reg) { svc(SVC_UD); return; }
            if (opc == 0xD7) {
                emit_pmovmskb(S3, in->rm);
                if (L) {
                    emit_pmovmskb(S0, ymm_hi_in(in->rm, V_VA));
                    logic_sh(0, 1, 0, d, S3, S0, 0, 16);
                } else {
                    mov_reg(0, d, S3);
                }
            } else {
                Insn t = *in;
                t.op = OP_SSE;
                t.reg = S3;
                t.rm = in->rm;
                emit_sse(&t, live);
                if (L) {
                    t.reg = S0;
                    t.rm = (u8)ymm_hi_in(in->rm, V_VA);
                    emit_sse(&t, live);
                    logic_sh(0, 1, 0, d, S3, S0, 0, pfx == 0 ? 4 : 2);
                } else {
                    mov_reg(0, d, S3);
                }
            }
            return;
        }

        // vmovd / vmovq (0x6E, 0x7E, 0xD6)
        if (opc == 0x6E || opc == 0x7E || opc == 0xD6) {
            if (opc == 0x6E) { // vmovd/vmovq xmm, r/m
                int bytes = W ? 8 : 4;
                if (in->rm_reg) RR(W ? 0x9E670000u : 0x1E270000u, d, in->rm);
                else vldst(W ? 3 : 2, true, d, addr_prepare(in, bytes));
                ymm_hi_zero(d);
            } else if (opc == 0x7E && pfx == 0xF3) { // vmovq xmm, xmm/m64
                if (in->rm_reg) RR(0x1E604000u, d, in->rm);
                else vldst(3, true, d, addr_prepare(in, 8));
                ymm_hi_zero(d);
            } else if (opc == 0x7E && pfx == 0x66) { // vmovd/vmovq r/m, xmm
                int bytes = W ? 8 : 4;
                if (in->rm_reg) RR(W ? 0x9E660000u : 0x1E260000u, in->rm, d);
                else vldst(W ? 3 : 2, false, d, addr_prepare(in, bytes));
            } else if (opc == 0xD6 && pfx == 0x66) { // vmovq xmm/m64, xmm
                if (in->rm_reg) { RR(0x1E604000u, in->rm, d); ymm_hi_zero(in->rm); }
                else vldst(3, false, d, addr_prepare(in, 8));
            } else {
                svc(SVC_UD);
            }
            return;
        }

        // Scalar FP ops (F3/F2): vaddss/sd, vsubss/sd, vmulss/sd, vdivss/sd, vminss/sd, vmaxss/sd,
        // vsqrtss/sd, vrcpss, vrsqrtss, vcvtss2sd, vcvtsd2ss, vcmpss/sd
        if ((pfx == 0xF3 || pfx == 0xF2) &&
            (opc == 0x51 || opc == 0x52 || opc == 0x53 || opc == 0x58 || opc == 0x59 ||
             opc == 0x5A || opc == 0x5C || opc == 0x5D || opc == 0x5E || opc == 0x5F || opc == 0xC2)) {
            int kind = pfx == 0xF3 ? 2 : 3, b = in->rm;
            if (!in->rm_reg) {
                vldst(kind, true, V_VB, addr_prepare(in, 1 << kind));
                b = V_VB;
            }
            if (opc == 0xC2)
                emit_vex_cmp_lane(d, vvvv, b, kind, kind == 3, (int)in->imm);
            else
                vex_lane(in, 0, live, d, vvvv, b, V_VA);
            ymm_hi_zero(d);
            return;
        }

        // Cross-width conversions: vcvtps2pd / vcvtpd2ps (0x5A, pfx 0/66), vcvtdq2pd / vcvtpd2dq / vcvttpd2dq (0xE6)
        if (opc == 0x5A || opc == 0xE6) {
            if ((opc == 0x5A && pfx == 0) || (opc == 0xE6 && pfx == 0xF3)) {
                // Widen: 2->2 (L=0, 8B in -> 16B out) or 4->4 (L=1, 16B in -> 32B out)
                if (!L) {
                    if (in->rm_reg) vmov(V_VA, in->rm);
                    else vldst(3, true, V_VA, addr_prepare(in, 8));
                    if (opc == 0x5A) RR(0x0E617800u, d, V_VA); // fcvtl
                    else { E(0x0F20A400u | (u32)V_VA << 5 | V_S0); RR(0x4E61D800u, d, V_S0); }
                    ymm_hi_zero(d);
                } else {
                    if (in->rm_reg) vmov(V_VA, in->rm);
                    else vldst(4, true, V_VA, addr_prepare(in, 16));
                    ins_elem(V_VB, 0, V_VA, 1, 8);
                    if (opc == 0x5A) {
                        RR(0x0E617800u, d, V_VA);
                        RR(0x0E617800u, V_VB, V_VB);
                    } else {
                        E(0x0F20A400u | (u32)V_VA << 5 | V_S0); RR(0x4E61D800u, d, V_S0);
                        E(0x0F20A400u | (u32)V_VB << 5 | V_S0); RR(0x4E61D800u, V_VB, V_S0);
                    }
                    ymm_hi_ldst(false, V_VB, d);
                }
            } else {
                // Narrow: 2->2 (L=0, 16B in -> low 8B out) or 4->4 (L=1, 32B in -> 16B out, ymm_hi=0)
                vex_load_rm(in, V_VA, V_VB, false);
                if (opc == 0x5A) { // vcvtpd2ps
                    RR(0x0E616800u, V_VC, V_VA); // fcvtn .2s
                    if (L) RR(0x4E616800u, V_VC, V_VB); // fcvtn2 .4s
                } else { // vcvtpd2dq (F2) / vcvttpd2dq (66)
                    u32 frint = pfx == 0x66 ? 0x4E61E800u : 0x6E61E800u;
                    RR(frint, V_S0, V_VA); RR(0x4EE1B800u, V_S0, V_S0); RR(0x0EA12800u, V_VC, V_S0);
                    if (L) {
                        RR(frint, V_S0, V_VB); RR(0x4EE1B800u, V_S0, V_S0); RR(0x4EA12800u, V_VC, V_S0); // xtn2
                    }
                }
                vmov(d, V_VC);
                ymm_hi_zero(d);
            }
            return;
        }

        // vcmpps / vcmppd (0xC2, pfx 0 / 66) — supports all 32 AVX predicates!
        if (opc == 0xC2) {
            bool isd = pfx == 0x66;
            Halves b = vex_rm(in, V_VA, V_VB);
            emit_vex_cmp_lane(d, vvvv, b.lo, 4, isd, (int)in->imm);
            if (L) {
                int hd = ymm_hi_at(d, V_VC), ha = ymm_hi_in(vvvv, V_VC);
                emit_vex_cmp_lane(hd, ha, b.hi, 4, isd, (int)in->imm);
                ymm_hi_ldst(false, hd, d);
            } else {
                ymm_hi_zero(d);
            }
            return;
        }

        // vpinsrw (0xC4, pfx=66, L=0) and vpextrw (0xC5, pfx=66, L=0)
        if (opc == 0xC4) {
            int s = in->rm;
            if (!in->rm_reg) { ldst(1, 2, S0, addr_prepare(in, 2)); s = S0; }
            vmov(d, vvvv);
            E(0x4E021C00u | ((u32)(in->imm & 7) << 18) | (u32)s << 5 | (u32)d);
            ymm_hi_zero(d);
            return;
        }
        if (opc == 0xC5) {
            if (!in->rm_reg) { svc(SVC_UD); return; }
            E(0x0E023C00u | ((u32)(in->imm & 7) << 18) | (u32)in->rm << 5 | (u32)d);
            return;
        }

        // Immediate vector shifts (0x71, 0x72, 0x73): dst = vvvv, src = rm (reg only)!
        if (opc == 0x71 || opc == 0x72 || opc == 0x73) {
            if (!in->rm_reg) { svc(SVC_UD); return; }
            Insn t = *in;
            t.op = OP_SSE;
            t.rm_reg = true;
            t.rm = (u8)vvvv; // the shift runs in place in the destination, which is vvvv
            vmov(vvvv, in->rm);
            emit_sse(&t, live);
            if (L) {
                int hd = ymm_hi_at(vvvv, V_VC);
                vmov(hd, ymm_hi_in(in->rm, V_VC));
                t.rm = (u8)hd;
                emit_sse(&t, live);
                ymm_hi_ldst(false, hd, vvvv);
            } else {
                ymm_hi_zero(vvvv);
            }
            return;
        }

        // Register-count vector shifts (0xD1..D3, 0xE1..E2, 0xF1..F3): count is ALWAYS 128-bit even when L=1!
        if ((opc >= 0xD1 && opc <= 0xD3) || opc == 0xE1 || opc == 0xE2 || (opc >= 0xF1 && opc <= 0xF3)) {
            int count = in->rm;
            if (!in->rm_reg) {
                vldst(4, true, V_VB, addr_prepare(in, 16));
                count = V_VB;
            } else if (L && d == count) { // the low lane's result must not become the upper lane's count
                vmov(V_VB, count);
                count = V_VB;
            }
            vex_lane(in, 0, live, d, vvvv, count, V_VA);
            if (L) {
                int hd = ymm_hi_at(d, V_VC), ha = ymm_hi_in(vvvv, V_VC);
                vex_lane(in, 0, live, hd, ha, count, V_VA);
                ymm_hi_ldst(false, hd, d);
            } else {
                ymm_hi_zero(d);
            }
            return;
        }

        // Generic in-lane 128-bit / 2x128-bit Map 1 (0F) ops:
        // All remaining arithmetic, logic, unpack, pack, compare, shuffle, hadd/hsub, addsub, sqrt, rcp, rsqrt, cvt!
        Insn upper = *in;
        if (opc == 0xC6 && pfx == 0x66) // vshufpd takes imm8[3:2] for the upper lane
            upper.imm = (in->imm >> 2) & 3;
        vex_lanes(in, &upper, 0, live);
        return;
    }

    // ---- Map 2 (0F 38, pfx=66) ----
    if (map == 2) {
        // vptest (0x17), vtestps (0x0E), vtestpd (0x0F)
        if (opc == 0x17 || opc == 0x0E || opc == 0x0F) {
            Halves s = vex_rm(in, V_VA, V_VB);
            RRR(0x4E201C00u, V_V0, d, s.lo); // d_lo & s_lo
            RRR(0x4E601C00u, V_V1, s.lo, d); // s_lo & ~d_lo
            if (L) {
                int dh = ymm_hi_in(d, V_VC);
                RRR(0x4E201C00u, V_S0, dh, s.hi);
                RRR(0x4E601C00u, V_S1, s.hi, dh);
                RRR(0x4EA01C00u, V_V0, V_V0, V_S0);
                RRR(0x4EA01C00u, V_V1, V_V1, V_S1);
            }
            if (opc != 0x17) {
                movimm(S0, opc == 0x0E ? 0x8000000080000000ULL : 0x8000000000000000ULL);
                fmov_to_d(V_S0, S0);
                ins_x(V_S0, 1, S0);
                RRR(0x4E201C00u, V_V0, V_V0, V_S0);
                RRR(0x4E201C00u, V_V1, V_V1, V_S0);
            }
            emit_vex_ptest_flags(V_V0, V_V1, live);
            return;
        }

        // vcvtph2ps (0x13, F16C)
        if (opc == 0x13) {
            if (!L) {
                if (in->rm_reg) vmov(V_VA, in->rm);
                else vldst(3, true, V_VA, addr_prepare(in, 8));
                RR(0x0E217800u, d, V_VA); // fcvtl .4s, .4h
                ymm_hi_zero(d);
            } else {
                if (in->rm_reg) vmov(V_VA, in->rm);
                else vldst(4, true, V_VA, addr_prepare(in, 16));
                RR(0x0E217800u, d, V_VA);    // fcvtl .4s, .4h
                RR(0x4E217800u, V_VB, V_VA); // fcvtl2 .4s, .8h
                ymm_hi_ldst(false, V_VB, d);
            }
            return;
        }

        // Broadcasts: vbroadcastss (18), vbroadcastsd (19), vbroadcastf128 (1A),
        // vpbroadcastd (58), vpbroadcastq (59), vbroadcasti128 (5A), vpbroadcastb (78), vpbroadcastw (79)
        if (opc == 0x1A || opc == 0x5A) {
            if (in->rm_reg || !L) { svc(SVC_UD); return; }
            vldst(4, true, d, addr_prepare(in, 16));
            ymm_hi_ldst(false, d, d);
            return;
        }
        if (opc == 0x18 || opc == 0x19 || opc == 0x58 || opc == 0x59 || opc == 0x78 || opc == 0x79) {
            int bytes = (opc == 0x78) ? 1 : (opc == 0x79) ? 2 : (opc == 0x18 || opc == 0x58) ? 4 : 8;
            int src = in->rm;
            if (!in->rm_reg) {
                src = V_VA;
                if (bytes >= 4) {
                    vldst(bytes == 8 ? 3 : 2, true, V_VA, addr_prepare(in, bytes));
                } else {
                    ldst(1, bytes, S0, addr_prepare(in, bytes));
                    fmov_to_d(V_VA, S0);
                }
            }
            E(0x4E000400u | (u32)bytes << 16 | (u32)src << 5 | (u32)d); // dup v.T, v_src[0]
            if (L) ymm_hi_ldst(false, d, d);
            else ymm_hi_zero(d);
            return;
        }

        // vmovntdqa (0x2A)
        if (opc == 0x2A) {
            if (in->rm_reg) { svc(SVC_UD); return; }
            int r = addr_reg(in);
            bool checked = !in->riprel && aligned_already(in, L ? 5 : 4);
            if (L) {
                int h = ymm_hi_at(d, V_VA);
                if (!checked)
                    align32(r);
                E(0xAD400000u | (u32)h << 10 | (u32)r << 5 | (u32)d);
                ymm_hi_ldst(false, h, d);
            } else {
                if (!checked)
                    align16(r);
                vldst(4, true, d, (Addr){.base = r});
                ymm_hi_zero(d);
            }
            return;
        }

        // vpmovsx* (0x20..0x25) and vpmovzx* (0x30..0x35)
        if ((opc >= 0x20 && opc <= 0x25) || (opc >= 0x30 && opc <= 0x35)) {
            static const u8 bytes128[6] = {8, 4, 2, 8, 4, 8};
            int k = opc & 7;
            bool is_zx = opc >= 0x30;
            int nbytes = bytes128[k] * (L ? 2 : 1);
            if (in->rm_reg) {
                vmov(V_VA, in->rm);
            } else if (nbytes == 16) {
                vldst(4, true, V_VA, addr_prepare(in, 16));
            } else if (nbytes == 8) {
                vldst(3, true, V_VA, addr_prepare(in, 8));
            } else if (nbytes == 4) {
                vldst(2, true, V_VA, addr_prepare(in, 4));
            } else {
                ldst(1, 2, S0, addr_prepare(in, 2));
                fmov_to_d(V_VA, S0);
            }
            if (!L) {
                emit_vex_pmovx_lane(d, V_VA, k, is_zx);
                ymm_hi_zero(d);
            } else {
                int half = bytes128[k]; // 2, 4, or 8 bytes per lane
                // ext: the upper lane's bytes brought down. An insert would keep the rest of V_VB and wait for whatever wrote it last.
                E(0x6E000000u | (u32)V_VA << 16 | (u32)half << 11 | (u32)V_VA << 5 | (u32)V_VB);
                emit_vex_pmovx_lane(d, V_VA, k, is_zx);
                emit_vex_pmovx_lane(V_VB, V_VB, k, is_zx);
                ymm_hi_ldst(false, V_VB, d);
            }
            return;
        }

        // vpermilps (0x0C) / vpermilpd (0x0D) variable in-lane permute
        if (opc == 0x0C || opc == 0x0D) {
            bool isd = opc == 0x0D;
            vex_load_rm(in, V_VB, V_VD, false);
            vmov(V_VA, vvvv);
            if (L) ymm_hi_ldst(true, V_VC, vvvv);
            for (int lane = 0; lane < (L ? 2 : 1); lane++) {
                int src = lane ? V_VC : V_VA;
                int ctl = lane ? V_VD : V_VB;
                int out = lane ? V_V1 : V_V0;
                if (!isd) {
                    // 4x32-bit in-lane: ctl[1:0] per 32-bit lane -> TBL over src
                    movimm(S0, 0x0000000300000003ULL);
                    fmov_to_d(V_S0, S0); ins_x(V_S0, 1, S0);
                    RRR(0x4E201C00u, V_S1, ctl, V_S0);
                    E(0x4F225400u | (u32)V_S1 << 5 | (u32)V_S1); // shl .4s, #2
                    movimm(S0, 0x0404040400000000ULL); fmov_to_d(V_S0, S0);
                    movimm(S0, 0x0C0C0C0C08080808ULL); ins_x(V_S0, 1, S0);
                    RRR(0x4E000000u, V_S1, V_S1, V_S0);
                    movimm(S0, 0x0302010003020100ULL); fmov_to_d(V_S0, S0); ins_x(V_S0, 1, S0);
                    RRR(0x4E208400u, V_S1, V_S1, V_S0);
                    RRR(0x4E000000u, out, src, V_S1);
                } else {
                    // 2x64-bit in-lane: BIT 1 of each 64-bit control element selects lane 0 or 1!
                    umov_d(S0, ctl, 0);
                    umov_d(S1, ctl, 1);
                    ins_elem(out, 0, src, 0, 8);
                    tbz(0, S0, 1, 2);
                    ins_elem(out, 0, src, 1, 8);
                    ins_elem(out, 1, src, 0, 8);
                    tbz(0, S1, 1, 2);
                    ins_elem(out, 1, src, 1, 8);
                }
            }
            vmov(d, V_V0);
            if (L) ymm_hi_ldst(false, V_V1, d);
            else ymm_hi_zero(d);
            return;
        }

        // vpermps (0x16) / vpermd (0x36): 256-bit cross-lane 8x32-bit permute
        if (opc == 0x16 || opc == 0x36) {
            if (!L) { svc(SVC_UD); return; }
            vex_load_rm(in, V_V0, V_V1, false); // the table
            vmov(V_VA, vvvv);
            ymm_hi_ldst(true, V_VB, vvvv);
            emit_vex_permd_lane(V_VC, V_VA);
            emit_vex_permd_lane(V_VD, V_VB);
            vmov(d, V_VC);
            ymm_hi_ldst(false, V_VD, d);
            return;
        }

        // Variable shifts: vpsrlvd/q (0x45), vpsravd (0x46), vpsllvd/q (0x47)
        if (opc == 0x45 || opc == 0x46 || opc == 0x47) {
            int kind = opc == 0x47 ? 0 : opc == 0x45 ? 1 : 2;
            if (kind == 2 && W) { svc(SVC_UD); return; }
            vex_load_rm(in, V_VB, V_VD, false);
            vmov(V_VA, vvvv);
            if (L) ymm_hi_ldst(true, V_VC, vvvv);
            emit_vex_vshift_lane(d, V_VA, V_VB, W, kind);
            if (L) {
                emit_vex_vshift_lane(V_VC, V_VC, V_VD, W, kind);
                ymm_hi_ldst(false, V_VC, d);
            } else {
                ymm_hi_zero(d);
            }
            return;
        }

        // Masked loads/stores: vmaskmovps (2C/2E), vmaskmovpd (2D/2F), vpmaskmovd/q (8C/8E)
        if (opc == 0x2C || opc == 0x2D || opc == 0x2E || opc == 0x2F || opc == 0x8C || opc == 0x8E) {
            if (in->rm_reg) { svc(SVC_UD); return; }
            bool is_store = (opc == 0x2E || opc == 0x2F || opc == 0x8E);
            bool is64 = (opc == 0x2D || opc == 0x2F || ((opc == 0x8C || opc == 0x8E) && W));
            int bytes = is64 ? 8 : 4;
            int per_lane = 16 / bytes;
            int base_r = addr_reg(in);
            mov_reg(1, S3, base_r);
            vmov(V_VA, vvvv); // mask lo
            if (L) ymm_hi_ldst(true, V_VB, vvvv); // mask hi
            if (!is_store) {
                vzero(V_V0);
                vzero(V_V1);
                for (int half = 0; half < (L ? 2 : 1); half++) {
                    int mv = half ? V_VB : V_VA;
                    int ov = half ? V_V1 : V_V0;
                    for (int i = 0; i < per_lane; i++) {
                        int off = (half * per_lane + i) * bytes;
                        if (is64) umov_d(S0, mv, i);
                        else E(0x0E043C00u | (u32)(i << 3) << 16 | (u32)mv << 5 | S0); // umov w16, mv.s[i]
                        u32 *skip = tr_cc;
                        tbz(0, S0, is64 ? 63 : 31, 0);
                        ldst(1, bytes, S1, (Addr){.base = S3, .imm = off});
                        if (is64) ins_x(ov, i, S1);
                        else E(0x4E041C00u | (u32)(i << 3) << 16 | (u32)S1 << 5 | (u32)ov);
                        *skip |= ((u32)(tr_cc - skip) & 0x3fff) << 5;
                    }
                }
                vmov(d, V_V0);
                if (L) ymm_hi_ldst(false, V_V1, d);
                else ymm_hi_zero(d);
            } else {
                vmov(V_VC, d);
                if (L) ymm_hi_ldst(true, V_VD, d);
                for (int half = 0; half < (L ? 2 : 1); half++) {
                    int mv = half ? V_VB : V_VA;
                    int sv = half ? V_VD : V_VC;
                    for (int i = 0; i < per_lane; i++) {
                        int off = (half * per_lane + i) * bytes;
                        if (is64) umov_d(S0, mv, i);
                        else E(0x0E043C00u | (u32)(i << 3) << 16 | (u32)mv << 5 | S0);
                        u32 *skip = tr_cc;
                        tbz(0, S0, is64 ? 63 : 31, 0);
                        if (is64) umov_d(S1, sv, i);
                        else E(0x0E043C00u | (u32)(i << 3) << 16 | (u32)sv << 5 | S1);
                        ldst(0, bytes, S1, (Addr){.base = S3, .imm = off});
                        *skip |= ((u32)(tr_cc - skip) & 0x3fff) << 5;
                    }
                }
            }
            return;
        }

        // AVX2 VSIB gather: vpgatherdd/dq (0x90), vpgatherqd/qq (0x91), vgatherdps/dpd (0x92), vgatherqps/qpd (0x93)
        if (opc >= 0x90 && opc <= 0x93) {
            bool idx64 = (opc == 0x91 || opc == 0x93);
            bool data64 = W;
            int data_bytes = data64 ? 8 : 4;
            int data_per_lane = 16 / data_bytes;
            int idx_per_lane = idx64 ? 2 : 4;
            int count = (!idx64 && !data64) ? (L ? 8 : 4) : (L ? 4 : 2);
            int vidx = in->index;
            bool need_vidx_hi = (count > idx_per_lane);
            bool need_mask_hi = (count > data_per_lane);
            if (need_vidx_hi)
                ymm_hi_ldst(true, V_VC, vidx);
            if (need_mask_hi)
                ymm_hi_ldst(true, V_VB, vvvv);
            // Compute base + disp into S3 (without segment; segment is added after optional 32-bit EA masking).
            if (in->no_base)
                mov_reg(1, S3, XZR);
            else
                mov_reg(1, S3, in->base);
            if (in->disp) {
                movimm(S0, (u64)in->disp);
                add_reg(1, 0, 0, S3, S3, S0, 0);
            }
            for (int i = 0; i < count; i++) {
                int m_hi = i >= data_per_lane;
                int m_lane = i % data_per_lane;
                int mv = m_hi ? V_VB : vvvv;
                if (data64) umov_d(S0, mv, m_lane);
                else E(0x0E043C00u | (u32)(m_lane << 3) << 16 | (u32)mv << 5 | S0);
                u32 *skip = tr_cc;
                tbz(0, S0, data64 ? 63 : 31, 0);
                int iv = (i >= idx_per_lane) ? V_VC : vidx;
                int iv_lane = i % idx_per_lane;
                if (idx64) umov_d(S1, iv, iv_lane);
                else E(0x4E042C00u | (u32)(iv_lane << 3) << 16 | (u32)iv << 5 | S1); // smov x17, iv.s[iv_lane]
                // S2 = S3 + (S1 << scale)
                E(0x8B000000u | (u32)S1 << 16 | (u32)in->scale << 10 | (u32)S3 << 5 | S2);
                if (in->addr32)
                    mov_reg(0, S2, S2);
                if (in->seg)
                    add_reg(1, 0, 0, S2, S2, in->seg == 1 ? R_FS : R_GS, 0);
                ldst(1, data_bytes, S0, (Addr){.base = S2});
                if (!m_hi) {
                    if (data64) {
                        ins_x(d, m_lane, S0);
                        ins_x(vvvv, m_lane, XZR);
                    } else {
                        E(0x4E041C00u | (u32)(m_lane << 3) << 16 | (u32)S0 << 5 | (u32)d);
                        E(0x4E041C00u | (u32)(m_lane << 3) << 16 | (u32)XZR << 5 | (u32)vvvv);
                    }
                } else {
                    for (int k = 0; k < 2; k++) { // the element into d, then zero into its mask
                        int y = k ? vvvv : d, x = k ? XZR : S0;
                        if (!ymm_pinned(y))
                            ldst(0, data_bytes, x, (Addr){.base = CTX, .imm = (i64)__builtin_offsetof(EngineCtx, ymm_hi) + y * 16 + m_lane * data_bytes});
                        else if (data64)
                            ins_x(V_YMM_HI + y, m_lane, x);
                        else
                            E(0x4E041C00u | (u32)(m_lane << 3) << 16 | (u32)x << 5 | (u32)(V_YMM_HI + y));
                    }
                }
                *skip |= ((u32)(tr_cc - skip) & 0x3fff) << 5;
            }
            vzero(vvvv);
            ymm_hi_zero(vvvv);
            if (!L || (idx64 && !data64))
                ymm_hi_zero(d);
            if (!L && idx64 && !data64)
                ins_x(d, 1, XZR); // 128-bit VPGATHERQD / VGATHERQPS zeroes bits 127:64 of dst
            return;
        }

        // FMA3 (0x96..0x9F, 0xA6..0xAF, 0xB6..0xBF)
        if ((opc >= 0x96 && opc <= 0x9F) || (opc >= 0xA6 && opc <= 0xAF) || (opc >= 0xB6 && opc <= 0xBF)) {
            int ord = (opc - 0x90) >> 4; // 0=132, 1=213, 2=231
            int var = opc & 0xF;         // 6/7=addsub/subadd, 8/9=madd, A/B=msub, C/D=nmadd, E/F=nmsub
            bool scalar = (var >= 8) && (var & 1);
            if (scalar) {
                int kind = W ? 3 : 2, op3 = in->rm;
                if (!in->rm_reg) {
                    vldst(kind, true, V_VB, addr_prepare(in, 1 << kind));
                    op3 = V_VB;
                }
                int a = ord == 0 ? d : vvvv; // op1 is d, op2 vvvv
                int b = ord == 1 ? d : op3;
                int c = ord == 0 ? vvvv : ord == 1 ? op3 : d;
                u32 ftype = W ? 1u << 22 : 0;
                u32 enc = (var == 9) ? 0x1F000000u  // fmadd:  +c + a*b
                        : (var == 0xD) ? 0x1F008000u // fmsub:  +c - a*b
                        : (var == 0xB) ? 0x1F208000u // fnmsub: -c + a*b
                        : 0x1F200000u;               // fnmadd: -c - a*b
                E(enc | ftype | (u32)b << 16 | (u32)c << 10 | (u32)a << 5 | (u32)V_S0);
                ins_elem(d, 0, V_S0, 0, W ? 8 : 4); // the upper lanes stay the destination's: it is the first operand here, not vvvv
                ymm_hi_zero(d);
            } else {
                Halves op3 = vex_rm(in, V_VA, V_VB);
                int a = ord == 0 ? d : vvvv; // op1 is d, op2 vvvv
                int b = ord == 1 ? d : op3.lo;
                int c = ord == 0 ? vvvv : ord == 1 ? op3.lo : d;
                emit_vex_fma_packed_lane(d, a, b, c, var, W);
                if (L) {
                    int hd = ymm_hi_at(d, V_VC), h1 = ymm_hi_in(d, V_VC), h2 = ymm_hi_in(vvvv, V_VD);
                    int ah = ord == 0 ? h1 : h2;
                    int bh = ord == 1 ? h1 : op3.hi;
                    int ch = ord == 0 ? h2 : ord == 1 ? op3.hi : h1;
                    emit_vex_fma_packed_lane(hd, ah, bh, ch, var, W);
                    ymm_hi_ldst(false, hd, d);
                } else {
                    ymm_hi_zero(d);
                }
            }
            return;
        }

        // vphminposuw (0x41, 128-bit only)
        if (opc == 0x41) {
            if (L || vvvv != 0) { svc(SVC_UD); return; }
            vex_load_rm(in, V_VB, V_VD, false);
            emit_phminposuw(d, V_VB);
            ymm_hi_zero(d);
            return;
        }

        // Remaining Map 2 (0F 38) ops: SSSE3 (00..0B, 1C..1E) and SSE4.1/AES (28..40, DB..DF)
        vex_lanes(in, in, (opc <= 0x0B || (opc >= 0x1C && opc <= 0x1E)) ? 1 : 3, live);
        return;
    }

    // ---- Map 3 (0F 3A, pfx=66, has imm8) ----
    if (map == 3) {
        int imm = (int)(in->imm & 0xff);

        // vpermq (0x00) / vpermpd (0x01): 4x64-bit cross-lane permute (L=1)
        if (opc == 0x00 || opc == 0x01) {
            if (!L) { svc(SVC_UD); return; }
            vex_load_rm(in, V_VA, V_VB, false);
            for (int i = 0; i < 4; i++) {
                int sel = (imm >> (2 * i)) & 3;
                ins_elem(i < 2 ? V_V0 : V_V1, i & 1, sel < 2 ? V_VA : V_VB, sel & 1, 8);
            }
            vmov(d, V_V0);
            ymm_hi_ldst(false, V_V1, d);
            return;
        }

        // vpblendd (0x02): 4x32 or 8x32 immediate blend
        if (opc == 0x02) {
            vex_load_rm(in, V_VB, V_VD, false);
            vmov(V_VA, vvvv);
            if (L) ymm_hi_ldst(true, V_VC, vvvv);
            for (int i = 0; i < 4; i++)
                if ((imm >> i) & 1)
                    ins_elem(V_VA, i, V_VB, i, 4);
            vmov(d, V_VA);
            if (L) {
                for (int i = 0; i < 4; i++)
                    if ((imm >> (4 + i)) & 1)
                        ins_elem(V_VC, i, V_VD, i, 4);
                ymm_hi_ldst(false, V_VC, d);
            } else {
                ymm_hi_zero(d);
            }
            return;
        }

        // vpermilps (0x04) / vpermilpd (0x05) imm8 in-lane permute
        if (opc == 0x04 || opc == 0x05) {
            if (opc == 0x04) {
                Halves s = vex_rm(in, V_VA, V_VB);
                shuffle32(d, s.lo, s.lo, imm);
                if (L) {
                    int hd = ymm_hi_at(d, V_VC);
                    shuffle32(hd, s.hi, s.hi, imm);
                    ymm_hi_ldst(false, hd, d);
                } else ymm_hi_zero(d);
            } else {
                vex_load_rm(in, V_VA, V_VB, false);
                ins_elem(V_V0, 0, V_VA, imm & 1, 8);
                ins_elem(V_V0, 1, V_VA, (imm >> 1) & 1, 8);
                vmov(d, V_V0);
                if (L) {
                    ins_elem(V_V1, 0, V_VB, (imm >> 2) & 1, 8);
                    ins_elem(V_V1, 1, V_VB, (imm >> 3) & 1, 8);
                    ymm_hi_ldst(false, V_V1, d);
                } else ymm_hi_zero(d);
            }
            return;
        }

        // vperm2f128 (0x06) / vperm2i128 (0x46)
        if (opc == 0x06 || opc == 0x46) {
            if (!L) { svc(SVC_UD); return; }
            vex_load_rm(in, V_VC, V_VD, false); // lanes 2, 3
            vmov(V_VA, vvvv);                   // lane 0
            ymm_hi_ldst(true, V_VB, vvvv);      // lane 1
            int lanes[4] = {V_VA, V_VB, V_VC, V_VD};
            if (imm & 8) vzero(V_V0); else vmov(V_V0, lanes[imm & 3]);
            if (imm & 0x80) vzero(V_V1); else vmov(V_V1, lanes[(imm >> 4) & 3]);
            vmov(d, V_V0);
            ymm_hi_ldst(false, V_V1, d);
            return;
        }

        // vinsertf128 (0x18) / vinserti128 (0x38)
        if (opc == 0x18 || opc == 0x38) {
            if (!L) { svc(SVC_UD); return; }
            int s = in->rm;
            if (!in->rm_reg) {
                vldst(4, true, V_VB, addr_prepare(in, 16));
                s = V_VB;
            }
            if (imm & 1) {
                ymm_hi_ldst(false, s, d);
                vmov(d, vvvv);
            } else {
                ymm_hi_ldst(false, ymm_hi_in(vvvv, V_VC), d);
                vmov(d, s);
            }
            return;
        }

        // vextractf128 (0x19) / vextracti128 (0x39)
        if (opc == 0x19 || opc == 0x39) {
            if (!L) { svc(SVC_UD); return; }
            int src_v = imm & 1 ? ymm_hi_in(d, V_VA) : d;
            if (in->rm_reg) {
                vmov(in->rm, src_v);
                ymm_hi_zero(in->rm);
            } else {
                vldst(4, false, src_v, addr_prepare(in, 16));
            }
            return;
        }

        // vcvtps2ph (0x1D, F16C): dst is rm!
        if (opc == 0x1D) {
            RR(0x0E216800u, V_VA, d); // fcvtn .4h, .4s
            if (L) {
                ymm_hi_ldst(true, V_VB, d);
                RR(0x4E216800u, V_VA, V_VB); // fcvtn2 .8h, .4s
            }
            if (in->rm_reg) {
                if (!L) RR(0x1E604000u, in->rm, V_VA); // zero upper 64 bits
                else vmov(in->rm, V_VA);
                ymm_hi_zero(in->rm);
            } else {
                vldst(L ? 4 : 3, false, V_VA, addr_prepare(in, L ? 16 : 8));
            }
            return;
        }

        // vblendps (0x0C) / vblendpd (0x0D) / vpblendw (0x0E): note 256-bit vblendps/pd use upper imm bits!
        if (opc == 0x0C || opc == 0x0D || opc == 0x0E) {
            int bytes = opc == 0x0C ? 4 : opc == 0x0D ? 8 : 2;
            int n = 16 / bytes;
            vex_load_rm(in, V_VB, V_VD, false);
            vmov(V_VA, vvvv);
            if (L) ymm_hi_ldst(true, V_VC, vvvv);
            for (int i = 0; i < n; i++)
                if ((imm >> i) & 1)
                    ins_elem(V_VA, i, V_VB, i, bytes);
            vmov(d, V_VA);
            if (L) {
                int shift = opc == 0x0E ? 0 : n; // vpblendw repeats same 8 bits; vblendps/pd use high bits!
                for (int i = 0; i < n; i++)
                    if ((imm >> (shift + i)) & 1)
                        ins_elem(V_VC, i, V_VD, i, bytes);
                ymm_hi_ldst(false, V_VC, d);
            } else {
                ymm_hi_zero(d);
            }
            return;
        }

        // vblendvps (0x4A) / vblendvpd (0x4B) / vpblendvb (0x4C): mask reg is imm8[7:4]!
        if (opc == 0x4A || opc == 0x4B || opc == 0x4C) {
            int mreg = (imm >> 4) & 0xF;
            u32 cmlt = opc == 0x4C ? 0x4E20A800u : opc == 0x4A ? 0x4EA0A800u : 0x4EE0A800u;
            vex_load_rm(in, V_VB, V_VD, false);
            vmov(V_VA, vvvv);
            vmov(V_V0, mreg);
            if (L) {
                ymm_hi_ldst(true, V_VC, vvvv);
                ymm_hi_ldst(true, V_V1, mreg);
            }
            RR(cmlt, V_S0, V_V0);
            RRR(0x6EA01C00u, V_VA, V_VB, V_S0); // bit
            vmov(d, V_VA);
            if (L) {
                RR(cmlt, V_S0, V_V1);
                RRR(0x6EA01C00u, V_VC, V_VD, V_S0);
                ymm_hi_ldst(false, V_VC, d);
            } else {
                ymm_hi_zero(d);
            }
            return;
        }

        // vroundss (0x0A) / vroundsd (0x0B): scalar, upper XMM lanes from vvvv!
        if (opc == 0x0A || opc == 0x0B) {
            bool dbl = opc == 0x0B;
            int b = in->rm;
            if (!in->rm_reg) {
                vldst(dbl ? 3 : 2, true, V_VB, addr_prepare(in, dbl ? 8 : 4));
                b = V_VB;
            }
            vex_lane(in, 4, live, d, vvvv, b, V_VA);
            ymm_hi_zero(d);
            return;
        }

        // vpextrb/w/d/q, vextractps (0x14..0x17): GPR or memory destination (no YMM write)
        if (opc >= 0x14 && opc <= 0x17) {
            Insn t = *in;
            t.op = OP_SSE;
            t.sub = 4;
            t.sz = W ? 8 : 4;
            emit_sse(&t, live);
            return;
        }

        // vpinsrb (0x20), vinsertps (0x21), vpinsrd/q (0x22): 128-bit, src1=vvvv!
        if (opc == 0x20 || opc == 0x21 || opc == 0x22) {
            vmov(V_VA, vvvv);
            Insn t = *in;
            t.op = OP_SSE;
            t.sub = 4;
            t.reg = V_VA;
            t.sz = W ? 8 : 4;
            emit_sse(&t, live);
            vmov(d, V_VA);
            ymm_hi_zero(d);
            return;
        }

        // vdpps (0x40, L=0/1) / vdppd (0x41, L=0)
        if (opc == 0x40 || opc == 0x41) {
            bool dbl = opc == 0x41;
            if (dbl && L) { svc(SVC_UD); return; }
            Halves b = vex_rm(in, V_VA, V_VB);
            emit_dp_128(d, vvvv, b.lo, dbl, imm);
            if (L) {
                int hd = ymm_hi_at(d, V_VC), ha = ymm_hi_in(vvvv, V_VC);
                emit_dp_128(hd, ha, b.hi, dbl, imm);
                ymm_hi_ldst(false, hd, d);
            } else {
                ymm_hi_zero(d);
            }
            return;
        }

        // vmpsadbw (0x42, L=0/1): low lane uses imm[2:0], high lane uses imm[5:3]
        if (opc == 0x42) {
            Halves b = vex_rm(in, V_VA, V_VB);
            emit_mpsadbw_128(d, vvvv, b.lo, imm);
            if (L) {
                int hd = ymm_hi_at(d, V_VC), ha = ymm_hi_in(vvvv, V_VC);
                emit_mpsadbw_128(hd, ha, b.hi, imm >> 3);
                ymm_hi_ldst(false, hd, d);
            } else {
                ymm_hi_zero(d);
            }
            return;
        }

        // vpcmpestrm (0x60), vpcmpestri (0x61), vpcmpistrm (0x62), vpcmpistri (0x63) — 128-bit only
        if (opc >= 0x60 && opc <= 0x63) {
            if (L || vvvv != 0) { svc(SVC_UD); return; }
            if (in->rm_reg) vmov(V_VB, in->rm);
            else vldst(4, true, V_VB, addr_prepare(in, 16));
            vmov(V_VA, d);
            Insn t = *in;
            t.op = OP_SSE;
            t.sub = 5;
            t.reg = V_VA;
            t.rm = V_VB;
            t.rm_reg = true;
            t.sz = W ? 8 : 4;
            emit_sse41(&t, live);
            if (opc == 0x60 || opc == 0x62)
                ymm_hi_zero(0); // VPCMP*STRM zeroes YMM0[255:128]
            return;
        }

        // Remaining Map 3 (0F 3A): vroundps/pd (08/09), vpalignr (0F), vpclmulqdq (44), vaeskeygenassist (DF)
        vex_lanes(in, in, opc == 0x0F ? 2 : 4, live);
        return;
    }

    bad(in, "unhandled OP_VEX");
}
