// Sixteen ymm registers with distinct values, under a kernel that turns AVX on itself, through everything that carries their upper halves
// out of the vCPU and back: the host reading the whole state and writing it again (engine-run --kernel-capi does that every 2 ms, and once
// on request with every upper half changed in a known way), and xsave and xrstor, in one page and across two. ymm0-7 keep their upper
// halves in ARM registers and ymm8-15 in the context, so a lost or stale half shows in one group or the other.
// ENGINE_TZCNT=1 engine-run --kernel-capi ymm-state: AVX takes the Haswell model. Exit 0 through port 0xF4 when nothing was lost.
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned u32;
typedef unsigned long long u64;

static void outb(u16 port, u8 v) { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port)); }
static void outl(u16 port, u32 v) { __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port)); }
static void say(const char *s) {
    while (*s)
        outb(0xE9, (u8)*s++);
}

void ymm_load(const u64 (*v)[4]);
void ymm_store(u64 (*v)[4]);
void ymm_spin(u64 passes, const u64 *flip);
void avx_on(void);
void xsave_to(void *area, u32 mask);
void xrstor_from(const void *area, u32 mask);
__asm__(".text\n"
        "_avx_on:\n movq %cr4, %rax\n orq $0x40000, %rax\n movq %rax, %cr4\n xorl %ecx, %ecx\n movl $7, %eax\n xorl %edx, %edx\n xsetbv\n ret\n"
        "_xsave_to:\n movl %esi, %eax\n xorl %edx, %edx\n xsave64 (%rdi)\n ret\n"
        "_xrstor_from:\n movl %esi, %eax\n xorl %edx, %edx\n xrstor64 (%rdi)\n ret\n"
        "_ymm_load:\n"
        " vmovdqu 0(%rdi), %ymm0\n vmovdqu 32(%rdi), %ymm1\n vmovdqu 64(%rdi), %ymm2\n vmovdqu 96(%rdi), %ymm3\n"
        " vmovdqu 128(%rdi), %ymm4\n vmovdqu 160(%rdi), %ymm5\n vmovdqu 192(%rdi), %ymm6\n vmovdqu 224(%rdi), %ymm7\n"
        " vmovdqu 256(%rdi), %ymm8\n vmovdqu 288(%rdi), %ymm9\n vmovdqu 320(%rdi), %ymm10\n vmovdqu 352(%rdi), %ymm11\n"
        " vmovdqu 384(%rdi), %ymm12\n vmovdqu 416(%rdi), %ymm13\n vmovdqu 448(%rdi), %ymm14\n vmovdqu 480(%rdi), %ymm15\n ret\n"
        "_ymm_store:\n"
        " vmovdqu %ymm0, 0(%rdi)\n vmovdqu %ymm1, 32(%rdi)\n vmovdqu %ymm2, 64(%rdi)\n vmovdqu %ymm3, 96(%rdi)\n"
        " vmovdqu %ymm4, 128(%rdi)\n vmovdqu %ymm5, 160(%rdi)\n vmovdqu %ymm6, 192(%rdi)\n vmovdqu %ymm7, 224(%rdi)\n"
        " vmovdqu %ymm8, 256(%rdi)\n vmovdqu %ymm9, 288(%rdi)\n vmovdqu %ymm10, 320(%rdi)\n vmovdqu %ymm11, 352(%rdi)\n"
        " vmovdqu %ymm12, 384(%rdi)\n vmovdqu %ymm13, 416(%rdi)\n vmovdqu %ymm14, 448(%rdi)\n vmovdqu %ymm15, 480(%rdi)\n ret\n"
        // Every register changed and changed back, so a stop between any two instructions finds values that are not the resting ones.
        "_ymm_spin:\n"
        "1:\n"
        " vpxor (%rsi), %ymm0, %ymm0\n vpxor (%rsi), %ymm1, %ymm1\n vpxor (%rsi), %ymm2, %ymm2\n vpxor (%rsi), %ymm3, %ymm3\n"
        " vpxor (%rsi), %ymm4, %ymm4\n vpxor (%rsi), %ymm5, %ymm5\n vpxor (%rsi), %ymm6, %ymm6\n vpxor (%rsi), %ymm7, %ymm7\n"
        " vpxor (%rsi), %ymm8, %ymm8\n vpxor (%rsi), %ymm9, %ymm9\n vpxor (%rsi), %ymm10, %ymm10\n vpxor (%rsi), %ymm11, %ymm11\n"
        " vpxor (%rsi), %ymm12, %ymm12\n vpxor (%rsi), %ymm13, %ymm13\n vpxor (%rsi), %ymm14, %ymm14\n vpxor (%rsi), %ymm15, %ymm15\n"
        " vpxor (%rsi), %ymm0, %ymm0\n vpxor (%rsi), %ymm1, %ymm1\n vpxor (%rsi), %ymm2, %ymm2\n vpxor (%rsi), %ymm3, %ymm3\n"
        " vpxor (%rsi), %ymm4, %ymm4\n vpxor (%rsi), %ymm5, %ymm5\n vpxor (%rsi), %ymm6, %ymm6\n vpxor (%rsi), %ymm7, %ymm7\n"
        " vpxor (%rsi), %ymm8, %ymm8\n vpxor (%rsi), %ymm9, %ymm9\n vpxor (%rsi), %ymm10, %ymm10\n vpxor (%rsi), %ymm11, %ymm11\n"
        " vpxor (%rsi), %ymm12, %ymm12\n vpxor (%rsi), %ymm13, %ymm13\n vpxor (%rsi), %ymm14, %ymm14\n vpxor (%rsi), %ymm15, %ymm15\n"
        " subq $1, %rdi\n jnz 1b\n ret\n");

static u64 want[16][4] __attribute__((aligned(32))), got[16][4] __attribute__((aligned(32))), other[16][4] __attribute__((aligned(32)));
static const u64 flip[4] __attribute__((aligned(32))) = {0x0f0f0f0f0f0f0f0fULL, 0x3333333333333333ULL, 0x5555555555555555ULL, 0xff00ff00ff00ff00ULL};
static u8 pages[3 * 4096] __attribute__((aligned(4096)));
static u32 failures;

static void check(const char *what) {
    ymm_store(got);
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 4; j++)
            if (got[i][j] != want[i][j]) {
                say("FAIL ");
                say(what);
                say(": ymm");
                outb(0xE9, (u8)('0' + i / 10));
                outb(0xE9, (u8)('0' + i % 10));
                say(j < 2 ? " lower half\n" : " upper half\n");
                failures++;
                break;
            }
}

static void clear(u8 *p, u32 n) {
    for (u32 i = 0; i < n; i++)
        p[i] = 0;
}

// xsave at `area`, its AVX image checked against the registers, the registers overwritten, xrstor, the registers checked. The registers
// take new values just before, so that nothing the host left behind at its last stop can pass for them.
static void save_and_restore(u8 *area, const char *what) {
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 4; j++)
            want[i][j] = want[i][j] * 3 + (u64)(i * 4 + j);
    clear(area, 832);
    ymm_load(want);
    xsave_to(area, 7);
    const u64 *upper = (const u64 *)(area + 576);
    for (int i = 0; i < 16; i++)
        if (upper[2 * i] != want[i][2] || upper[2 * i + 1] != want[i][3]) {
            say("FAIL the xsave image of an upper half, ");
            say(what);
            say("\n");
            failures++;
            break;
        }
    if ((*(const u64 *)(area + 512) & 7) != 7) {
        say("FAIL xstate_bv\n");
        failures++;
    }
    ymm_load(other);
    xrstor_from(area, 7);
    check(what);
}

void kmain(u64 ram) {
    (void)ram;
    avx_on();
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 4; j++) {
            want[i][j] = (u64)(i + 1) * 0x0123456789abcdefULL + (u64)(j + 1) * 0x1111111111111111ULL;
            other[i][j] = ~want[i][j] ^ 0x00ff00ff00ff00ffULL;
        }
    ymm_load(want);
    ymm_spin(30000000, flip);
    check("after the host's own round trips");

    // The host changes every upper half at its next stop: it has to have read the true values and its writes have to land.
    outl(0xF5, 1);
    for (u64 tries = 0; tries < 400000000; tries++) {
        ymm_store(got);
        if (got[0][3] != want[0][3])
            break;
    }
    for (int i = 0; i < 16; i++) {
        want[i][2] ^= (u64)(i + 1) * 0x0101010101010101ULL;
        want[i][3] = ~want[i][3];
    }
    check("after the host changed every upper half");

    save_and_restore(pages, "xsave and xrstor in one page");
    save_and_restore(pages + 4096 - 256, "xsave and xrstor across two pages");

    // An image whose header says AVX is in its initial state: the upper halves come back zero, the lower ones from the image.
    clear(pages, 832);
    xsave_to(pages, 7);
    *(u64 *)(pages + 512) &= ~4ULL;
    ymm_load(other);
    xrstor_from(pages, 7);
    for (int i = 0; i < 16; i++)
        want[i][2] = want[i][3] = 0;
    check("xrstor of AVX in its initial state");

    // A restore that does not ask for AVX leaves the upper halves alone.
    ymm_load(other);
    xrstor_from(pages, 3);
    for (int i = 0; i < 16; i++) {
        want[i][2] = other[i][2];
        want[i][3] = other[i][3];
    }
    check("xrstor without AVX");

    // A save that does not ask for AVX writes none of it.
    clear(pages + 8192, 832);
    xsave_to(pages + 8192, 3);
    for (u32 i = 576; i < 832; i++)
        if (pages[8192 + i]) {
            say("FAIL xsave without AVX wrote the AVX image\n");
            failures++;
            break;
        }
    check("xsave without AVX");

    say(failures ? "ymm state: FAILED\n" : "ymm state: every register kept\n");
    outl(0xF4, failures ? 1 : 0);
}
