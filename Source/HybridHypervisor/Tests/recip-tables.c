// Reads rcpps's and rsqrtps's tables back from the translator this runs under, and holds recip.h's model to it. Build with -arch x86_64 for Rosetta.
// Without PROVE: prints the 4096 table words. With it: all 2^32 inputs through both instructions against the model, the scalar forms on a
// sample, and MXCSR's status bits, which must stay clear. recip-tables.py builds and runs both.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <xmmintrin.h>
#include <emmintrin.h>

#ifndef PROVE
static uint32_t one(int rsqrt, uint32_t x) {
    __m128 v = _mm_castsi128_ps(_mm_set1_epi32((int)x));
    return (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(rsqrt ? _mm_rsqrt_ps(v) : _mm_rcp_ps(v)));
}
int main(void) {
    for (uint32_t i = 0; i < 2048; i++)
        printf("%06x\n", one(0, 127u << 23 | i << 12) & 0x7fffff);
    for (uint32_t i = 0; i < 2048; i++)
        printf("%06x\n", one(1, (i & 1024 ? 127u : 128u) << 23 | (i & 1023) << 13) & 0x7fffff);
    return 0;
}
#else
#include "recip.h"

enum { THREADS = 8 };
static struct {
    uint64_t bad[2];
    uint32_t first[2], flags;
} result[THREADS];

static void *sweep(void *arg) {
    int t = (int)(intptr_t)arg;
    _mm_setcsr(0x1f80);
    uint64_t from = (uint64_t)t << 32 >> 3, to = from + (1ULL << 29);
    for (uint64_t x = from; x < to; x += 4) {
        __m128 v = _mm_castsi128_ps(_mm_setr_epi32((int)x, (int)(x + 1), (int)(x + 2), (int)(x + 3)));
        uint32_t got[2][4];
        _mm_storeu_ps((float *)got[0], _mm_rcp_ps(v));
        _mm_storeu_ps((float *)got[1], _mm_rsqrt_ps(v));
        for (uint32_t k = 0; k < 4; k++) {
            uint32_t want[2] = {recip_rcp((uint32_t)x + k), recip_rsqrt((uint32_t)x + k)};
            for (int op = 0; op < 2; op++)
                if (got[op][k] != want[op] && !result[t].bad[op]++)
                    result[t].first[op] = (uint32_t)x + k;
        }
    }
    result[t].flags = _mm_getcsr() & 0x3f;
    return 0;
}

int main(void) {
    pthread_t threads[THREADS];
    for (intptr_t t = 0; t < THREADS; t++)
        pthread_create(&threads[t], 0, sweep, (void *)t);
    uint64_t bad[2] = {0, 0};
    uint32_t flags = 0;
    int failed = 0;
    for (int t = 0; t < THREADS; t++) {
        pthread_join(threads[t], 0);
        flags |= result[t].flags;
        for (int op = 0; op < 2; op++) {
            if (result[t].bad[op] && !bad[op])
                printf("%s first differs at %08x\n", op ? "rsqrtps" : "rcpps", result[t].first[op]);
            bad[op] += result[t].bad[op];
        }
    }
    printf("rcpps: %llu of 4294967296 inputs differ from the model\nrsqrtps: %llu differ\nstatus flags raised: %02x\n", (unsigned long long)bad[0],
           (unsigned long long)bad[1], flags);
    failed |= bad[0] || bad[1] || flags;
    // The scalar forms: the low lane by the same rule, the others the destination's.
    uint64_t scalar_bad = 0, s = 0x9E3779B97F4A7C15ULL;
    _mm_setcsr(0x1f80);
    for (int i = 0; i < 4000000; i++) {
        uint32_t in[8];
        for (int k = 0; k < 8; k++) {
            s ^= s << 13, s ^= s >> 7, s ^= s << 17;
            in[k] = (uint32_t)s;
            if ((s >> 40 & 15) == 0) // more of the ends of the range
                in[k] = (in[k] & 0x807fffff) | (uint32_t)((s >> 44 & 3) == 0 ? 0 : (s >> 44 & 3) == 1 ? 255 : 252 + (s >> 46 & 3)) << 23;
        }
        __m128 a = _mm_loadu_ps((float *)in), b = _mm_loadu_ps((float *)in + 4), r = a, q = a;
        uint32_t got[2][4];
        __asm__("rcpss %1, %0" : "+x"(r) : "x"(b)); // the intrinsics take one operand, and the destination's lanes are the point
        __asm__("rsqrtss %1, %0" : "+x"(q) : "x"(b));
        _mm_storeu_ps((float *)got[0], r);
        _mm_storeu_ps((float *)got[1], q);
        for (int op = 0; op < 2; op++)
            scalar_bad += got[op][0] != (op ? recip_rsqrt(in[4]) : recip_rcp(in[4])) || got[op][1] != in[1] || got[op][2] != in[2] || got[op][3] != in[3];
    }
    printf("rcpss and rsqrtss: %llu of 8000000 differ, flags %02x\n", (unsigned long long)scalar_bad, _mm_getcsr() & 0x3f);
    return failed || scalar_bad || (_mm_getcsr() & 0x3f);
}
#endif
