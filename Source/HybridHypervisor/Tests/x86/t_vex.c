// AVX, AVX2, FMA3, and F16C verification (128-bit and 256-bit, aliasing, upper-lane zeroing,
// legacy SSE upper-lane preservation, flags, fault-suppressing vmaskmov, cross-lane permutes).
#include "flatlibc.h"
#include <immintrin.h>

static int fails = 0;

static void chk64(const char *name, uint64_t got, uint64_t exp) {
    if (got != exp) {
        printf("FAIL %s: got 0x%llx exp 0x%llx\n", name, (unsigned long long)got, (unsigned long long)exp);
        fails++;
    }
}

static void chk_mem(const char *name, const void *got, const void *exp, int bytes) {
    const uint8_t *g = got, *e = exp;
    for (int i = 0; i < bytes; i++) {
        if (g[i] != e[i]) {
            printf("FAIL %s[%d]: got 0x%02x exp 0x%02x\n", name, i, g[i], e[i]);
            fails++;
            return;
        }
    }
}

static void test_zeroing_and_sse_preserve(void) {
    // 1. VEX 128-bit write must zero upper 128 bits of YMM; legacy SSE must preserve upper 128 bits!
    uint64_t init[4] = {0x1111111111111111ULL, 0x2222222222222222ULL, 0x3333333333333333ULL, 0x4444444444444444ULL};
    uint64_t out[4] = {0};
    asm volatile(
        "vmovdqu (%1), %%ymm0\n"
        "paddq %%xmm0, %%xmm0\n" // legacy SSE: doubles low 128b, MUST preserve ymm0[255:128]!
        "vmovdqu %%ymm0, (%0)\n"
        : : "r"(out), "r"(init) : "ymm0", "memory");
    chk64("sse_pres.0", out[0], init[0] * 2);
    chk64("sse_pres.1", out[1], init[1] * 2);
    chk64("sse_pres.2", out[2], init[2]);
    chk64("sse_pres.3", out[3], init[3]);

    asm volatile(
        "vmovdqu (%1), %%ymm0\n"
        "vpaddq %%xmm0, %%xmm0, %%xmm0\n" // VEX 128-bit: MUST zero ymm0[255:128]!
        "vmovdqu %%ymm0, (%0)\n"
        : : "r"(out), "r"(init) : "ymm0", "memory");
    chk64("vex128_zero.0", out[0], init[0] * 2);
    chk64("vex128_zero.1", out[1], init[1] * 2);
    chk64("vex128_zero.2", out[2], 0);
    chk64("vex128_zero.3", out[3], 0);

    // vzeroupper preserves low 128b, zeros high 128b
    asm volatile(
        "vmovdqu (%1), %%ymm3\n"
        "vzeroupper\n"
        "vmovdqu %%ymm3, (%0)\n"
        : : "r"(out), "r"(init) : "ymm3", "memory");
    chk64("vzeroupper.0", out[0], init[0]);
    chk64("vzeroupper.1", out[1], init[1]);
    chk64("vzeroupper.2", out[2], 0);
    chk64("vzeroupper.3", out[3], 0);

    // vzeroall zeros all 256b
    asm volatile(
        "vmovdqu (%1), %%ymm5\n"
        "vzeroall\n"
        "vmovdqu %%ymm5, (%0)\n"
        : : "r"(out), "r"(init) : "ymm5", "memory");
    chk64("vzeroall.0", out[0], 0);
    chk64("vzeroall.2", out[2], 0);
}

static void test_avx2_int_and_shifts(void) {
    uint32_t a[8] = {0x80000001u, 0x12345678u, 0xFEDCBA98u, 7u, 0x11223344u, 0x99AABBCCu, 0xFFFFFFFFu, 0u};
    uint32_t b[8] = {1, 4, 16, 31, 32, 33, 64, 0};
    uint32_t out[8], exp[8];

    __m256i va = _mm256_loadu_si256((const __m256i *)a);
    __m256i vb = _mm256_loadu_si256((const __m256i *)b);

    // vpaddd, vpsubd, vpmulld, vpxor, vpandn
    _mm256_storeu_si256((__m256i *)out, _mm256_add_epi32(va, vb));
    for (int i = 0; i < 8; i++) exp[i] = a[i] + b[i];
    chk_mem("vpaddd256", out, exp, 32);

    _mm256_storeu_si256((__m256i *)out, _mm256_mullo_epi32(va, vb));
    for (int i = 0; i < 8; i++) exp[i] = a[i] * b[i];
    chk_mem("vpmulld256", out, exp, 32);

    // Variable shifts: vpsllvd, vpsrlvd, vpsravd
    _mm256_storeu_si256((__m256i *)out, _mm256_sllv_epi32(va, vb));
    for (int i = 0; i < 8; i++) exp[i] = b[i] >= 32 ? 0 : (a[i] << b[i]);
    chk_mem("vpsllvd256", out, exp, 32);

    _mm256_storeu_si256((__m256i *)out, _mm256_srlv_epi32(va, vb));
    for (int i = 0; i < 8; i++) exp[i] = b[i] >= 32 ? 0 : (a[i] >> b[i]);
    chk_mem("vpsrlvd256", out, exp, 32);

    _mm256_storeu_si256((__m256i *)out, _mm256_srav_epi32(va, vb));
    for (int i = 0; i < 8; i++) exp[i] = b[i] >= 32 ? (uint32_t)((int32_t)a[i] >> 31) : (uint32_t)((int32_t)a[i] >> b[i]);
    chk_mem("vpsravd256", out, exp, 32);

    // 64-bit variable shifts: vpsllvq, vpsrlvq
    uint64_t a64[4] = {0x8000000000000001ULL, 0x123456789ABCDEF0ULL, 0xFEDCBA9876543210ULL, ~0ULL};
    uint64_t c64[4] = {1, 17, 63, 64};
    uint64_t o64[4], e64[4];
    _mm256_storeu_si256((__m256i *)o64, _mm256_sllv_epi64(_mm256_loadu_si256((const __m256i *)a64), _mm256_loadu_si256((const __m256i *)c64)));
    for (int i = 0; i < 4; i++) e64[i] = c64[i] >= 64 ? 0 : (a64[i] << c64[i]);
    chk_mem("vpsllvq256", o64, e64, 32);

    _mm256_storeu_si256((__m256i *)o64, _mm256_srlv_epi64(_mm256_loadu_si256((const __m256i *)a64), _mm256_loadu_si256((const __m256i *)c64)));
    for (int i = 0; i < 4; i++) e64[i] = c64[i] >= 64 ? 0 : (a64[i] >> c64[i]);
    chk_mem("vpsrlvq256", o64, e64, 32);

    // Immediate shift (0F 72) and xmm-count shift (0F F2) on 256-bit
    _mm256_storeu_si256((__m256i *)out, _mm256_srli_epi32(va, 5));
    for (int i = 0; i < 8; i++) exp[i] = a[i] >> 5;
    chk_mem("vpsrld_imm256", out, exp, 32);

    __m128i cnt = _mm_set_epi64x(99, 7); // high 64 bits MUST be ignored; low 64 bits = 7 shifts BOTH 128b lanes!
    _mm256_storeu_si256((__m256i *)out, _mm256_sll_epi32(va, cnt));
    for (int i = 0; i < 8; i++) exp[i] = a[i] << 7;
    chk_mem("vpslld_xmm256", out, exp, 32);

    // vpmovmskb 256-bit
    uint8_t bytes[32];
    uint32_t emask = 0;
    for (int i = 0; i < 32; i++) {
        bytes[i] = (i * 19 + 5) & 0xFF;
        if (bytes[i] & 0x80) emask |= (1u << i);
    }
    uint32_t gmask = (uint32_t)_mm256_movemask_epi8(_mm256_loadu_si256((const __m256i *)bytes));
    chk64("vpmovmskb256", gmask, emask);
}

static void test_permutes_broadcasts_blends(void) {
    uint32_t a[8] = {10, 20, 30, 40, 50, 60, 70, 80};
    uint32_t b[8] = {100, 200, 300, 400, 500, 600, 700, 800};
    uint32_t idx[8] = {7, 0, 5, 2, 1, 6, 3, 4};
    uint32_t out[8], exp[8];
    __m256i va = _mm256_loadu_si256((const __m256i *)a);
    __m256i vb = _mm256_loadu_si256((const __m256i *)b);

    // vpermd (256-bit cross-lane)
    _mm256_storeu_si256((__m256i *)out, _mm256_permutevar8x32_epi32(va, _mm256_loadu_si256((const __m256i *)idx)));
    for (int i = 0; i < 8; i++) exp[i] = a[idx[i]];
    chk_mem("vpermd", out, exp, 32);

    // vpermq (256-bit cross-lane 4x64)
    uint64_t q[4] = {0x1111, 0x2222, 0x3333, 0x4444}, qo[4], qe[4] = {0x4444, 0x2222, 0x1111, 0x3333};
    _mm256_storeu_si256((__m256i *)qo, _mm256_permute4x64_epi64(_mm256_loadu_si256((const __m256i *)q), 0x87)); // [3,1,0,2]
    chk_mem("vpermq", qo, qe, 32);

    // vperm2i128 (with zeroing bit 0x08)
    _mm256_storeu_si256((__m256i *)out, _mm256_permute2x128_si256(va, vb, 0x21)); // lo=va.hi, hi=vb.lo
    for (int i = 0; i < 4; i++) { exp[i] = a[4 + i]; exp[4 + i] = b[i]; }
    chk_mem("vperm2i128", out, exp, 32);

    _mm256_storeu_si256((__m256i *)out, _mm256_permute2x128_si256(va, vb, 0x83)); // lo=vb.hi, hi=0
    for (int i = 0; i < 4; i++) { exp[i] = b[4 + i]; exp[4 + i] = 0; }
    chk_mem("vperm2i128.zero", out, exp, 32);

    // vpblendd (256-bit imm8)
    _mm256_storeu_si256((__m256i *)out, _mm256_blend_epi32(va, vb, 0xA5));
    for (int i = 0; i < 8; i++) exp[i] = ((0xA5 >> i) & 1) ? b[i] : a[i];
    chk_mem("vpblendd", out, exp, 32);

    // vpblendvb (mask in imm8[7:4])
    uint8_t mbytes[32];
    for (int i = 0; i < 32; i++) mbytes[i] = (i & 1) ? 0x80 : 0x7F;
    uint8_t bout[32], bexp[32];
    _mm256_storeu_si256((__m256i *)bout, _mm256_blendv_epi8(va, vb, _mm256_loadu_si256((const __m256i *)mbytes)));
    const uint8_t *ab = (const uint8_t *)a, *bb = (const uint8_t *)b;
    for (int i = 0; i < 32; i++) bexp[i] = (mbytes[i] & 0x80) ? bb[i] : ab[i];
    chk_mem("vpblendvb", bout, bexp, 32);

    // vinserti128 / vextracti128
    __m128i ext = _mm256_extracti128_si256(va, 1);
    uint32_t e4[4];
    _mm_storeu_si128((__m128i *)e4, ext);
    chk_mem("vextracti128", e4, a + 4, 16);

    _mm256_storeu_si256((__m256i *)out, _mm256_inserti128_si256(vb, ext, 0));
    for (int i = 0; i < 4; i++) { exp[i] = a[4 + i]; exp[4 + i] = b[4 + i]; }
    chk_mem("vinserti128", out, exp, 32);

    // Broadcasts: vpbroadcastb/w/d/q
    _mm256_storeu_si256((__m256i *)out, _mm256_set1_epi32(0x12345678));
    for (int i = 0; i < 8; i++) exp[i] = 0x12345678;
    chk_mem("vpbroadcastd", out, exp, 32);

    // vpmovsxbd / vpmovzxwd (256-bit)
    int8_t s8[8] = {-1, 2, -128, 127, 0, -5, 42, -99};
    int32_t s32o[8], s32e[8];
    _mm256_storeu_si256((__m256i *)s32o, _mm256_cvtepi8_epi32(_mm_loadl_epi64((const __m128i *)s8)));
    for (int i = 0; i < 8; i++) s32e[i] = s8[i];
    chk_mem("vpmovsxbd256", s32o, s32e, 32);

    uint16_t u16[8] = {0, 1, 0x8000, 0xFFFF, 1234, 5678, 0xABCD, 42};
    uint32_t u32o[8], u32e[8];
    _mm256_storeu_si256((__m256i *)u32o, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)u16)));
    for (int i = 0; i < 8; i++) u32e[i] = u16[i];
    chk_mem("vpmovzxwd256", u32o, u32e, 32);

    // vshufpd 256-bit (imm8 bits 3:2 for high lane!)
    double d1[4] = {1.0, 2.0, 3.0, 4.0}, d2[4] = {10.0, 20.0, 30.0, 40.0}, dout[4];
    double dexp[4] = {2.0, 10.0, 3.0, 40.0}; // imm=0b1001: lo=(d1[1], d2[0]), hi=(d1[2], d2[3])
    _mm256_storeu_pd(dout, _mm256_shuffle_pd(_mm256_loadu_pd(d1), _mm256_loadu_pd(d2), 0x9));
    chk_mem("vshufpd256", dout, dexp, 32);
}

static void test_fma_cmp_cvt_maskmov(void) {
    // FMA3 256-bit double & single + scalar + fmaddsub
    double a[4] = {1.5, -2.0, 3.25, 4.0};
    double b[4] = {2.0, 3.0, -4.0, 0.5};
    double c[4] = {0.25, 1.0, 5.0, -1.5};
    double out[4], exp[4];
    __m256d va = _mm256_loadu_pd(a), vb = _mm256_loadu_pd(b), vc = _mm256_loadu_pd(c);

    _mm256_storeu_pd(out, _mm256_fmadd_pd(va, vb, vc));
    for (int i = 0; i < 4; i++) exp[i] = a[i] * b[i] + c[i];
    chk_mem("vfmaddpd", out, exp, 32);

    _mm256_storeu_pd(out, _mm256_fmsub_pd(va, vb, vc));
    for (int i = 0; i < 4; i++) exp[i] = a[i] * b[i] - c[i];
    chk_mem("vfmsubpd", out, exp, 32);

    _mm256_storeu_pd(out, _mm256_fnmadd_pd(va, vb, vc));
    for (int i = 0; i < 4; i++) exp[i] = -(a[i] * b[i]) + c[i];
    chk_mem("vfnmaddpd", out, exp, 32);

    _mm256_storeu_pd(out, _mm256_fnmsub_pd(va, vb, vc));
    for (int i = 0; i < 4; i++) exp[i] = -(a[i] * b[i]) - c[i];
    chk_mem("vfnmsubpd", out, exp, 32);

    _mm256_storeu_pd(out, _mm256_fmaddsub_pd(va, vb, vc));
    for (int i = 0; i < 4; i++) exp[i] = (i & 1) ? (a[i] * b[i] + c[i]) : (a[i] * b[i] - c[i]);
    chk_mem("vfmaddsubpd", out, exp, 32);

    // vcmppd with AVX predicates > 7 (e.g. _CMP_GT_OQ = 0x1E, _CMP_GE_OQ = 0x1D, _CMP_NEQ_OQ = 0x0C)
    __m256d cmp = _mm256_cmp_pd(va, vb, _CMP_GT_OQ);
    chk64("vcmppd_gt_oq", (uint32_t)_mm256_movemask_pd(cmp), 0b1100); // 3.25>-4, 4.0>0.5

    // vptest 256-bit (check high 128b bits affect ZF/CF!)
    __m256i z1 = _mm256_set_epi64x(1, 0, 0, 0);
    __m256i z2 = _mm256_set_epi64x(1, 0, 0, 0);
    chk64("vptest_hi_nz", _mm256_testz_si256(z1, z2), 0); // NOT zero because high lane bit 0 is set
    chk64("vptest_hi_c", _mm256_testc_si256(z1, z2), 1);  // ~z1 & z2 == 0 -> CF=1

    // vcvtps2pd / vcvtpd2ps 256-bit
    float f4[4] = {1.5f, -2.5f, 3.0f, 4.25f}, f4out[4];
    _mm256_storeu_pd(out, _mm256_cvtps_pd(_mm_loadu_ps(f4)));
    for (int i = 0; i < 4; i++) exp[i] = (double)f4[i];
    chk_mem("vcvtps2pd256", out, exp, 32);
    _mm_storeu_ps(f4out, _mm256_cvtpd_ps(_mm256_loadu_pd(exp)));
    chk_mem("vcvtpd2ps256", f4out, f4, 16);

    // F16C: vcvtps2ph / vcvtph2ps (256-bit)
    float f8[8] = {0.0f, 1.0f, -2.0f, 0.5f, 1.5f, 100.0f, -0.25f, 65504.0f}, f8out[8];
    __m128i h8 = _mm256_cvtps_ph(_mm256_loadu_ps(f8), _MM_FROUND_TO_NEAREST_INT);
    _mm256_storeu_ps(f8out, _mm256_cvtph_ps(h8));
    chk_mem("f16c_roundtrip", f8out, f8, 32);

    // vmaskmovps fault suppression at end of mapped page!
    uint8_t *pg = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    munmap(pg + 4096, 4096); // second page unmapped!
    float *edge = (float *)(pg + 4096 - 16); // only 4 floats (16B) mapped; lanes 4..7 are UNMAPPED!
    edge[0] = 11.0f; edge[1] = 22.0f; edge[2] = 33.0f; edge[3] = 44.0f;
    __m256i lmask = _mm256_set_epi32(0, 0, 0, 0, -1, 0, -1, -1); // only lanes 0, 1, 3 active
    float mout[8], mexp[8] = {11.0f, 22.0f, 0.0f, 44.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    _mm256_storeu_ps(mout, _mm256_maskload_ps(edge, lmask));
    chk_mem("vmaskmovps.load", mout, mexp, 32);
    munmap(pg, 4096);
}

static void ref_pcmpistri_eq_each(const uint8_t a[16], const uint8_t b[16], uint8_t imm,
                                  uint32_t *out_ecx, uint32_t *out_flags) {
    int la = 16, lb = 16;
    for (int i = 0; i < 16; i++) if (a[i] == 0) { la = i; break; }
    for (int i = 0; i < 16; i++) if (b[i] == 0) { lb = i; break; }
    uint32_t res = 0;
    for (int i = 0; i < 16; i++) {
        int va = i < la, vb = i < lb;
        int bit;
        if (!va && !vb) bit = 1;
        else if (va != vb) bit = 0;
        else bit = (a[i] == b[i]);
        if (bit) res |= (1u << i);
    }
    int pol = (imm >> 4) & 3;
    if (pol == 1) res = (~res) & 0xFFFFu;
    else if (pol == 3) res ^= (lb == 16 ? 0xFFFFu : ((1u << lb) - 1u));
    uint32_t idx = 16;
    if (res) {
        if (imm & 0x40) { for (int i = 15; i >= 0; i--) if (res & (1u << i)) { idx = (uint32_t)i; break; } }
        else            { for (int i = 0; i < 16; i++)  if (res & (1u << i)) { idx = (uint32_t)i; break; } }
    }
    uint32_t fl = 0;
    if (res != 0) fl |= 0x001u;     // CF
    if (lb < 16)  fl |= 0x040u;     // ZF
    if (la < 16)  fl |= 0x080u;     // SF
    if (res & 1u) fl |= 0x800u;     // OF
    *out_ecx = idx;
    *out_flags = fl;
}

#define RUN_PCMPISTRI_CASE(IMM) do { \
    uint32_t got_ecx = 0, got_fl = 0; \
    uint64_t rfl = 0; \
    __asm__ __volatile__( \
        "movdqu (%2), %%xmm0\n\t" \
        "movdqu (%3), %%xmm1\n\t" \
        "pcmpistri $" #IMM ", %%xmm1, %%xmm0\n\t" \
        "pushfq\n\t" \
        "popq %1\n\t" \
        : "=c"(got_ecx), "=r"(rfl) \
        : "r"(va), "r"(vb) \
        : "xmm0", "xmm1", "cc" \
    ); \
    got_fl = (uint32_t)(rfl & 0x8D5u); \
    uint32_t exp_ecx = 0, exp_fl = 0; \
    ref_pcmpistri_eq_each(va, vb, (IMM), &exp_ecx, &exp_fl); \
    if (got_ecx != exp_ecx || got_fl != exp_fl) { \
        printf("FAIL pcmpistri imm=0x%02x pair=%d,%d ecx=%u/%u fl=0x%x/0x%x\n", \
               (IMM), i, j, got_ecx, exp_ecx, got_fl, exp_fl); \
        fails++; \
    } \
} while (0)

static void test_pcmpistri_eq_each(void) {
    static const uint8_t vecs[8][16] = {
        {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
        {'a','b','c',0,'x','y','z',0,1,2,3,4,5,6,7,8},
        {'a','b','c',0,'Q','W','E',0,9,9,9,9,9,9,9,9},
        {'a','b','X',0,'x','y','z',0,1,2,3,4,5,6,7,8},
        {'0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'},
        {'0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','!'},
        {'0','1','2','3','4','5','6','7','8','9','A','B','C','D','E',0},
        {0,'1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'},
    };
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            const uint8_t *va = vecs[i], *vb = vecs[j];
            RUN_PCMPISTRI_CASE(0x08); RUN_PCMPISTRI_CASE(0x0A);
            RUN_PCMPISTRI_CASE(0x18); RUN_PCMPISTRI_CASE(0x1A);
            RUN_PCMPISTRI_CASE(0x28); RUN_PCMPISTRI_CASE(0x2A);
            RUN_PCMPISTRI_CASE(0x38); RUN_PCMPISTRI_CASE(0x3A);
            RUN_PCMPISTRI_CASE(0x48); RUN_PCMPISTRI_CASE(0x4A);
            RUN_PCMPISTRI_CASE(0x58); RUN_PCMPISTRI_CASE(0x5A);
            RUN_PCMPISTRI_CASE(0x68); RUN_PCMPISTRI_CASE(0x6A);
            RUN_PCMPISTRI_CASE(0x78); RUN_PCMPISTRI_CASE(0x7A);
        }
    }
}

static void test_dpps_dppd(void) {
    float a[8] = {1.5f, -2.0f, 3.0f, 4.5f,  2.0f, 3.0f, -1.0f, 5.0f};
    float b[8] = {2.0f,  5.0f, 1.0f, 2.0f,  4.0f, -1.0f, 6.0f, 2.0f};
    float out[8] = {0};
    // Legacy SSE4.1 DPPS: imm=0xF5 -> sum all 4 (3 - 10 + 3 + 9 = 5.0f) -> lanes 0 and 2
    asm volatile(
        "movups (%1), %%xmm0\n"
        "movups (%2), %%xmm1\n"
        "dpps $0xf5, %%xmm1, %%xmm0\n"
        "movups %%xmm0, (%0)\n"
        : : "r"(out), "r"(a), "r"(b) : "xmm0", "xmm1", "memory");
    float exp_dpps[4] = {5.0f, 0.0f, 5.0f, 0.0f};
    chk_mem("dpps.f5", out, exp_dpps, 16);

    // VEX 256-bit VDPPS: low lane sum=5.0f -> 0,2; high lane (8 - 3 - 6 + 10 = 9.0f) -> 4,6
    asm volatile(
        "vmovups (%1), %%ymm0\n"
        "vmovups (%2), %%ymm1\n"
        "vdpps $0xf5, %%ymm1, %%ymm0, %%ymm2\n"
        "vmovups %%ymm2, (%0)\n"
        : : "r"(out), "r"(a), "r"(b) : "ymm0", "ymm1", "ymm2", "memory");
    float exp_vdpps[8] = {5.0f, 0.0f, 5.0f, 0.0f, 9.0f, 0.0f, 9.0f, 0.0f};
    chk_mem("vdpps.256", out, exp_vdpps, 32);

    // Legacy SSE4.1 DPPD: imm=0x32 -> sum both doubles -> lane 1 only
    double da[2] = {3.5, -4.0}, db[2] = {2.0, 1.5}, dout[2] = {0};
    asm volatile(
        "movupd (%1), %%xmm0\n"
        "movupd (%2), %%xmm1\n"
        "dppd $0x32, %%xmm1, %%xmm0\n"
        "movupd %%xmm0, (%0)\n"
        : : "r"(dout), "r"(da), "r"(db) : "xmm0", "xmm1", "memory");
    double exp_dppd[2] = {0.0, 1.0};
    chk_mem("dppd.32", dout, exp_dppd, 16);
}

static void test_phminposuw(void) {
    uint16_t cases[4][8] = {
        {100, 200, 50, 50, 300, 50, 400, 500},         // tie -> lowest idx 2, val 50
        {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF}, // all 0xFFFF -> idx 0
        {9, 8, 7, 6, 5, 4, 3, 0},                       // min 0 at lane 7
        {42, 42, 42, 42, 42, 42, 42, 42},               // all equal -> idx 0
    };
    uint16_t exp[4][2] = {{50, 2}, {0xFFFF, 0}, {0, 7}, {42, 0}};
    uint64_t hi_init[4] = {0, 0, 0xCAFEBABECAFEBABEULL, 0xDEADBEEFDEADBEEFULL};
    for (int c = 0; c < 4; c++) {
        uint16_t out[16] = {0};
        // Legacy PHMINPOSUW (including dst==src aliasing!)
        asm volatile(
            "vmovdqu (%2), %%ymm0\n"
            "movdqu (%1), %%xmm0\n"
            "phminposuw %%xmm0, %%xmm0\n"
            "vmovdqu %%ymm0, (%0)\n"
            : : "r"(out), "r"(cases[c]), "r"(hi_init) : "ymm0", "memory");
        chk64("phminposuw.val", out[0], exp[c][0]);
        chk64("phminposuw.idx", out[1], exp[c][1]);
        for (int k = 2; k < 8; k++) chk64("phminposuw.zero", out[k], 0);
        // Legacy SSE preserves upper 128b of YMM0
        chk_mem("phminposuw.pres_hi", out + 8, hi_init + 2, 16);

        // VEX VPHMINPOSUW (must zero upper 128b of YMM0)
        asm volatile(
            "vmovdqu (%2), %%ymm0\n"
            "vphminposuw (%1), %%xmm0\n"
            "vmovdqu %%ymm0, (%0)\n"
            : : "r"(out), "r"(cases[c]), "r"(hi_init) : "ymm0", "memory");
        chk64("vphminposuw.val", out[0], exp[c][0]);
        chk64("vphminposuw.idx", out[1], exp[c][1]);
        for (int k = 2; k < 16; k++) chk64("vphminposuw.zero", out[k], 0);
    }
}

static void ref_mpsadbw_128(uint16_t out[8], const uint8_t a[16], const uint8_t b[16], int imm) {
    int src_off = (imm & 3) * 4;
    int dst_off = ((imm >> 2) & 1) * 4;
    for (int i = 0; i < 8; i++) {
        uint16_t sum = 0;
        for (int k = 0; k < 4; k++) {
            int diff = (int)a[dst_off + i + k] - (int)b[src_off + k];
            sum += (uint16_t)(diff < 0 ? -diff : diff);
        }
        out[i] = sum;
    }
}

static void test_mpsadbw(void) {
    uint8_t a[32], b[32];
    for (int i = 0; i < 32; i++) {
        a[i] = (uint8_t)((i * 37 + 13) & 0xff);
        b[i] = (uint8_t)((i * 73 + 211) & 0xff);
    }
    a[0] = 0; a[1] = 255; b[0] = 255; b[1] = 0; // extreme differences
    uint16_t got[16], exp[16];

    // Legacy SSE4.1 MPSADBW imm=5 (dst_off=4, src_off=4)
    asm volatile(
        "movdqu (%1), %%xmm0\n"
        "movdqu (%2), %%xmm1\n"
        "mpsadbw $5, %%xmm1, %%xmm0\n"
        "movdqu %%xmm0, (%0)\n"
        : : "r"(got), "r"(a), "r"(b) : "xmm0", "xmm1", "memory");
    ref_mpsadbw_128(exp, a, b, 5);
    chk_mem("mpsadbw.5", got, exp, 16);

    // Legacy aliasing dst==src imm=3
    asm volatile(
        "movdqu (%1), %%xmm0\n"
        "mpsadbw $3, %%xmm0, %%xmm0\n"
        "movdqu %%xmm0, (%0)\n"
        : : "r"(got), "r"(a) : "xmm0", "memory");
    ref_mpsadbw_128(exp, a, a, 3);
    chk_mem("mpsadbw.alias", got, exp, 16);

    // VEX 256-bit VMPSADBW imm=0x2B (lo=3, hi=5)
    asm volatile(
        "vmovdqu (%1), %%ymm0\n"
        "vmovdqu (%2), %%ymm1\n"
        "vmpsadbw $0x2b, %%ymm1, %%ymm0, %%ymm2\n"
        "vmovdqu %%ymm2, (%0)\n"
        : : "r"(got), "r"(a), "r"(b) : "ymm0", "ymm1", "ymm2", "memory");
    ref_mpsadbw_128(exp, a, b, 0x2b & 7);
    ref_mpsadbw_128(exp + 8, a + 16, b + 16, (0x2b >> 3) & 7);
    chk_mem("vmpsadbw.256", got, exp, 32);
}

static void ref_pcmpstr(const uint8_t a[16], const uint8_t b[16], int imm, int explicit_len, int64_t ra, int64_t rb,
                        int return_mask, uint64_t *out_rcx, uint64_t out_xmm0[2], uint64_t *out_flags) {
    int words = imm & 1, n = words ? 8 : 16, bits = words ? 16 : 8, sign = imm & 2, agg = (imm >> 2) & 3;
    int ea[16], eb[16], la = n, lb = n;
    for (int i = n; i-- > 0;) {
        uint32_t x = words ? ((uint16_t *)a)[i] : a[i];
        uint32_t y = words ? ((uint16_t *)b)[i] : b[i];
        if (!explicit_len) {
            if (!x) la = i;
            if (!y) lb = i;
        }
        ea[i] = sign ? (int)(x << (32 - bits)) >> (32 - bits) : (int)x;
        eb[i] = sign ? (int)(y << (32 - bits)) >> (32 - bits) : (int)y;
    }
    if (explicit_len) {
        uint64_t ua = ra < 0 ? (uint64_t)0 - (uint64_t)ra : (uint64_t)ra;
        uint64_t ub = rb < 0 ? (uint64_t)0 - (uint64_t)rb : (uint64_t)rb;
        la = ua < (uint64_t)n ? (int)ua : n;
        lb = ub < (uint64_t)n ? (int)ub : n;
    }
    uint32_t res = 0;
    for (int j = 0; j < n; j++) {
        int hit = 0;
        if (agg == 0) {
            for (int i = 0; i < la && j < lb; i++) hit |= (ea[i] == eb[j]);
        } else if (agg == 1) {
            for (int i = 0; i + 1 < la && j < lb; i += 2) hit |= (ea[i] <= eb[j] && eb[j] <= ea[i + 1]);
        } else if (agg == 2) {
            hit = (j >= la || j >= lb) ? (j >= la && j >= lb) : (ea[j] == eb[j]);
        } else {
            hit = 1;
            for (int i = 0, k = j; i < n - j && i < la && hit; i++, k++) hit = (k < lb && ea[i] == eb[k]);
        }
        if (hit) res |= 1u << j;
    }
    uint32_t all = (1u << n) - 1, valid = (1u << lb) - 1;
    int pol = (imm >> 4) & 3;
    if (pol == 1) res ^= all;
    else if (pol == 3) res ^= valid;
    if (return_mask) {
        out_xmm0[0] = 0; out_xmm0[1] = 0;
        if (imm & 0x40) {
            uint64_t fill = words ? 0xffffULL : 0xffULL;
            for (int j = 0; j < n; j++) {
                if ((res >> j) & 1u) {
                    int bp = j * bits;
                    if (bp < 64) out_xmm0[0] |= fill << bp;
                    else out_xmm0[1] |= fill << (bp - 64);
                }
            }
        } else {
            out_xmm0[0] = res;
        }
    } else {
        *out_rcx = res ? ((imm & 0x40) ? (uint64_t)(31 - __builtin_clz(res)) : (uint64_t)__builtin_ctz(res)) : (uint64_t)n;
    }
    uint64_t fl = 0;
    if (res != 0) fl |= 0x001; // CF
    if (lb < n)   fl |= 0x040; // ZF
    if (la < n)   fl |= 0x080; // SF
    if (res & 1)  fl |= 0x800; // OF
    *out_flags = fl;
}

#define RUN_PCMP_E_I(INSN, IMM, A, B, LA, LB, OUT_RCX, OUT_FL) do { \
    uint64_t _rcx = 0, _fl = 0; \
    asm volatile( \
        "movdqu (%2), %%xmm1\n" \
        "movdqu (%3), %%xmm2\n" \
        INSN " $" #IMM ", %%xmm2, %%xmm1\n" \
        "pushfq\n popq %1\n" \
        : "=c"(_rcx), "=r"(_fl) \
        : "r"(A), "r"(B), "a"(LA), "d"(LB) \
        : "xmm1", "xmm2", "cc", "memory"); \
    OUT_RCX = _rcx; OUT_FL = _fl & 0x8D5ULL; \
} while (0)

#define RUN_PCMP_E_M(INSN, IMM, A, B, LA, LB, OUT_YMM0, OUT_FL) do { \
    uint64_t _fl = 0; \
    uint64_t _init[4] = {0xAAAA, 0xBBBB, 0xCCCC, 0xDDDD}; \
    asm volatile( \
        "vmovdqu (%4), %%ymm0\n" \
        "movdqu (%2), %%xmm1\n" \
        "movdqu (%3), %%xmm2\n" \
        INSN " $" #IMM ", %%xmm2, %%xmm1\n" \
        "pushfq\n popq %0\n" \
        "vmovdqu %%ymm0, (%1)\n" \
        : "=r"(_fl) \
        : "r"(OUT_YMM0), "r"(A), "r"(B), "r"(_init), "a"(LA), "d"(LB) \
        : "ymm0", "xmm1", "xmm2", "cc", "memory"); \
    OUT_FL = _fl & 0x8D5ULL; \
} while (0)

static void test_pcmpstr_all(void) {
    uint8_t a[16] = {'a','z','0','9', 0, 'A','Z','_','!', 1, 2, 3, 4, 5, 6, 7};
    uint8_t b[16] = {'H','e','l','l','o','_','9','9', 0, 'a','b','c','d','e','f','g'};
    int64_t lens[6] = {0, 1, 7, 16, -5, -100};

    for (int li = 0; li < 6; li++) {
        int64_t la = lens[li], lb = lens[(li + 2) % 6];
        uint64_t rcx = 0, fl = 0, exp_rcx = 0, exp_fl = 0, exp_m[2] = {0}, got_ymm[4] = {0};

        // PCMPESTRI (RANGES unsigned byte, LSB)
        RUN_PCMP_E_I("pcmpestri", 0x04, a, b, (int32_t)la, (int32_t)lb, rcx, fl);
        ref_pcmpstr(a, b, 0x04, 1, (int32_t)la, (int32_t)lb, 0, &exp_rcx, exp_m, &exp_fl);
        chk64("pcmpestri.04.rcx", rcx, exp_rcx); chk64("pcmpestri.04.fl", fl, exp_fl);

        // VPCMPESTRI (EQUAL_ORDERED signed word, masked neg polarity, MSB)
        RUN_PCMP_E_I("vpcmpestri", 0x7F, a, b, (int32_t)la, (int32_t)lb, rcx, fl);
        ref_pcmpstr(a, b, 0x7F, 1, (int32_t)la, (int32_t)lb, 0, &exp_rcx, exp_m, &exp_fl);
        chk64("vpcmpestri.7f.rcx", rcx, exp_rcx); chk64("vpcmpestri.7f.fl", fl, exp_fl);

        // PCMPESTRM (EQUAL_ANY byte, byte-mask imm&0x40, preserves YMM0 hi)
        RUN_PCMP_E_M("pcmpestrm", 0x40, a, b, (int32_t)la, (int32_t)lb, got_ymm, fl);
        ref_pcmpstr(a, b, 0x40, 1, (int32_t)la, (int32_t)lb, 1, &exp_rcx, exp_m, &exp_fl);
        chk64("pcmpestrm.40.lo", got_ymm[0], exp_m[0]); chk64("pcmpestrm.40.hi", got_ymm[1], exp_m[1]);
        chk64("pcmpestrm.40.pres2", got_ymm[2], 0xCCCC); chk64("pcmpestrm.40.fl", fl, exp_fl);

        // VPCMPESTRM (EQUAL_EACH word, bitmask, MUST zero YMM0 hi!)
        RUN_PCMP_E_M("vpcmpestrm", 0x19, a, b, (int32_t)la, (int32_t)lb, got_ymm, fl);
        ref_pcmpstr(a, b, 0x19, 1, (int32_t)la, (int32_t)lb, 1, &exp_rcx, exp_m, &exp_fl);
        chk64("vpcmpestrm.19.lo", got_ymm[0], exp_m[0]); chk64("vpcmpestrm.19.hi", got_ymm[1], exp_m[1]);
        chk64("vpcmpestrm.19.zero2", got_ymm[2], 0); chk64("vpcmpestrm.19.zero3", got_ymm[3], 0);
        chk64("vpcmpestrm.19.fl", fl, exp_fl);
    }

    // PCMPISTRM & VPCMPISTRM (implicit null-terminated length, both bitmask and byte-mask)
    uint64_t fl = 0, exp_rcx = 0, exp_fl = 0, exp_m[2] = {0}, got_ymm[4] = {0};
    RUN_PCMP_E_M("pcmpistrm", 0x44, a, b, 0, 0, got_ymm, fl);
    ref_pcmpstr(a, b, 0x44, 0, 0, 0, 1, &exp_rcx, exp_m, &exp_fl);
    chk64("pcmpistrm.44.lo", got_ymm[0], exp_m[0]); chk64("pcmpistrm.44.hi", got_ymm[1], exp_m[1]);
    chk64("pcmpistrm.44.fl", fl, exp_fl);

    RUN_PCMP_E_M("vpcmpistrm", 0x0C, a, b, 0, 0, got_ymm, fl);
    ref_pcmpstr(a, b, 0x0C, 0, 0, 0, 1, &exp_rcx, exp_m, &exp_fl);
    chk64("vpcmpistrm.0c.lo", got_ymm[0], exp_m[0]); chk64("vpcmpistrm.0c.hi", got_ymm[1], exp_m[1]);
    chk64("vpcmpistrm.0c.zero2", got_ymm[2], 0); chk64("vpcmpistrm.0c.fl", fl, exp_fl);
}

static void test_maskmov(void) {
    uint8_t dst[16], src[16], mask[16], exp[16];
    for (int i = 0; i < 16; i++) {
        dst[i] = (uint8_t)(0xA0 + i);
        src[i] = (uint8_t)(0x10 + i);
        mask[i] = (i & 1) ? 0x80 : 0x7F; // only odd bytes written
        exp[i] = (mask[i] & 0x80) ? src[i] : dst[i];
    }
    uint64_t fl_before = 0, fl_after = 0;
    asm volatile(
        "movdqu (%2), %%xmm0\n"
        "movdqu (%3), %%xmm1\n"
        "movq %4, %%rdi\n"
        "stc\n pushfq\n popq %0\n"
        "maskmovdqu %%xmm1, %%xmm0\n"
        "pushfq\n popq %1\n"
        : "=&r"(fl_before), "=&r"(fl_after)
        : "r"(src), "r"(mask), "r"(dst)
        : "rdi", "xmm0", "xmm1", "cc", "memory");
    chk_mem("maskmovdqu", dst, exp, 16);
    chk64("maskmovdqu.fl", fl_after & 0x8D5ULL, fl_before & 0x8D5ULL);

    // VMASKMOVDQU (flip mask polarity)
    for (int i = 0; i < 16; i++) {
        dst[i] = (uint8_t)(0xB0 + i);
        mask[i] = (i & 1) ? 0x00 : 0xFF;
        exp[i] = (mask[i] & 0x80) ? src[i] : dst[i];
    }
    asm volatile(
        "vmovdqu (%0), %%xmm0\n"
        "vmovdqu (%1), %%xmm1\n"
        "movq %2, %%rdi\n"
        "vmaskmovdqu %%xmm1, %%xmm0\n"
        : : "r"(src), "r"(mask), "r"(dst) : "rdi", "xmm0", "xmm1", "memory");
    chk_mem("vmaskmovdqu", dst, exp, 16);

    // MASKMOVQ (MMX 8 bytes)
    uint8_t mdst[8] = {1,2,3,4,5,6,7,8};
    uint8_t msrc[8] = {0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98};
    uint8_t mmask[8] = {0x80,0x00,0xFF,0x7F,0x81,0x10,0xFE,0x01};
    uint8_t mexp[8];
    for (int i = 0; i < 8; i++) mexp[i] = (mmask[i] & 0x80) ? msrc[i] : mdst[i];
    asm volatile(
        "movq (%0), %%mm0\n"
        "movq (%1), %%mm1\n"
        "movq %2, %%rdi\n"
        "maskmovq %%mm1, %%mm0\n"
        "emms\n"
        : : "r"(msrc), "r"(mmask), "r"(mdst) : "rdi", "mm0", "mm1", "memory");
    chk_mem("maskmovq", mdst, mexp, 8);
}

static void test_mmx_bridge(void) {
    uint64_t val = 0x0123456789ABCDEFULL;
    uint64_t out_xmm[2] = {0x1111, 0x2222};
    uint64_t out_mm = 0;
    // MOVQ2DQ (zeroes upper 64 bits) and MOVDQ2Q
    asm volatile(
        "movq (%1), %%mm2\n"
        "movdqu (%0), %%xmm3\n"
        "movq2dq %%mm2, %%xmm3\n"
        "movdqu %%xmm3, (%0)\n"
        "movdq2q %%xmm3, %%mm4\n"
        "movq %%mm4, (%2)\n"
        "emms\n"
        : : "r"(out_xmm), "r"(&val), "r"(&out_mm) : "xmm3", "mm2", "mm4", "memory");
    chk64("movq2dq.lo", out_xmm[0], val);
    chk64("movq2dq.hi", out_xmm[1], 0);
    chk64("movdq2q", out_mm, val);

    // CVTPI2PS (preserves upper 64 bits of XMM!)
    int32_t i2[2] = {-7, 42};
    float f4[4] = {0.0f, 0.0f, 99.5f, -12.25f};
    asm volatile(
        "movups (%0), %%xmm0\n"
        "movq (%1), %%mm1\n"
        "cvtpi2ps %%mm1, %%xmm0\n"
        "movups %%xmm0, (%0)\n"
        "emms\n"
        : : "r"(f4), "r"(i2) : "xmm0", "mm1", "memory");
    float exp_f4[4] = {-7.0f, 42.0f, 99.5f, -12.25f};
    chk_mem("cvtpi2ps", f4, exp_f4, 16);

    // CVTPI2PD
    double d2[2] = {0};
    asm volatile(
        "movq (%1), %%mm1\n"
        "cvtpi2pd %%mm1, %%xmm0\n"
        "movupd %%xmm0, (%0)\n"
        "emms\n"
        : : "r"(d2), "r"(i2) : "xmm0", "mm1", "memory");
    double exp_d2[2] = {-7.0, 42.0};
    chk_mem("cvtpi2pd", d2, exp_d2, 16);

    // CVTPS2PI & CVTTPS2PI (including out-of-range -> 0x80000000)
    float fin[4] = {-2.7f, 1e20f, 0.0f, 0.0f};
    int32_t r_near[2] = {0}, r_trunc[2] = {0};
    asm volatile(
        "movups (%2), %%xmm0\n"
        "cvtps2pi %%xmm0, %%mm0\n"
        "movq %%mm0, (%0)\n"
        "cvttps2pi %%xmm0, %%mm1\n"
        "movq %%mm1, (%1)\n"
        "emms\n"
        : : "r"(r_near), "r"(r_trunc), "r"(fin) : "xmm0", "mm0", "mm1", "memory");
    chk64("cvtps2pi.0", (uint32_t)r_near[0], (uint32_t)-3);
    chk64("cvtps2pi.1", (uint32_t)r_near[1], 0x80000000u);
    chk64("cvttps2pi.0", (uint32_t)r_trunc[0], (uint32_t)-2);
    chk64("cvttps2pi.1", (uint32_t)r_trunc[1], 0x80000000u);

    // CVTPD2PI & CVTTPD2PI
    double din[2] = {3.8, -1e20};
    asm volatile(
        "movupd (%2), %%xmm0\n"
        "cvtpd2pi %%xmm0, %%mm0\n"
        "movq %%mm0, (%0)\n"
        "cvttpd2pi %%xmm0, %%mm1\n"
        "movq %%mm1, (%1)\n"
        "emms\n"
        : : "r"(r_near), "r"(r_trunc), "r"(din) : "xmm0", "mm0", "mm1", "memory");
    chk64("cvtpd2pi.0", (uint32_t)r_near[0], 4u);
    chk64("cvtpd2pi.1", (uint32_t)r_near[1], 0x80000000u);
    chk64("cvttpd2pi.0", (uint32_t)r_trunc[0], 3u);
    chk64("cvttpd2pi.1", (uint32_t)r_trunc[1], 0x80000000u);
}

static void test_rdrand16(void) {
    uint64_t r = 0xDEADBEEFCAFE0000ULL, fl = 0;
    asm volatile(
        "rdrandw %w0\n"
        "pushfq\n popq %1\n"
        : "+r"(r), "=r"(fl) : : "cc");
    chk64("rdrand16.hi_pres", r >> 16, 0xDEADBEEFCAFEULL);
    chk64("rdrand16.fl", fl & 0x8D5ULL, 1ULL); // CF=1, OF/SF/ZF/AF/PF=0
}

static void test_avx2_gather(void) {
    int32_t tbl32[16];
    int64_t tbl64[8];
    for (int i = 0; i < 16; i++) tbl32[i] = (i + 1) * 111;
    for (int i = 0; i < 8; i++) tbl64[i] = 0x100000000000ULL + (int64_t)i * 0x12345;

    int32_t idx32[8] = {15, 0, 7, 3, 12, 1, 9, 4};
    int32_t mask32[8] = {-1, 0, -1, -1, 0, -1, -1, 0};
    int32_t dst32[8] = {9, 9, 9, 9, 9, 9, 9, 9};
    int32_t mask_after[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    asm volatile(
        "vmovdqu (%0), %%ymm0\n"
        "vmovdqu (%1), %%ymm1\n"
        "vmovdqu (%2), %%ymm2\n"
        "vpgatherdd %%ymm2, (%3,%%ymm1,4), %%ymm0\n"
        "vmovdqu %%ymm0, (%0)\n"
        "vmovdqu %%ymm2, (%4)\n"
        : : "r"(dst32), "r"(idx32), "r"(mask32), "r"(tbl32), "r"(mask_after)
        : "ymm0", "ymm1", "ymm2", "memory");
    for (int i = 0; i < 8; i++) {
        int32_t exp = mask32[i] < 0 ? tbl32[idx32[i]] : 9;
        chk64("vpgatherdd", (uint32_t)dst32[i], (uint32_t)exp);
        chk64("vpgatherdd.mask0", (uint32_t)mask_after[i], 0);
    }

    // 128-bit VPGATHERQD zeroes upper 64 bits of XMM and upper 128 bits of YMM
    int64_t idx64[2] = {14, 2};
    int32_t m_qd[4] = {-1, -1, -1, -1};
    int32_t d_qd[8] = {7, 7, 7, 7, 7, 7, 7, 7};
    asm volatile(
        "vmovdqu (%0), %%ymm0\n"
        "vmovdqu (%1), %%xmm1\n"
        "vmovdqu (%2), %%xmm2\n"
        "vpgatherqd %%xmm2, (%3,%%xmm1,4), %%xmm0\n"
        "vmovdqu %%ymm0, (%0)\n"
        : : "r"(d_qd), "r"(idx64), "r"(m_qd), "r"(tbl32)
        : "ymm0", "xmm1", "xmm2", "memory");
    chk64("vpgatherqd.0", (uint32_t)d_qd[0], (uint32_t)tbl32[14]);
    chk64("vpgatherqd.1", (uint32_t)d_qd[1], (uint32_t)tbl32[2]);
    for (int i = 2; i < 8; i++) chk64("vpgatherqd.zero", (uint32_t)d_qd[i], 0);

    // 256-bit VPGATHERQQ
    int64_t idx_qq[4] = {7, 0, 5, 2};
    int64_t m_qq[4] = {-1, 0, -1, -1};
    int64_t d_qq[4] = {55, 66, 77, 88};
    asm volatile(
        "vmovdqu (%0), %%ymm0\n"
        "vmovdqu (%1), %%ymm1\n"
        "vmovdqu (%2), %%ymm2\n"
        "vpgatherqq %%ymm2, (%3,%%ymm1,8), %%ymm0\n"
        "vmovdqu %%ymm0, (%0)\n"
        : : "r"(d_qq), "r"(idx_qq), "r"(m_qq), "r"(tbl64)
        : "ymm0", "ymm1", "ymm2", "memory");
    chk64("vpgatherqq.0", (uint64_t)d_qq[0], (uint64_t)tbl64[7]);
    chk64("vpgatherqq.1", (uint64_t)d_qq[1], 66ULL);
    chk64("vpgatherqq.2", (uint64_t)d_qq[2], (uint64_t)tbl64[5]);
    chk64("vpgatherqq.3", (uint64_t)d_qq[3], (uint64_t)tbl64[2]);
}

static void test_fsgsbase(void) {
    uint64_t fs_slot = 0x1122334455667788ULL;
    uint64_t gs_slot = 0x8877665544332211ULL;
    uint64_t orig_fs = 0, orig_gs = 0, got_fs64 = 0, got_gs64 = 0, got_fs32 = 0, got_gs32 = 0;
    uint64_t read_fs_val = 0, read_gs_val = 0, fl_before = 0, fl_after = 0;
    asm volatile(
        "rdfsbaseq %0\n"
        "rdgsbaseq %1\n"
        "stc\n pushfq\n popq %8\n"
        "wrfsbaseq %10\n"
        "wrgsbaseq %11\n"
        "rdfsbaseq %2\n"
        "rdgsbaseq %3\n"
        "movq %%fs:0, %6\n"
        "movq %%gs:0, %7\n"
        "rdfsbasel %k4\n"
        "rdgsbasel %k5\n"
        "pushfq\n popq %9\n"
        "wrfsbaseq %0\n"
        "wrgsbaseq %1\n"
        : "=&r"(orig_fs), "=&r"(orig_gs), "=&r"(got_fs64), "=&r"(got_gs64),
          "=&r"(got_fs32), "=&r"(got_gs32), "=&r"(read_fs_val), "=&r"(read_gs_val),
          "=&r"(fl_before), "=&r"(fl_after)
        : "r"((uint64_t)&fs_slot), "r"((uint64_t)&gs_slot)
        : "cc", "memory");
    chk64("fsgsbase.fs64", got_fs64, (uint64_t)&fs_slot);
    chk64("fsgsbase.gs64", got_gs64, (uint64_t)&gs_slot);
    chk64("fsgsbase.fs32", got_fs32, (uint32_t)(uint64_t)&fs_slot);
    chk64("fsgsbase.gs32", got_gs32, (uint32_t)(uint64_t)&gs_slot);
    chk64("fsgsbase.fs_mem", read_fs_val, fs_slot);
    chk64("fsgsbase.gs_mem", read_gs_val, gs_slot);
    chk64("fsgsbase.fl", fl_after & 0x8D5ULL, fl_before & 0x8D5ULL);

    // 32-bit WRFSBASE/WRGSBASE zero-extends into 64-bit base
    uint64_t got_zext = 0;
    asm volatile(
        "rdfsbaseq %1\n"
        "movq $0xFFFF000012345678, %%rax\n"
        "wrfsbasel %%eax\n"
        "rdfsbaseq %0\n"
        "wrfsbaseq %1\n"
        : "=&r"(got_zext), "=&r"(orig_fs) : : "rax");
    chk64("fsgsbase.wr32_zext", got_zext, 0x12345678ULL);
}

int flat_main(void) {
    test_zeroing_and_sse_preserve();
    test_avx2_int_and_shifts();
    test_permutes_broadcasts_blends();
    test_fma_cmp_cvt_maskmov();
    test_pcmpistri_eq_each();
    test_dpps_dppd();
    test_phminposuw();
    test_mpsadbw();
    test_pcmpstr_all();
    test_maskmov();
    test_mmx_bridge();
    test_rdrand16();
    test_avx2_gather();
    test_fsgsbase();
    if (fails) {
        printf("VEX FAILURES: %d\n", fails);
        return 1;
    }
    puts("PASS all AVX/AVX2/FMA3/F16C/SSE4.1/SSE4.2/MMX/RDRAND tests");
    return 0;
}
