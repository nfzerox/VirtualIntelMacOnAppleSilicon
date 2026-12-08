// BMI1 and BMI2 verification: 32-bit and 64-bit, register/memory, aliasing, and architectural flags.
#include "flatlibc.h"

static int fails = 0;

static void check64(const char *name, uint64_t got, uint64_t exp) {
    if (got != exp) {
        printf("FAIL %s: got 0x%llx exp 0x%llx\n", name, (unsigned long long)got, (unsigned long long)exp);
        fails++;
    }
}

static uint64_t ref_pext64(uint64_t src, uint64_t mask) {
    uint64_t res = 0, bit = 1;
    for (int i = 0; i < 64; i++) {
        if ((mask >> i) & 1ULL) {
            if ((src >> i) & 1ULL) res |= bit;
            bit <<= 1;
        }
    }
    return res;
}

static uint64_t ref_pdep64(uint64_t src, uint64_t mask) {
    uint64_t res = 0;
    int k = 0;
    for (int i = 0; i < 64; i++) {
        if ((mask >> i) & 1ULL) {
            if ((src >> k) & 1ULL) res |= (1ULL << i);
            k++;
        }
    }
    return res;
}

#define MASK_CF 0x001ULL
#define MASK_ZF 0x040ULL
#define MASK_SF 0x080ULL
#define MASK_OF 0x800ULL

static void test_andn(void) {
    uint64_t vals[] = {0, 1, 0x80000000ULL, 0xFFFFFFFFULL, 0x8000000000000000ULL, 0xDEADBEEFCAFEBABEULL, ~0ULL};
    int n = (int)(sizeof(vals) / sizeof(vals[0]));
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            uint64_t a = vals[i], b = vals[j], r64 = 0, fl64 = 0;
            uint64_t exp64 = (~a) & b;
            asm volatile("stc; andnq %3, %2, %0; pushfq; popq %1"
                         : "=&r"(r64), "=&r"(fl64)
                         : "r"(a), "rm"(b)
                         : "cc");
            check64("andnq", r64, exp64);
            uint64_t efl = ((exp64 == 0) ? MASK_ZF : 0) | ((exp64 >> 63) ? MASK_SF : 0);
            check64("andnq.fl", fl64 & (MASK_CF | MASK_ZF | MASK_SF | MASK_OF), efl);

            uint32_t a32 = (uint32_t)a, b32 = (uint32_t)b;
            uint64_t r32 = ~0ULL, fl32 = 0;
            uint32_t exp32 = (~a32) & b32;
            asm volatile("stc; andnl %3, %2, %k0; pushfq; popq %1"
                         : "=&r"(r32), "=&r"(fl32)
                         : "r"(a32), "rm"(b32)
                         : "cc");
            check64("andnl", r32, (uint64_t)exp32);
            uint64_t efl32 = ((exp32 == 0) ? MASK_ZF : 0) | ((exp32 >> 31) ? MASK_SF : 0);
            check64("andnl.fl", fl32 & (MASK_CF | MASK_ZF | MASK_SF | MASK_OF), efl32);
        }
    }
}

static void test_bls(void) {
    uint64_t vals[] = {0, 1, 2, 0x80000000ULL, 0x80000001ULL, 0x8000000000000000ULL, 0x12340000ULL, ~0ULL};
    int n = (int)(sizeof(vals) / sizeof(vals[0]));
    for (int i = 0; i < n; i++) {
        uint64_t v = vals[i], r = 0, fl = 0;
        // BLSR64 (also aliasing dst==src)
        uint64_t exp = v & (v - 1);
        uint64_t efl = ((exp == 0) ? MASK_ZF : 0) | ((exp >> 63) ? MASK_SF : 0) | ((v == 0) ? MASK_CF : 0);
        r = v;
        asm volatile("blsrq %0, %0; pushfq; popq %1" : "+r"(r), "=&r"(fl) :: "cc");
        check64("blsrq", r, exp);
        check64("blsrq.fl", fl & (MASK_CF | MASK_ZF | MASK_SF | MASK_OF), efl);

        // BLSMSK64
        exp = v ^ (v - 1);
        efl = ((exp >> 63) ? MASK_SF : 0) | ((v == 0) ? MASK_CF : 0);
        asm volatile("blsmskq %2, %0; pushfq; popq %1" : "=&r"(r), "=&r"(fl) : "m"(v) : "cc");
        check64("blsmskq", r, exp);
        check64("blsmskq.fl", fl & (MASK_CF | MASK_ZF | MASK_SF | MASK_OF), efl);

        // BLSI64
        exp = v & (0ULL - v);
        efl = ((exp == 0) ? MASK_ZF : 0) | ((exp >> 63) ? MASK_SF : 0) | ((v != 0) ? MASK_CF : 0);
        r = v;
        asm volatile("blsiq %0, %0; pushfq; popq %1" : "+r"(r), "=&r"(fl) :: "cc");
        check64("blsiq", r, exp);
        check64("blsiq.fl", fl & (MASK_CF | MASK_ZF | MASK_SF | MASK_OF), efl);

        // 32-bit BLSR / BLSMSK / BLSI
        uint32_t v32 = (uint32_t)v;
        uint32_t e32 = v32 & (v32 - 1);
        efl = ((e32 == 0) ? MASK_ZF : 0) | ((e32 >> 31) ? MASK_SF : 0) | ((v32 == 0) ? MASK_CF : 0);
        r = ~0ULL;
        asm volatile("blsrl %2, %k0; pushfq; popq %1" : "=&r"(r), "=&r"(fl) : "r"(v32) : "cc");
        check64("blsrl", r, (uint64_t)e32);
        check64("blsrl.fl", fl & (MASK_CF | MASK_ZF | MASK_SF | MASK_OF), efl);

        e32 = v32 & (0U - v32);
        efl = ((e32 == 0) ? MASK_ZF : 0) | ((e32 >> 31) ? MASK_SF : 0) | ((v32 != 0) ? MASK_CF : 0);
        r = ~0ULL;
        asm volatile("blsil %2, %k0; pushfq; popq %1" : "=&r"(r), "=&r"(fl) : "r"(v32) : "cc");
        check64("blsil", r, (uint64_t)e32);
        check64("blsil.fl", fl & (MASK_CF | MASK_ZF | MASK_SF | MASK_OF), efl);
    }
}

static void test_bzhi_bextr(void) {
    uint64_t src = 0xFEDCBA9876543210ULL;
    uint32_t idxs[] = {0, 1, 7, 31, 32, 33, 63, 64, 65, 255};
    for (int i = 0; i < (int)(sizeof(idxs) / sizeof(idxs[0])); i++) {
        uint64_t idx = idxs[i] | 0x123400ULL;
        uint64_t r = 0, fl = 0;
        uint64_t exp = idxs[i] >= 64 ? src : (idxs[i] == 0 ? 0 : (src & ((1ULL << idxs[i]) - 1)));
        uint64_t efl = ((exp == 0) ? MASK_ZF : 0) | ((exp >> 63) ? MASK_SF : 0) | (idxs[i] >= 64 ? MASK_CF : 0);
        asm volatile("bzhiq %2, %3, %0; pushfq; popq %1" : "=&r"(r), "=&r"(fl) : "r"(idx), "m"(src) : "cc");
        check64("bzhiq", r, exp);
        check64("bzhiq.fl", fl & (MASK_CF | MASK_ZF | MASK_SF | MASK_OF), efl);

        uint32_t src32 = (uint32_t)src;
        uint32_t e32 = idxs[i] >= 32 ? src32 : (idxs[i] == 0 ? 0 : (src32 & ((1U << idxs[i]) - 1)));
        efl = ((e32 == 0) ? MASK_ZF : 0) | ((e32 >> 31) ? MASK_SF : 0) | (idxs[i] >= 32 ? MASK_CF : 0);
        r = ~0ULL;
        asm volatile("bzhil %k2, %3, %k0; pushfq; popq %1" : "=&r"(r), "=&r"(fl) : "r"(idx), "r"(src32) : "cc");
        check64("bzhil", r, (uint64_t)e32);
        check64("bzhil.fl", fl & (MASK_CF | MASK_ZF | MASK_SF | MASK_OF), efl);
    }

    uint32_t starts[] = {0, 4, 31, 32, 60, 64, 100};
    uint32_t lens[] = {0, 1, 8, 31, 32, 64, 255};
    for (int i = 0; i < 7; i++) {
        for (int j = 0; j < 7; j++) {
            uint64_t ctrl = starts[i] | (lens[j] << 8) | 0xAB0000ULL;
            uint64_t r = 0, fl = 0;
            uint64_t exp = (starts[i] >= 64 || lens[j] == 0) ? 0
                : (lens[j] >= 64 ? (src >> starts[i]) : ((src >> starts[i]) & ((1ULL << lens[j]) - 1)));
            asm volatile("stc; bextrq %2, %3, %0; pushfq; popq %1" : "=&r"(r), "=&r"(fl) : "r"(ctrl), "r"(src) : "cc");
            check64("bextrq", r, exp);
            check64("bextrq.fl", fl & (MASK_CF | MASK_ZF | MASK_OF), (exp == 0) ? MASK_ZF : 0);

            uint32_t src32 = (uint32_t)src;
            uint32_t e32 = (starts[i] >= 32 || lens[j] == 0) ? 0
                : (lens[j] >= 32 ? (src32 >> starts[i]) : ((src32 >> starts[i]) & ((1U << lens[j]) - 1)));
            r = ~0ULL;
            asm volatile("stc; bextrl %k2, %3, %k0; pushfq; popq %1" : "=&r"(r), "=&r"(fl) : "r"(ctrl), "m"(src32) : "cc");
            check64("bextrl", r, (uint64_t)e32);
            check64("bextrl.fl", fl & (MASK_CF | MASK_ZF | MASK_OF), (e32 == 0) ? MASK_ZF : 0);
        }
    }
}

static void test_bmi2(void) {
    // MULX (64-bit, 32-bit, aliasing hi==lo, flag preservation)
    uint64_t a = 0xF123456789ABCDEFULL, b = 0x9E3779B97F4A7C15ULL;
    __uint128_t prod = (__uint128_t)a * (__uint128_t)b;
    uint64_t lo = 0, hi = 0, fl_before = 0, fl_after = 0;
    asm volatile("stc; pushfq; popq %2; mulxq %5, %0, %1; pushfq; popq %3"
                 : "=&r"(lo), "=&r"(hi), "=&r"(fl_before), "=&r"(fl_after)
                 : "d"(a), "rm"(b));
    check64("mulxq.lo", lo, (uint64_t)prod);
    check64("mulxq.hi", hi, (uint64_t)(prod >> 64));
    check64("mulxq.fl", fl_after & 0x8D5ULL, fl_before & 0x8D5ULL);

    // Aliasing: reg == vvvv -> high half wins
    uint64_t both = 0;
    asm volatile("mulxq %2, %0, %0" : "=&r"(both) : "d"(a), "r"(b));
    check64("mulxq.alias", both, (uint64_t)(prod >> 64));

    // 32-bit MULX
    uint32_t a32 = 0xF1234567U, b32 = 0x89ABCDEFU;
    uint64_t p32 = (uint64_t)a32 * (uint64_t)b32;
    lo = ~0ULL; hi = ~0ULL;
    asm volatile("mulxl %3, %k0, %k1" : "=&r"(lo), "=&r"(hi) : "d"(a32), "r"(b32));
    check64("mulxl.lo", lo, p32 & 0xFFFFFFFFULL);
    check64("mulxl.hi", hi, p32 >> 32);

    // SHLX / SHRX / SARX / RORX + flag preservation
    uint64_t s = 0x8123456789ABCDEFULL;
    for (uint64_t c = 0; c <= 70; c += 7) {
        uint64_t r = 0;
        asm volatile("stc; pushfq; popq %1; shlxq %3, %4, %0; pushfq; popq %2"
                     : "=&r"(r), "=&r"(fl_before), "=&r"(fl_after) : "r"(c), "r"(s));
        check64("shlxq", r, s << (c & 63));
        check64("shlxq.fl", fl_after & 0x8D5ULL, fl_before & 0x8D5ULL);

        asm volatile("shrxq %1, %2, %0" : "=&r"(r) : "r"(c), "m"(s));
        check64("shrxq", r, s >> (c & 63));

        asm volatile("sarxq %1, %2, %0" : "=&r"(r) : "r"(c), "r"(s));
        check64("sarxq", r, (uint64_t)((int64_t)s >> (c & 63)));

        uint32_t s32 = (uint32_t)s;
        r = ~0ULL;
        asm volatile("shlxl %k1, %2, %k0" : "=&r"(r) : "r"(c), "r"(s32));
        check64("shlxl", r, (uint64_t)(s32 << (c & 31)));
        asm volatile("shrxl %k1, %2, %k0" : "=&r"(r) : "r"(c), "r"(s32));
        check64("shrxl", r, (uint64_t)(s32 >> (c & 31)));
        asm volatile("sarxl %k1, %2, %k0" : "=&r"(r) : "r"(c), "r"(s32));
        check64("sarxl", r, (uint64_t)(uint32_t)((int32_t)s32 >> (c & 31)));
    }
    uint64_t rr = 0;
    asm volatile("rorxq $13, %1, %0" : "=&r"(rr) : "r"(s));
    check64("rorxq", rr, (s >> 13) | (s << 51));
    uint32_t s32 = (uint32_t)s;
    rr = ~0ULL;
    asm volatile("rorxl $7, %1, %k0" : "=&r"(rr) : "r"(s32));
    check64("rorxl", rr, (uint64_t)((s32 >> 7) | (s32 << 25)));

    // PEXT / PDEP (64-bit & 32-bit, zero mask, full mask, mixed mask, flag preservation)
    uint64_t masks[] = {0, 1, 0x5555555555555555ULL, 0xF0F00F0FA5A55A5AULL, 0x8000000000000001ULL, ~0ULL};
    for (int i = 0; i < 6; i++) {
        uint64_t m = masks[i], r = 0;
        asm volatile("stc; pushfq; popq %1; pextq %4, %3, %0; pushfq; popq %2"
                     : "=&r"(r), "=&r"(fl_before), "=&r"(fl_after) : "r"(s), "m"(m));
        check64("pextq", r, ref_pext64(s, m));
        check64("pextq.fl", fl_after & 0x8D5ULL, fl_before & 0x8D5ULL);

        asm volatile("pdepq %2, %1, %0" : "=&r"(r) : "r"(s), "r"(m));
        check64("pdepq", r, ref_pdep64(s, m));

        uint32_t m32 = (uint32_t)m;
        r = ~0ULL;
        asm volatile("pextl %2, %1, %k0" : "=&r"(r) : "r"(s32), "r"(m32));
        check64("pextl", r, ref_pext64(s32, m32));
        r = ~0ULL;
        asm volatile("pdepl %2, %1, %k0" : "=&r"(r) : "r"(s32), "r"(m32));
        check64("pdepl", r, ref_pdep64(s32, m32));
    }
}

int flat_main(void) {
    test_andn();
    test_bls();
    test_bzhi_bextr();
    test_bmi2();
    if (fails) {
        printf("BMI FAILURES: %d\n", fails);
        return 1;
    }
    puts("PASS all BMI1/BMI2 tests");
    return 0;
}
