// fsin and fcos for the monitor: integer fixed point, no FP registers (the monitor is -mgeneral-regs-only). Included by
// x87.c and by Tests/test-x87-trig.c, so it depends on nothing else.
//
// Only arguments with 2^-32 <= |x| < 2^30 are taken. Everything else (zeros, denormals, large values, NaN, infinity,
// unsupported encodings) stays with TCG, as all of fsin and fcos did before. Results are accurate to about 2^-110
// before the one rounding to 64 bits, which is closer than TCG's double-based helper and well within what x87
// hardware returns (its own reduction uses a 66-bit pi).
#ifndef X87_TRIG_H
#define X87_TRIG_H
#include <stdbool.h>
#include <stdint.h>

typedef unsigned __int128 trig_u128;

// floor(2/pi * 2^192), three words, most significant first.
static const uint64_t trig_two_over_pi[3] = {0xa2f9836e4e441529ULL, 0xfc2757d1f534ddc0ULL, 0xdb6295993c439041ULL};
// pi/2 in Q1.127.
#define TRIG_PIO2 (((trig_u128)0xc90fdaa22168c234ULL << 64) | 0xc4c6628b80dc1cd1ULL)
// 1/n! in Q1.127, n = 2..30.
static const trig_u128 trig_inv_fact[31] = {
    [2] = ((trig_u128)0x4000000000000000ULL << 64) | 0x0000000000000000ULL,
    [3] = ((trig_u128)0x1555555555555555ULL << 64) | 0x5555555555555555ULL,
    [4] = ((trig_u128)0x0555555555555555ULL << 64) | 0x5555555555555555ULL,
    [5] = ((trig_u128)0x0111111111111111ULL << 64) | 0x1111111111111111ULL,
    [6] = ((trig_u128)0x002d82d82d82d82dULL << 64) | 0x82d82d82d82d82d8ULL,
    [7] = ((trig_u128)0x0006806806806806ULL << 64) | 0x8068068068068068ULL,
    [8] = ((trig_u128)0x0000d00d00d00d00ULL << 64) | 0xd00d00d00d00d00dULL,
    [9] = ((trig_u128)0x0000171de3a556c7ULL << 64) | 0x338faac1c88e5001ULL,
    [10] = ((trig_u128)0x0000024fc9f6ef13ULL << 64) | 0xeb8e5de02da7d4ccULL,
    [11] = ((trig_u128)0x00000035cc8acfeaULL << 64) | 0x89c71fce8fc9706fULL,
    [12] = ((trig_u128)0x000000047bb63bfeULL << 64) | 0x3625ed5136a61eb3ULL,
    [13] = ((trig_u128)0x000000005849184eULL << 64) | 0xa1b425f28e0cc748ULL,
    [14] = ((trig_u128)0x00000000064e5d2aULL << 64) | 0x301f27482eb7c517ULL,
    [15] = ((trig_u128)0x00000000006b9fcfULL << 64) | 0x9ccee07c476195acULL,
    [16] = ((trig_u128)0x000000000006b9fcULL << 64) | 0xf9ccee07c476195aULL,
    [17] = ((trig_u128)0x000000000000654bULL << 64) | 0x1dc0c2b529ac9814ULL,
    [18] = ((trig_u128)0x00000000000005a0ULL << 64) | 0x9e18ee5f65deec01ULL,
    [19] = ((trig_u128)0x000000000000004bULL << 64) | 0xd26d1a05055c9328ULL,
    [20] = ((trig_u128)0x0000000000000003ULL << 64) | 0xca8574804044a0f5ULL,
    [21] = ((trig_u128)0x0000000000000000ULL << 64) | 0x2e371dedb9eae317ULL,
    [22] = ((trig_u128)0x0000000000000000ULL << 64) | 0x0219c72db6ff0a52ULL,
    [23] = ((trig_u128)0x0000000000000000ULL << 64) | 0x001761b413163819ULL,
    [24] = ((trig_u128)0x0000000000000000ULL << 64) | 0x0000f96780cb97abULL,
    [25] = ((trig_u128)0x0000000000000000ULL << 64) | 0x000009f9e66e8b2fULL,
    [26] = ((trig_u128)0x0000000000000000ULL << 64) | 0x000000623a17f1a9ULL,
    [27] = ((trig_u128)0x0000000000000000ULL << 64) | 0x00000003a356385bULL,
    [28] = ((trig_u128)0x0000000000000000ULL << 64) | 0x000000002143144cULL,
    [29] = ((trig_u128)0x0000000000000000ULL << 64) | 0x0000000001259f98ULL,
    [30] = ((trig_u128)0x0000000000000000ULL << 64) | 0x000000000009c996ULL,
};

// (a * b) >> 127 for Q1.127 operands below 2.
static inline trig_u128 trig_mul(trig_u128 a, trig_u128 b) {
    uint64_t a1 = (uint64_t)(a >> 64), a0 = (uint64_t)a, b1 = (uint64_t)(b >> 64), b0 = (uint64_t)b;
    trig_u128 lo = (trig_u128)a0 * b0, m1 = (trig_u128)a1 * b0, m2 = (trig_u128)a0 * b1, hi = (trig_u128)a1 * b1;
    trig_u128 mid = (lo >> 64) + (uint64_t)m1 + (uint64_t)m2; // the 2^64 column, carries included
    trig_u128 top = hi + (m1 >> 64) + (m2 >> 64) + (mid >> 64); // bits 128 and up of the product
    uint64_t bit127 = (uint64_t)mid >> 63;
    return top << 1 | bit127;
}

// x = m * 2^(e - 63), m with its top bit set, e unbiased. On success *mag (Q1.127, at most 1) and *neg are the
// result for x > 0; the caller applies x's sign (odd for sin, even for cos).
static bool x87_trig_q127(uint64_t m, int e, bool want_cos, trig_u128 *mag, bool *neg) {
    if (!(m >> 63) || e < -32 || e > 29)
        return false;
    // P = m * 2/pi * 2^192: 256 bits as four words p[0] (low) .. p[3].
    uint64_t p[4];
    trig_u128 acc = (trig_u128)m * trig_two_over_pi[2];
    p[0] = (uint64_t)acc;
    acc = (trig_u128)m * trig_two_over_pi[1] + (uint64_t)(acc >> 64);
    p[1] = (uint64_t)acc;
    acc = (trig_u128)m * trig_two_over_pi[0] + (uint64_t)(acc >> 64);
    p[2] = (uint64_t)acc;
    p[3] = (uint64_t)(acc >> 64);
    // x * 2/pi = P * 2^(e - 255), so floor(x * 2/pi * 2^128) = P >> (127 - e).
    // k: its integer part, below 2^30. f: the fraction, Q0.128.
    uint64_t k;
    trig_u128 f;
    {
        int s = 127 - e, w = s / 64, b = s % 64; // s: 98 .. 159
        uint64_t q[4] = {0, 0, 0, 0};
        for (int i = 0; i + w < 4; i++) {
            uint64_t lo = p[i + w] >> b;
            uint64_t hi = (b && i + w + 1 < 4) ? p[i + w + 1] << (64 - b) : 0;
            q[i] = lo | hi;
        }
        f = (trig_u128)q[1] << 64 | q[0];
        k = q[2];
    }
    // Nearest quadrant: r = (f or f - 1) * pi/2, |r| <= pi/4.
    bool rneg = false;
    if (f >> 127) {
        k++;
        f = (trig_u128)0 - f; // 1 - f, in Q0.128
        rneg = true;
    }
    // Within 2^-50 of a multiple of pi/2, the 128-bit fraction keeps under 78 good bits: TCG's.
    if (!(f >> 78))
        return false;
    trig_u128 r = trig_mul(f >> 1, TRIG_PIO2); // Q0.128 >> 1 is Q1.127
    trig_u128 r2 = trig_mul(r, r);
    // x = k pi/2 + (rneg ? -r : r).
    unsigned quad = (unsigned)(k & 3);
    if (want_cos)
        quad = (quad + 1) & 3; // cos x = sin(x + pi/2)
    // sin r = r (1 - r2/3! + r2^2/5! ...) through 1/29!, cos r = 1 - r2/2! + ... through 1/30!: the first term left out
    // is below 2^-120 for |r| <= pi/4. Every Horner step stays positive. Only the one this quadrant needs is computed.
    trig_u128 sinr = 0, cosr = 0;
    if (!(quad & 1)) {
        trig_u128 h = trig_inv_fact[29];
        for (int n = 27; n >= 3; n -= 2)
            h = trig_inv_fact[n] - trig_mul(r2, h);
        sinr = trig_mul(r, ((trig_u128)1 << 127) - trig_mul(r2, h));
    } else {
        trig_u128 h = trig_inv_fact[30];
        for (int n = 28; n >= 2; n -= 2)
            h = trig_inv_fact[n] - trig_mul(r2, h);
        cosr = ((trig_u128)1 << 127) - trig_mul(r2, h);
    }
    switch (quad) {
        case 0: *mag = sinr; *neg = rneg; break;
        case 1: *mag = cosr; *neg = false; break;
        case 2: *mag = sinr; *neg = !rneg; break;
        default: *mag = cosr; *neg = true; break;
    }
    return true;
}
#endif
