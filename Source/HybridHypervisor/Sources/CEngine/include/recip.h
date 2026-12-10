// rcpps and rsqrtps as Rosetta computes them: a table read by the leading mantissa bits, twelve bits of result, no status flag for any input.
// Tests/recip-tables.py reads the tables back from Rosetta and proves these two functions against it over all 2^32 inputs.
// With FEAT_AFP and FPCR.AH, frecpe and frsqrte are these functions, and emit_sse.c uses them. Without it, on an M1, it does this arithmetic in
// NEON from the same tables, so a guest sees one answer on every host. Tests/test-recip.py holds both ways to these functions.
#pragma once
#include <stdint.h>

#define RECIP_ENTRIES 2048 // each table. rcp: mantissa bits 22..12. rsqrt: the exponent's low bit, then mantissa bits 22..13
extern const uint32_t engine_recip_table[]; // result mantissas, in place: rcp's 2048, then rsqrt's
const uint32_t *engine_recip_table_ptr(void);

static inline uint32_t recip_rcp(uint32_t x) {
    uint32_t sign = x & 0x80000000u, e = x >> 23 & 0xff;
    if (e == 0xff)
        return x & 0x7fffff ? x | 0x400000 : sign;
    if (e == 0) // a denormal counts as zero
        return sign | 0x7f800000u;
    if (e >= 253) // a result too small for a normal number is zero
        return sign;
    return sign | (253 - e) << 23 | engine_recip_table[x >> 12 & 0x7ff];
}

static inline uint32_t recip_rsqrt(uint32_t x) {
    uint32_t sign = x & 0x80000000u, e = x >> 23 & 0xff;
    if (e == 0xff && (x & 0x7fffff))
        return x | 0x400000;
    if (e == 0)
        return sign | 0x7f800000u;
    if (sign)
        return 0xffc00000u;
    if (e == 0xff)
        return 0;
    return (380 - e) >> 1 << 23 | engine_recip_table[RECIP_ENTRIES + (x >> 13 & 0x7ff)];
}
