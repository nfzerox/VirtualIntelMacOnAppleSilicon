// fxsave and fxrstor in both formats. What one restores the other must save back, the registers and modes must really be the image's, and
// nothing from byte 416 on may change. Rosetta is no reference: its images show FIP, FDP and FOP as zero and empty registers as the
// indefinite. So the checks are of the engine against itself, and the lines printed are for comparing one build with another.
#include "flatlibc.h"

void fx_save64(void *image), fx_save32(void *image);
// Restores the image, then stores xmm0, xmm9, xmm15 and MXCSR to probe.
void fx_apply64(const void *image, void *probe), fx_apply32(const void *image, void *probe);
// Under the MXCSR in force: 2.5 and -2.5 to integers, a denormal times 2^200, and the smallest normal times 0.3.
void fx_math(uint64_t out[4]);
void fx_state(unsigned long which); // leaves x87, MMX and SSE in one of several states
void fx_words(void *out); // MXCSR, then the x87 control and status words, as their own instructions read them
void fx_pop8(void *out); // fstpt eight times, 16 bytes apart
__asm__(".text\n"
        "_fx_save64: fxsave64 (%rdi)\n ret\n"
        "_fx_save32: fxsave (%rdi)\n ret\n"
        "_fx_apply64: fxrstor64 (%rdi)\n jmp 1f\n"
        "_fx_apply32: fxrstor (%rdi)\n"
        "1: movdqu %xmm0, (%rsi)\n movdqu %xmm9, 16(%rsi)\n movdqu %xmm15, 32(%rsi)\n stmxcsr 48(%rsi)\n ret\n"
        "_fx_words: stmxcsr (%rdi)\n fnstcw 4(%rdi)\n fnstsw 6(%rdi)\n ret\n"
        "_fx_pop8: fstpt (%rdi)\n fstpt 16(%rdi)\n fstpt 32(%rdi)\n fstpt 48(%rdi)\n fstpt 64(%rdi)\n fstpt 80(%rdi)\n fstpt 96(%rdi)\n fstpt 112(%rdi)\n ret\n"
        "_fx_math:\n"
        " cvtsd2si fx_c(%rip), %rax\n movq %rax, (%rdi)\n cvtsd2si fx_c+8(%rip), %rax\n movq %rax, 8(%rdi)\n"
        " movsd fx_c+16(%rip), %xmm0\n mulsd fx_c+24(%rip), %xmm0\n movq %xmm0, 16(%rdi)\n"
        " movsd fx_c+32(%rip), %xmm0\n mulsd fx_c+40(%rip), %xmm0\n movq %xmm0, 24(%rdi)\n ret\n"
        "_fx_state:\n"
        " fninit\n ldmxcsr fx_mx(%rip)\n"
        " cmpq $1, %rdi\n jb 9f\n fld1\n fldpi\n" // two on the stack
        " cmpq $2, %rdi\n jb 9f\n fldz\n fchs\n fldl2e\n fldt fx_t(%rip)\n fldt fx_t+16(%rip)\n fldt fx_t+32(%rip)\n fld1\n" // all eight in use
        " cmpq $3, %rdi\n jb 9f\n fstp %st(0)\n fstp %st(0)\n fxch %st(2)\n ffree %st(1)\n" // a hole, and TOP moved
        " cmpq $4, %rdi\n jb 9f\n fldcw fx_cw(%rip)\n fldl fx_c(%rip)\n fsqrt\n" // 24-bit precision rounding up, and an inexact result
        " cmpq $5, %rdi\n jb 9f\n ldmxcsr fx_mx+4(%rip)\n movsd fx_c(%rip), %xmm3\n divsd fx_c+48(%rip), %xmm3\n xorps %xmm6, %xmm6\n divsd %xmm6, %xmm3\n"
        " pcmpeqb %xmm12, %xmm12\n movdqu fx_t(%rip), %xmm15\n" // rounding down with DAZ, inexact and divide by zero, vectors set
        " cmpq $6, %rdi\n jb 9f\n movq fx_t+3(%rip), %mm3\n paddb %mm3, %mm3\n movq %mm3, %mm6\n" // MMX: every tag valid, TOP at zero
        "9: ret\n"
        ".data\n .p2align 4\n"
        "fx_c: .quad 0x4004000000000000, 0xC004000000000000, 0x0000000000000001, 0x4C70000000000000, 0x0010000000000000, 0x3FD3333333333333, 0x4008000000000000\n"
        "fx_t: .quad 0xC90FDAA22168C235, 0x4000, 0x8000000000000000, 0x7FFF, 0x0000000000000001, 0x8000\n"
        "fx_mx: .long 0x1F80, 0x3FC0\n"
        "fx_cw: .word 0x087F\n");

static uint8_t image[512] __attribute__((aligned(64))), back[512] __attribute__((aligned(64))), clean[512] __attribute__((aligned(64)));
static uint8_t want[512], probe[64] __attribute__((aligned(16)));
static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static uint64_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}
static uint64_t hash(const uint8_t *p, int n) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (int i = 0; i < n; i++)
        h = (h ^ p[i]) * 0x100000001b3ULL;
    return h;
}
static int bad;
static void check(int ok, const char *what, unsigned long round) {
    if (!ok) {
        bad++;
        if (bad < 20)
            printf("WRONG %s, case %lu\n", what, round);
    }
}

int flat_main(unsigned long a0, unsigned long a1) {
    (void)a0, (void)a1;
    fx_save64(clean);
    memset(want, 0xA5, 96);
    uint64_t untouched = hash(want, 96);
    // States reached by instructions, saved in both formats.
    for (unsigned long s = 0; s < 7; s++) {
        fx_state(s);
        fx_words(probe);
        memset(back, 0xA5, 512);
        fx_save64(back);
        uint64_t wide = hash(back, 512);
        check(!memcmp(back + 24, probe, 4) && !memcmp(back, probe + 4, 4), "MXCSR and the x87 words of a state", s);
        if (s == 1) // pi over 1.0 from an empty stack: TOP at 6, and ST0 is physical register 6
            check(*(uint64_t *)(back + 32) == 0xC90FDAA22168C235ULL && *(uint16_t *)(back + 40) == 0x4000 && *(uint64_t *)(back + 48) == 1ULL << 63 &&
                      *(uint16_t *)(back + 56) == 0x3FFF && (back[3] >> 3 & 7) == 6 && back[4] == 0xC0,
                  "registers in stack order", s);
        check(*(uint32_t *)(back + 28) == 0xFFFF && back[5] == 0 && hash(back + 416, 96) == untouched, "64-bit image of a state", s);
        memset(back, 0xA5, 512);
        fx_save32(back);
        check(back[14] == 0 && back[15] == 0 && back[22] == 0 && back[23] == 0 && hash(back + 416, 96) == untouched, "32-bit image of a state", s);
        printf("state %lu %016lx %016lx\n", s, wide, hash(back, 512));
        fx_apply64(clean, probe);
    }
    // What a restore puts in the registers, read by the x87 itself: TOP at 5 and eight normal values, popped one by one.
    memcpy(image, clean, 512);
    *(uint16_t *)image = 0x37F;
    *(uint16_t *)(image + 2) = 5 << 11;
    image[4] = 0xFF;
    for (int i = 0; i < 8; i++) {
        *(uint64_t *)(image + 32 + 16 * i) = 1ULL << 63 | 0x0123456789ABCDEFULL * (uint64_t)(i + 1) >> 1;
        *(uint64_t *)(image + 40 + 16 * i) = 0x3FFF + (uint64_t)i * 3;
    }
    fx_apply64(image, probe);
    fx_pop8(back);
    for (unsigned long i = 0; i < 8; i++)
        check(!memcmp(back + 16 * i, image + 32 + 16 * i, 10), "register popped after a restore", i);
    fx_apply64(clean, probe);
    // Images of any bits: every rounding mode, DAZ, FZ and flag, the exceptions masked and MXCSR's reserved bits clear, as a restore requires.
    for (unsigned long r = 0; r < 4000; r++) {
        int wide = r & 1;
        for (int i = 0; i < 512; i += 8)
            *(uint64_t *)(image + i) = rnd();
        uint32_t mx = ((uint32_t)rnd() & 0xE07F) | 0x1F80;
        *(uint32_t *)(image + 24) = mx;
        memcpy(want, image, 416);
        memset(want + 416, 0xA5, 96);
        want[5] = 0;
        want[7] &= 7; // FOP has 11 bits
        if (!wide)
            want[14] = want[15] = want[22] = want[23] = 0;
        want[28] = want[29] = 0xFF;
        want[30] = want[31] = 0;
        for (int i = 0; i < 8; i++)
            memset(want + 32 + 16 * i + 10, 0, 6);
        memset(back, 0xA5, 512);
        (wide ? fx_apply64 : fx_apply32)(image, probe);
        (wide ? fx_save64 : fx_save32)(back);
        check(!memcmp(back, want, 512), "image after a restore and a save", r);
        check(!memcmp(probe, image + 160, 16) && !memcmp(probe + 16, image + 160 + 9 * 16, 16) && !memcmp(probe + 32, image + 160 + 15 * 16, 16), "vector registers", r);
        check(*(uint32_t *)(probe + 48) == mx, "MXCSR read back", r);
        uint64_t m[4];
        fx_math(m);
        static const long up[4] = {2, 2, 3, 2}, down[4] = {-2, -3, -2, -2};
        check((long)m[0] == up[mx >> 13 & 3] && (long)m[1] == down[mx >> 13 & 3], "rounding mode", r);
        check(!m[2] == !!(mx & 0x40), "denormals are zeros", r);
        check(!m[3] == !!(mx & 0x8000), "flush to zero", r);
        if (r < 16)
            printf("image %lu %016lx %016lx %lx %lx %lx %lx\n", r, hash(back, 512), hash(probe, 52), m[0], m[1], m[2], m[3]);
        fx_apply64(clean, probe);
    }
    printf("%d wrong\n", bad);
    return bad != 0;
}
