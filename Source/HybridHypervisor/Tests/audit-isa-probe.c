// Offline ISA completeness & binary corpus auditor linked directly against HybridHypervisor's real decoder & translator.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/mman.h>
#include "engine_abi.h"
#include "translator.h"
#include "tr_internal.h"

#define RAM_BYTES (4ULL << 20)
#define CODE_ADDR 0x100000ULL // 1 MB (inside 2 MB identity page)

static uint8_t *g_priv;
static uint8_t *g_ram;
static uint64_t g_cr3 = 0x1000ULL;

static void init_translator(bool hybrid) {
    g_priv = mmap(NULL, PRIV_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    g_ram = mmap(NULL, RAM_BYTES, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (g_priv == MAP_FAILED || g_ram == MAP_FAILED) {
        perror("mmap");
        exit(2);
    }
    // Identity-map [0, 4 MB) via two 2 MB user+writable+executable pages.
    uint64_t *pml4 = (uint64_t *)(g_ram + 0x1000);
    uint64_t *pdpt = (uint64_t *)(g_ram + 0x2000);
    uint64_t *pd   = (uint64_t *)(g_ram + 0x3000);
    pml4[0] = 0x2000ULL | 7ULL;
    pdpt[0] = 0x3000ULL | 7ULL;
    pd[0]   = 0x000000ULL | 0x87ULL; // 2 MB page [0, 2 MB)
    pd[1]   = 0x200000ULL | 0x87ULL; // 2 MB page [2 MB, 4 MB)

    uint8_t *page_info = g_priv + OFF_PAGEINFO;
    for (uint64_t fr = 0; fr < (RAM_BYTES >> 12); fr++)
        page_info[fr] = PI_RAM | PI_CODE;

    EngineCtx *ctx = (EngineCtx *)(g_priv + OFF_CTX);
    ctx->cr0 = 0x80050033ULL;
    ctx->cr3 = g_cr3;
    ctx->cr4 = 0x406F8ULL; // PAE, OSFXSR, OSXMMEXCPT, FSGSBASE, OSXSAVE
    ctx->efer = 0xD01ULL;  // SCE, LME, LMA, NXE
    ctx->xcr0 = 7ULL;      // x87 + SSE + AVX
    ctx->ram_size = RAM_BYTES;
    ctx->vcpu_count = 1;
    ctx->hybrid = hybrid ? 1 : 0;

    TrConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.priv = g_priv;
    cfg.ram = g_ram;
    cfg.ram_size = RAM_BYTES;
    cfg.hybrid = hybrid;
    cfg.has_tzcnt_lzcnt = true;
    cfg.stub_lookup = PRIV_VA + OFF_STUBS;
    cfg.stub_ret_miss = PRIV_VA + OFF_STUBS + 0x80;
    cfg.stub_pushf = PRIV_VA + OFF_STUBS + 0x100;
    cfg.stub_sahf = PRIV_VA + OFF_STUBS + 0x180;
    tr_init(&cfg);
}

typedef enum {
    AUDIT_OK = 0,
    AUDIT_STOP = 1,
    AUDIT_UD = 2,
    AUDIT_ERROR = 3,
} AuditStatus;

static AuditStatus audit_one(const uint8_t *bytes, size_t len, int cpl, bool compat, bool has_avx,
                             const char **reason_out, uint8_t *decoded_len_out) {
    if (len == 0 || len > 15) {
        if (reason_out) *reason_out = "bad_len";
        return AUDIT_ERROR;
    }
    if (tr_needs_flush())
        tr_flush_parked(true);

    memset(g_ram + CODE_ADDR, 0x90, 32);
    memcpy(g_ram + CODE_ADDR, bytes, len);

    // Measure translated output of a single instruction (single=true never registers in hash/blocks forever).
    uint32_t *before = tr_cc;
    TrResult r = tr_translate(0, g_cr3, cpl, compat, has_avx, CODE_ADDR, true);
    if (!r.arm) {
        if (reason_out) *reason_out = r.unprotected ? "unprotected" : "fetch_fault";
        return AUDIT_ERROR;
    }
    uint64_t off = r.arm - PRIV_VA;
    uint32_t *p = (uint32_t *)(g_priv + off);
    uint32_t *end = tr_cc;
    if (end <= p) end = p + 64; // safety

    const uint32_t svc_stop_w = 0xD4000001u | (SVC_STOP << 5);
    const uint32_t svc_ud_w   = 0xD4000001u | (SVC_UD << 5);
    const uint32_t svc_done_w = 0xD4000001u | (SVC_SINGLE_DONE << 5);

    (void)before;
    for (uint32_t *q = p; q < end; q++) {
        uint32_t w = *q;
        if (w == svc_stop_w) {
            uint32_t idx = (q + 1 < end) ? q[1] : 0;
            if (reason_out) *reason_out = tr_stop_reason(idx);
            if (decoded_len_out) *decoded_len_out = (uint8_t)len;
            return AUDIT_STOP;
        }
        if (w == svc_ud_w && q == p) {
            if (reason_out) *reason_out = "#UD";
            if (decoded_len_out) *decoded_len_out = (uint8_t)len;
            return AUDIT_UD;
        }
        if (w == svc_done_w) {
            break;
        }
    }
    if (reason_out) *reason_out = "ok";
    if (decoded_len_out) *decoded_len_out = (uint8_t)len;
    return AUDIT_OK;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Batch stdin mode: each line "<tag>\t<hex_bytes>[\t<cpl>[\t<compat>[\t<avx>]]]"
// Outputs: "<tag>\tOK|STOP|UD|ERR\t<reason>"
int main(int argc, char **argv) {
    bool hybrid = true;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--non-hybrid")) hybrid = false;
    }
    init_translator(hybrid);

    char line[4096];
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n) continue;

        char *tab1 = strchr(line, '\t');
        if (!tab1) continue;
        *tab1++ = 0;
        const char *tag = line;

        char *hex = tab1;
        int cpl = 3;
        bool compat = false;
        bool has_avx = true;
        char *tab2 = strchr(hex, '\t');
        if (tab2) {
            *tab2++ = 0;
            cpl = atoi(tab2);
            char *tab3 = strchr(tab2, '\t');
            if (tab3) {
                *tab3++ = 0;
                compat = atoi(tab3) != 0;
                char *tab4 = strchr(tab3, '\t');
                if (tab4) {
                    *tab4++ = 0;
                    has_avx = atoi(tab4) != 0;
                }
            }
        }

        uint8_t bytes[16];
        size_t blen = 0;
        for (const char *s = hex; *s && blen < 15; ) {
            while (*s == ' ') s++;
            if (!s[0] || !s[1]) break;
            int hi = hex_val(s[0]), lo = hex_val(s[1]);
            if (hi < 0 || lo < 0) break;
            bytes[blen++] = (uint8_t)((hi << 4) | lo);
            s += 2;
        }

        const char *reason = "";
        AuditStatus st = audit_one(bytes, blen, cpl, compat, has_avx, &reason, NULL);
        const char *sname = st == AUDIT_OK ? "OK" : st == AUDIT_STOP ? "STOP" : st == AUDIT_UD ? "UD" : "ERR";
        printf("%s\t%s\t%s\n", tag, sname, reason);
    }
    return 0;
}
