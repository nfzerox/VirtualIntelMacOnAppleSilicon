// EL1 monitor. Runs inside the VM beside translated x86 code, which stays at EL0 in both x86 rings: guest kernel code never
// holds EL1, so a wild kernel store cannot reach this monitor's tables. Fast x86 paths (syscall, faults, iret, CR3, page-table
// writes) finish here; only translation misses, devices and unknown MSRs reach the host through mon_hvc.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "engine_abi.h"
#include "compat_segments.h"
#include "monitor-code-fault.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t i64;

register EngineCtx *c __asm__("x18");

void mon_hvc(void);
void mon_fp_save(void *);
void mon_fp_restore(void *);
void mon_ymm_save(void *);
void mon_ymm_restore(void *);
_Static_assert(YMM_PINNED == 8 && V_YMM_HI == 16, "update mon_ymm_save and mon_ymm_restore in Monitor/vectors.s");
void mon_enter_guest(void);
_Noreturn void mon_restart(void);

static inline void sysreg_isb(void) { __asm__ volatile("isb"); }
#define RSR(name) ({ u64 v_; __asm__ volatile("mrs %0, " #name : "=r"(v_)); v_; })
#define WSR(name, v) __asm__ volatile("msr " #name ", %0" : : "r"((u64)(v)))

void *memset(void *d, int v, unsigned long n) {
    u8 *p = d;
    u8 b = (u8)v;
    if (n >= 16 && !((u64)p & 7)) {
        u64 w = (u64)b * 0x0101010101010101ULL;
        u64 *p64 = (u64 *)p;
        while (n >= 32) {
            p64[0] = w;
            p64[1] = w;
            p64[2] = w;
            p64[3] = w;
            p64 += 4;
            n -= 32;
        }
        while (n >= 8) {
            *p64++ = w;
            n -= 8;
        }
        p = (u8 *)p64;
    }
    while (n--)
        *p++ = b;
    return d;
}
void *memcpy(void *d, const void *s, unsigned long n) {
    u8 *p = d;
    const u8 *q = s;
    if (n >= 16 && !(((u64)p | (u64)q) & 7)) {
        u64 *p64 = (u64 *)p;
        const u64 *q64 = (const u64 *)q;
        while (n >= 32) {
            u64 v0 = q64[0], v1 = q64[1], v2 = q64[2], v3 = q64[3];
            p64[0] = v0;
            p64[1] = v1;
            p64[2] = v2;
            p64[3] = v3;
            p64 += 4;
            q64 += 4;
            n -= 32;
        }
        while (n >= 8) {
            *p64++ = *q64++;
            n -= 8;
        }
        p = (u8 *)p64;
        q = (const u8 *)q64;
    }
    while (n--)
        *p++ = *q++;
    return d;
}
static inline void pool_zero_page(u64 *p) {
    u64 dczid = RSR(dczid_el0);
    if (!(dczid & 0x10ULL) && (dczid & 0xfULL) == 4ULL) {
        // 64-byte DC ZVA line (Apple Silicon): zeroes recycled shadow pages
        // without DRAM Read-For-Ownership traffic while holding mon_lock.
        u8 *b = (u8 *)p;
        for (u32 off = 0; off < 4096; off += 256) {
            __asm__ volatile(
                "dc zva, %0\n"
                "dc zva, %1\n"
                "dc zva, %2\n"
                "dc zva, %3\n"
                : : "r"(b + off), "r"(b + off + 64), "r"(b + off + 128), "r"(b + off + 192)
                : "memory");
        }
        return;
    }
    for (u32 i = 0; i < 512; i += 8) {
        p[i + 0] = 0;
        p[i + 1] = 0;
        p[i + 2] = 0;
        p[i + 3] = 0;
        p[i + 4] = 0;
        p[i + 5] = 0;
        p[i + 6] = 0;
        p[i + 7] = 0;
    }
}

// ---- One vCPU's own state ----
// x18 picks the vCPU. EngineCtx is reachable from EL0, so what the monitor keeps for itself sits at a fixed distance from it, in EL1 memory, with the stack at the
// slot's top. The defines keep the old names: this state was statics, and a static in this file is now shared by every vCPU, so it must either move here or be locked.
typedef struct {
    bool mon_resync, walk_any_tables, evicting, batch_tlbi, batch_tlbi_va, batch_tlbi_va_dirty, batch_inv, event_delivered, code_cache_reset;
    u32 zap_why, deliver_depth;
    u64 pt_step_slot, *pt_step_pte, pt_step_va;
    u64 note_wait_cr3, note_wait_status;
    u64 rs_saved[MAX_VIEWS]; // where this vCPU's return stack stood when it left each view. 0: not been there yet
    u32 lock_depth, rs_epoch;
    u64 smc_held; // frame + 1: this vCPU's one-off store to a code frame hasn't run yet, so nobody may protect that frame again
    u64 shadow_step_rip;
    bool shadow_stepping; // stepping an x86 instruction in the interrupt shadow, not just its first ARM word
    bool tracked_new; // a fill just started protecting a guest table, so what it read of that table may predate the protection
#define KPIN_N 4
#define UPIN_N 8
    u32 kpin[KPIN_N]; // pinned kernel views (idx + 1); only mutated under mon_lock so view_evict/view_pinned read race-free
    u32 upin[UPIN_N]; // pinned user views (idx + 1); lock-free hit scans avoid mon_lock on hot context switches
    u32 kpin_age[KPIN_N];
    u32 upin_age[UPIN_N];
    u32 pin_clock;
    u32 pending_drops[8]; // evicted views whose HC_VIEW_DROP runs after mon_unlock()
    u32 pending_drop_count;
    u32 pending_forgets[8]; // views whose HC_VIEW_FORGET runs after mon_unlock()
    u32 pending_forget_count;
    u32 xfl;
    u32 lock_site;
    u64 lock_from;
    u64 code_retry_pc;
    u32 code_retry_count;
    u32 rs_gen_seen[MAX_VIEWS];
    u64 lstar_rip, lstar_arm, lstar_cr3;
    u32 lstar_view, last_shared_view, last_shared_gen, last_kern_view, last_kern_gen;
    u64 sysenter_rip, sysenter_arm, sysenter_cr3;
    u32 sysenter_view;
    u64 gdt_base_va, gdt_page_gpa, gdt_cr3;
    u32 gdt_pt_seq, last_x_view, last_x_pt_seq, last_x_evict_seq;
    u64 idt_base_va, idt_page_gpa, idt_cr3;
    u32 idt_pt_seq, tss_pt_seq;
    u64 tss_base_va, tss_page_gpa, tss_cr3;
    u64 pf_rip, pf_arm, pf_cr3;
    u32 pf_view, pf_rgen, irq_view, irq_rgen;
    u64 irq_rip, irq_arm, irq_cr3;
    u64 last_x_va, last_x_gpa;
    u8 fx_area[832] __attribute__((aligned(16))); // fxsave/xsave save formats, one at a time
    // CPUID answers the host gave since this vCPU last called it for anything else: see SVC_CPUID. stamp is cpuid_stamp + 1 when it was taken.
    struct {
        u64 stamp;
        u32 leaf, sub, r[4];
    } cpuid_seen[8];
    u64 cpuid_stamp, cpuid_cr4, cpuid_xcr0;
    // Directory entries this vCPU cleared in its own address space from a 32-bit kernel, kept for it as a TLB keeps them
    // until its next CR0, CR3 or CR4 write or INVLPG: see pt_retain_begin. pt_old is the slot's value before the store being applied.
    u64 pt_old, retain_cr3, retain_slot[4], retain_val[4];
    bool pt_old_valid;
    u32 retain_n;
} MonCpu;
_Static_assert(sizeof(MonCpu) <= CTX_SLOT / 2, "the rest of the slot is the stack");
_Static_assert(sizeof(EngineCtx) <= CTX_SLOT, "EngineCtx outgrew its slot");
_Static_assert(OFF_MON_CPU + MAX_VCPUS * CTX_SLOT <= OFF_PT, "per-vCPU slots run past their region");
_Static_assert(OFF_CTX + MAX_VCPUS * CTX_SLOT <= OFF_CTX_END, "contexts run past their region");
_Static_assert(OFF_RSTACKS + MAX_VCPUS * MAX_VIEWS * RSTACK_SLOT <= PRIV_SIZE, "return stacks run past private memory");
_Static_assert(OFF_SHADOW_POOL + SHADOW_POOL_BYTES <= OFF_HASH, "shadow pool overlaps view hash tables");
_Static_assert(OFF_PCMAP + PCMAP_BYTES <= OFF_BLOCKS2, "Part 0 pcmap overlaps Part 1 blocks");
_Static_assert(OFF_PCMAP2 + PCMAP_BYTES_1 <= OFF_SHADOW_META, "code cache tables overlap shadow_meta");
_Static_assert(OFF_PAGEINFO + (MAX_RAM_BYTES >> 12) <= OFF_SHARED_HASH, "page_info overlaps shared_hash");
#define me ((MonCpu *)((u64)c + (OFF_MON_CPU - OFF_CTX)))
#define c0 ((EngineCtx *)(PRIV_VA + OFF_CTX)) // what the host publishes once for the VM lives in the first context
#define cpu_index() ((u32)(((u64)c - (PRIV_VA + OFF_CTX)) / CTX_SLOT))
#define mon_resync (me->mon_resync)
#define walk_any_tables (me->walk_any_tables)
#define evicting (me->evicting)
#define event_delivered (me->event_delivered)
#define code_cache_reset (me->code_cache_reset)
#define zap_why (me->zap_why)
#define deliver_depth (me->deliver_depth)
#define pt_step_slot (me->pt_step_slot)
#define pt_step_pte (me->pt_step_pte)
#define pt_step_va (me->pt_step_va)
#define note_wait_cr3 (me->note_wait_cr3)
#define note_wait_status (me->note_wait_status)
#define xfl (me->xfl)

// ---- Shared state ----
// One lock over views, the shadow pool, rmap, mirrors and page_info, with no cost beyond a load at one vCPU.
// Nested takers just count, and `stop` lets go, since it abandons the stack that took it.
// FIFO admission bounds reacquisition starvation: a busy vCPU must not keep
// overtaking the compositor's vCPU during cold translation/page-table bursts.
// At most MAX_VCPUS tickets are outstanding, so equality remains valid across
// u32 wrap. Reentrance and abandoned-stack release consume only the outer ticket.
static u32 mon_next_ticket __attribute__((aligned(128)));
static u32 mon_serving_ticket __attribute__((aligned(128)));
static inline void hostcall(u64 code);
static void inv_batch_flush(void);
static void flush_pending_view_forgets(void);
static void flush_pending_view_drops(void);
#define smp (c0->vcpu_count > 1)
static inline void mon_lock(void) {
    if (!smp || me->lock_depth++)
        return;
    u64 waiting_from = 0, last_yield = 0;
    u32 ticket = __atomic_fetch_add(&mon_next_ticket, 1, __ATOMIC_RELAXED);
    for (u32 spins = 1;; spins++) {
        u32 serving = __atomic_load_n(&mon_serving_ticket, __ATOMIC_ACQUIRE);
        if (serving == ticket) {
            if (waiting_from)
                __atomic_fetch_add(&c0->stat_mon_wait, RSR(cntvct_el0) - waiting_from, __ATOMIC_RELAXED); // all vCPUs' time, for the tally
            me->lock_from = RSR(cntvct_el0);
            me->lock_site = 0;
            return;
        }
        if (!waiting_from)
            waiting_from = last_yield = RSR(cntvct_el0);
        __asm__ volatile("isb");
        if (!(spins & 0xFF)) {
            u64 now = RSR(cntvct_el0);
            // Break ticket-lock convoy: wait >= 500 us (12000 ticks) before HC_YIELD,
            // and keep the next-in-line waiter awake for 1 ms (24000 ticks) so it grabs
            // the lock immediately on release instead of sleeping 60 us in sched_yield().
            u32 dist = ticket - serving;
            u64 thresh = (dist == 1 && (now - waiting_from) < 24000) ? 24000 : 12000;
            if (now - last_yield >= thresh) {
                last_yield = now;
                hostcall(HC_YIELD);
            }
        }
    }
}
static inline void mon_unlock(void) {
    if (smp && me->lock_depth && !--me->lock_depth) {
        __atomic_fetch_add(&c0->stat_mon_hold[me->lock_site], RSR(cntvct_el0) - me->lock_from, __ATOMIC_RELAXED);
        __atomic_fetch_add(&mon_serving_ticket, 1, __ATOMIC_RELEASE);
        if (c->inv_count)
            inv_batch_flush();
        if (me->pending_forget_count)
            flush_pending_view_forgets();
        if (me->pending_drop_count)
            flush_pending_view_drops();
    }
}
// The shadow pool and its lists go wrong silently without the lock, and show up much later as a loop that nothing can report.
#define LOCK_REQUIRED() \
    do { \
        if (smp && !me->lock_depth) \
            stop(STOP_MONITOR_FAULT, 0, 0x10cc, 0, c->elr); \
    } while (0)
static inline void mon_unlock_all(void) {
    if (smp && me->lock_depth) {
        me->lock_depth = 0;
        __atomic_fetch_add(&mon_serving_ticket, 1, __ATOMIC_RELEASE);
        if (c->inv_count)
            inv_batch_flush();
        if (me->pending_forget_count)
            flush_pending_view_forgets();
        if (me->pending_drop_count)
            flush_pending_view_drops();
    }
}
// Bumped when blocks die, so that every other vCPU drops its return stacks at its next way out of the monitor, which any x86 serialising event or interrupt passes through.
static u32 rs_epoch_shared;
// Monotonic sequence bumped under mon_lock on every page-table mutation or view/shadow drop so handle_data_abort can reuse its unlocked x86_walk safely.
static u64 pt_write_seq;

// ---- Host calls ----
_Noreturn static void stop(u64 reason, u64 rip, u64 a, u64 b, u64 d);

static inline void hostcall(u64 code) {
    if (code != HC_CPUID)
        me->cpuid_stamp++; // the host may change, in any other call, the state it answers CPUID from
    register u64 x0 __asm__("x0") = code;
    __asm__ volatile("hvc #1" : : "r"(x0) : "memory");
}

static u64 priv_ipa = PRIV_IPA;
// ---- Layout ----
#define PRIV(off) ((void *)(PRIV_VA + (off)))
#define RAM(gpa) ((void *)(RAM_ALIAS_VA + (gpa)))
#define IPA_TO_VA(ipa) (PRIV_VA + ((ipa) - priv_ipa))
#define VA_TO_IPA(va) (priv_ipa + ((va) - PRIV_VA))
#define SPSR_NZCV_C (1ULL << 29)
#define SPSR_SS (1ULL << 21)

#define PTE_VALID 3ULL
#define PTE_AF (1ULL << 10)
#define PTE_SH (3ULL << 8)
#define PTE_NG (1ULL << 11)
#define PTE_UXN (1ULL << 54)
#define PTE_PXN (1ULL << 53)
#define AP_RW (1ULL << 6) // EL0 and EL1 read/write
#define AP_RO (3ULL << 6) // EL0 and EL1 read only
#define PTE_X_MARK (1ULL << 55) // software: code was translated from this page in this view. Valid in invalid entries too.
#define PTE_ADDR 0x0000FFFFFFFFF000ULL

#define X_P 1ULL
#define X_RW 2ULL
#define X_US 4ULL
#define X_A 0x20ULL
#define X_D 0x40ULL
#define X_PS 0x80ULL
#define X_NX (1ULL << 63)
#define X_ADDR 0x000FFFFFFFFFF000ULL

#define RFLAGS_FIXED 2ULL
#define RF_CF 1ULL
#define RF_PF 4ULL
#define RF_AF 0x10ULL
#define RF_ZF 0x40ULL
#define RF_SF 0x80ULL
#define RF_TF 0x100ULL
#define RF_IF 0x200ULL
#define RF_DF 0x400ULL
#define RF_OF 0x800ULL
#define RF_IOPL 0x3000ULL
#define RF_NT 0x4000ULL
#define RF_RF 0x10000ULL
#define RF_VM 0x20000ULL
#define RF_AC 0x40000ULL
#define RF_ARITH (RF_CF | RF_PF | RF_AF | RF_ZF | RF_SF | RF_OF)

// ---- Views: an x86 address space seen from one privilege level ----
typedef struct {
    u64 cr3; // masked: table address
    u32 cpl, valid; // cpl: 4 added in compatibility mode, whose code at any rip decodes differently
    u32 sees_shared, pin_count; // sees_shared: lookup table may hold shared blocks; pin_count: vCPUs pinning this view (under mon_lock)
    u64 root0, root1; // VA of shadow roots
    u64 ttbr0, ttbr1;
    u64 hash_va;
    u64 last_used;
    u32 keeper, shared_slot_mask;
    u32 shared_slot_key[32]; // active 1 GB shared user directory domain keys for EL0 _stub_lookup_shared
    u32 kern_pml4_count;
    u32 kern_pml4_idx[4];
    u32 kern_pml4_key[4]; // active CPL0 kernel PML4 domain keys for EL0 _stub_lookup_shared
    u32 shared_slot_gen, kern_pml4_gen, rs_gen, shared_pt_epoch;
    u64 asid_id; // 8-bit-ASID hosts: generation | ASID, 0 before the first switch in (asid_switch)
} View;
static View views[MAX_VIEWS];
static u32 view_count;
static u32 shadow_evict_seq;
static u32 shared_pt_epoch_seq;
// Each view has a return stack per vCPU: two vCPUs can run one address space at once.
static inline u64 view_rs_top(u32 idx) { return PRIV_VA + engine_off_rstacks(cpu_index()) + (u64)(idx + 1) * RSTACK_SLOT - 16; }

// ---- Shadow page pool ----
typedef struct {
    u64 guest_table; // GPA of the guest table this mirrors; ~0 for a fracture of a large page
    u64 va_base;
    u32 view;
    u32 level; // 3 root .. 0 leaf table
    u32 next_mirror; // pool index + 1: next shadow table mirroring the same guest frame
    u32 prev_mirror; // pool index + 1: previous shadow table mirroring the same guest frame (0 if head)
    u32 writes; // guest writes since the last walk through this table
    u16 rw_count; // live rmap entries in this leaf table (fits in alignment padding before parent)
    u16 xmark_count; // live PTE_X_MARK entries in this leaf table
    u64 *parent; // the shadow entry pointing here; null for roots
} ShadowDesc;

#define POOL_PAGES (SHADOW_POOL_BYTES / 4096)
#define POOL_VA (PRIV_VA + OFF_SHADOW_POOL)
_Static_assert(OFF_PCMAP2 + PCMAP_BYTES_1 <= OFF_SHADOW_META, "shadow_meta overlaps code cache tables");
_Static_assert(OFF_SHADOW_POOL + SHADOW_POOL_BYTES <= PRIV_SIZE, "shadow pool runs past private memory");
static ShadowDesc *const desc = (ShadowDesc *)PRIV(OFF_SHADOW_META);
#define MIRROR_HEAD_OFF OFF_MIRROR_HEAD // u32 per guest frame (up to 512 GB RAM)
#define RMAP_HEAD_OFF OFF_RMAP_HEAD // u32 per guest frame (up to 512 GB RAM)
#define RMAP_NODES_OFF (OFF_SHADOW_META + (32ULL << 20))
typedef struct {
    u32 pte; // pool byte offset / 8
    u32 prev;
    u32 next;
} RmapNode;
#define RMAP_NODES ((224ULL << 20) / sizeof(RmapNode))
_Static_assert(POOL_PAGES * sizeof(ShadowDesc) <= (32ULL << 20), "shadow descriptors overlap rmap_nodes");
_Static_assert(RMAP_NODES_OFF + RMAP_NODES * sizeof(RmapNode) <= OFF_PTE_RMAP, "rmap_nodes overlaps pte_rmap");
_Static_assert(OFF_PTE_RMAP + (SHADOW_POOL_BYTES / 8) * sizeof(u32) <= OFF_SHADOW_POOL, "pte_rmap overlaps shadow pool");
_Static_assert(MIRROR_HEAD_OFF + (MAX_RAM_BYTES >> 12) * sizeof(u32) <= RMAP_HEAD_OFF, "mirror_head overlaps rmap_head");
_Static_assert(RMAP_HEAD_OFF + (MAX_RAM_BYTES >> 12) * sizeof(u32) <= OFF_PAGEINFO, "rmap_head overlaps page_info");
static u32 *const mirror_head = (u32 *)PRIV(MIRROR_HEAD_OFF);
static u32 *const rmap_head = (u32 *)PRIV(RMAP_HEAD_OFF);
static RmapNode *const rmap_nodes = (RmapNode *)PRIV(RMAP_NODES_OFF);
static u32 *const pte_rmap = (u32 *)PRIV(OFF_PTE_RMAP);
static u8 *const page_info = (u8 *)PRIV(OFF_PAGEINFO);
static u32 pool_next, pool_free_head, pool_free_count, rmap_next = 1, rmap_free;
static u64 hole_entry_priv, hole_entry_ram; // root-level descriptors for the private slots

static inline u64 *pool_page(u32 idx) { return (u64 *)(POOL_VA + (u64)idx * 4096); }
static inline u32 pool_index(const void *p) { return (u32)(((u64)p - POOL_VA) >> 12); }
// ram_size is the top of RAM: below it there can be holes, which belong to devices.
static inline bool is_ram(u64 gpa) { return gpa < c->ram_size && (page_info[gpa >> 12] & PI_RAM); }
static inline bool is_direct(u64 gpa) { return gpa < c->ram_size && (page_info[gpa >> 12] & PI_DIRECT); }


static u32 pool_alloc(u32 view, u32 level, u64 guest_table, u64 va_base) {
    LOCK_REQUIRED();
    u32 idx;
    if (pool_free_head) {
        idx = pool_free_head - 1;
        pool_free_head = *(u32 *)pool_page(idx);
        pool_free_count--;
    } else if (pool_next < (c->pool_limit ? c->pool_limit : POOL_PAGES)) {
        idx = pool_next++;
    } else {
        stop(STOP_SHADOW_FULL, 0, 1, pool_next, 0); // pool_reclaim runs first on every path that allocates
    }
    pool_zero_page(pool_page(idx));
    ShadowDesc *d = &desc[idx];
    d->guest_table = guest_table;
    d->va_base = va_base;
    d->view = view;
    d->level = level;
    d->next_mirror = 0;
    d->prev_mirror = 0;
    d->writes = 0;
    d->rw_count = 0;
    d->xmark_count = 0;
    d->parent = 0;
    if (guest_table != ~0ULL && guest_table < c->ram_size) {
        u32 fr = (u32)(guest_table >> 12);
        u32 old_head = mirror_head[fr];
        d->next_mirror = old_head;
        if (old_head)
            desc[old_head - 1].prev_mirror = idx + 1;
        mirror_head[fr] = idx + 1;
    }
    return idx;
}

// ---- TLB ----
// The owner of the shadow tables below kernel views' root1, which those views share (see kshared): never a live view, so
// view_find_locked stops one short. Its entries can sit in any view's ASID, so an operation naming it covers them all.
#define KV (MAX_VIEWS - 1)
#define ASID_ALL 0xFFFFu
// The shared kernel tables, by guest PDPT: see kshared_table.
#define KSHARED_MAX 64
static struct { u64 guest_table; u32 idx; } kshared[KSHARED_MAX];
static u32 kshared_count;
static bool kshare_on = true;
static inline void tlbi_issue(u64 op) { // no barriers
    if ((op >> 48) == ASID_ALL)
        __asm__ volatile("tlbi vaae1is, %0" : : "r"(op & 0xFFFFFFFFFFFULL) : "memory");
    else
        __asm__ volatile("tlbi vae1is, %0" : : "r"(op) : "memory");
}
static inline void tlbi_va(u32 asid, u64 va) {
    u64 op = (u64)asid << 48 | ((va >> 12) & 0xFFFFFFFFFFFULL);
    __asm__ volatile("dsb ishst" : : : "memory");
    tlbi_issue(op);
    __asm__ volatile("dsb ish\n isb" : : : "memory");
}
static inline void tlbi_asid_all(u32 asid) {
    if (asid == ASID_ALL)
        __asm__ volatile("dsb ishst\n tlbi vmalle1is\n dsb ish\n isb" : : : "memory");
    else
        __asm__ volatile("dsb ishst\n tlbi aside1is, %0\n dsb ish\n isb" : : "r"((u64)asid << 48) : "memory");
}
// Local-only TLB invalidate for permission upgrades (AP_RO -> AP_RW): remote cores with stale AP_RO fault harmlessly.
static inline void tlbi_va_local(u32 asid, u64 va) {
    u64 op = (u64)asid << 48 | ((va >> 12) & 0xFFFFFFFFFFFULL);
    __asm__ volatile("dsb ishst\n tlbi vae1, %0\n dsb nsh\n isb" : : "r"(op));
}
static inline void tlbi_all(void) { __asm__ volatile("dsb ishst\n tlbi vmalle1is\n dsb ish\n isb"); }
// ASIDs. With 16-bit ASIDs (M4) view idx has ASID idx + 1 for good. A host whose ID_AA64MMFR0_EL1.ASIDBits is 0 (M1..M3)
// keeps only ASID[7:0]: fixed per-slot ASIDs would make views 256 apart share TLB entries across x86 address spaces, and
// capping the views at 255 thrashes them on a guest with hundreds of processes (Sequoia). So there a view takes an ASID
// when it is switched in, tagged with a generation; when the 255 run out the generation moves on, the ASID each vCPU is
// running keeps its view, and one broadcast flush clears every other. Linux's arm64 allocator, with mon_lock as its lock.
#define ASID8_MASK 0xFFULL
#define ASID_GEN_ONE 0x100ULL
static bool asid8;
static u64 asid_gen = ASID_GEN_ONE; // written under mon_lock, read without it
static u64 asid_active[MAX_VCPUS]; // per vCPU, the ASID its TTBR0 holds; zeroed by a rollover
static u64 asid_reserved[MAX_VCPUS]; // per vCPU, the ASID it was running at the last rollover
static u64 asid_map[4]; // ASIDs given out this generation; ASID 0 is never one
static u32 asid_next = 1;
// The ASID a TLBI for view v should name. Stale-generation ASIDs are harmless here: a view that lost its ASID at a rollover
// had its entries flushed then and makes none until it is switched in again, and naming another view's ASID only costs a refill.
static inline u32 view_asid(u32 v) {
    return asid8 ? (u32)(__atomic_load_n(&views[v].asid_id, __ATOMIC_RELAXED) & ASID8_MASK) : v + 1;
}
// The ASID for invalidating an entry of a table that view owns: every ASID for the shared kernel tables.
static inline u32 view_tlbi_asid(u32 v) { return v == KV ? ASID_ALL : view_asid(v); }

// ---- x86 page walk ----
typedef struct {
    bool ok;
    u32 fault_err; // x86 page-fault error code when !ok
    u64 gpa; // of the addressed byte
    u64 *leaf; // alias pointer to the leaf entry
    u64 *chain[4]; // alias pointers to the entries used, chain[3] is the PML4E
    u64 read[4]; // what each held
    int leaf_level;
    bool user, write, nx; // effective permissions
    bool dirty;
    bool all_tracked; // true iff every guest PT frame traversed already had PI_PT set
    u8 retained; // levels whose entry came from this vCPU's retained entries, not from memory
} Walk;

static inline bool canonical(u64 va) { return (u64)((i64)(va << 16) >> 16) == va; }

// Permission logic mirrors the SDM for CR0.WP=1 (enforced at CR0 writes) without SMAP (not advertised, stopped at CR4 writes).
// access: bit 1 write, bit 2 user, bit 4 fetch.
static void track_root(View *v, u64 va, const Walk *w);
// walk_any_tables: the tables may be a dead process's, freed and poisoned: a slot pointing outside RAM just ends the walk

static Walk x86_walk(u64 cr3, u64 va, u32 access, bool set_ad) {
    Walk w = {0};
    w.user = true;
    w.write = true;
    w.all_tracked = true;
    w.fault_err = access & (2 | 4 | 16);
    if (!canonical(va)) {
        w.fault_err = ~0u; // #GP, not #PF
        return w;
    }
    u64 table = cr3 & X_ADDR;
    bool nxe = c->efer & (1ULL << 11);
    for (int level = 3; level >= 0; level--) {
        if (!is_ram(table)) {
            if (walk_any_tables)
                return w;
            stop(STOP_UNSUPPORTED, 0, 1, table, va); // x86 page table outside RAM
        }
        if (!(page_info[table >> 12] & PI_PT))
            w.all_tracked = false;
        u64 *ep = (u64 *)RAM(table + ((va >> (12 + 9 * level)) & 0x1ff) * 8);
        u64 e = *ep;
        if (!(e & X_P) && me->retain_n && (cr3 & X_ADDR) == me->retain_cr3) {
            u64 slot = table + ((va >> (12 + 9 * level)) & 0x1ff) * 8;
            for (u32 k = 0; k < me->retain_n; k++)
                if (me->retain_slot[k] == slot) {
                    e = me->retain_val[k];
                    w.retained |= 1u << level;
                    break;
                }
        }
        w.chain[level] = ep;
        w.read[level] = e;
        if (!(e & X_P))
            return w;
        w.user = w.user && (e & X_US);
        w.write = w.write && (e & X_RW);
        if (nxe && (e & X_NX))
            w.nx = true;
        if (level == 0 || (level < 3 && (e & X_PS))) {
            u64 size = 1ULL << (12 + 9 * level);
            u64 base = level ? (e & X_ADDR & ~(size - 1) & ~(1ULL << 12)) : (e & X_ADDR);
            w.gpa = base | (va & (size - 1));
            w.leaf = ep;
            w.leaf_level = level;
            w.dirty = e & X_D;
            w.fault_err |= 1; // present from here on
            if ((access & 4) && !w.user)
                return w;
            if ((access & 2) && !w.write && ((access & 4) || (c->cr0 & (1ULL << 16))))
                return w;
            if ((access & 16) && w.nx)
                return w;
            if ((access & 16) && !(access & 4) && w.user && (c->cr4 & (1ULL << 20)))
                return w; // SMEP
            if (set_ad) {
                for (int l = 3; l >= level; l--) {
                    if (w.retained & (1u << l))
                        continue; // memory no longer holds it: a TLB sets no bits in a table it only remembers
                    u64 want = w.read[l] | X_A | (l == level && (access & 2) ? X_D : 0);
                    if (want != w.read[l]) {
                        if (!__atomic_compare_exchange_n(w.chain[l], &w.read[l], want, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                            return x86_walk(cr3, va, access, set_ad);
                        w.read[l] = want;
                    }
                }
                w.dirty = w.dirty || (access & 2);
            }
            w.ok = true;
            return w;
        }
        table = e & X_ADDR;
    }
    return w;
}

// Guest memory through the walker, for frames and descriptor tables. Returns false on a fault.
static bool guest_read(u64 va, void *out, u32 n, u32 access) {
    u8 *o = out;
    while (n) {
        Walk w = x86_walk(c->cr3, va, access, true);
        if (!w.ok || !is_ram(w.gpa))
            return false;
        u32 chunk = 4096 - (u32)(va & 0xfff);
        if (chunk > n)
            chunk = n;
        memcpy(o, RAM(w.gpa), chunk);
        o += chunk;
        va += chunk;
        n -= chunk;
    }
    return true;
}
static bool guest_write(u64 va, const void *in, u32 n, u32 access) {
    const u8 *o = in;
    while (n) {
        Walk w = x86_walk(c->cr3, va, access | 2, true);
        if (!w.ok || !is_ram(w.gpa))
            return false;
        u32 chunk = 4096 - (u32)(va & 0xfff);
        if (chunk > n)
            chunk = n;
        memcpy(RAM(w.gpa), o, chunk);
        o += chunk;
        va += chunk;
        n -= chunk;
    }
    return true;
}

// ---- rmap: who maps this frame writable ----
static inline void rmap_add_desc(u64 gpa, u64 *pte, ShadowDesc *d) {
    LOCK_REQUIRED();
    u32 node;
    if (rmap_free) {
        node = rmap_free;
        rmap_free = rmap_nodes[node].next;
    } else {
        if (rmap_next >= RMAP_NODES)
            stop(STOP_SHADOW_FULL, 0, 2, 0, 0);
        node = rmap_next++;
    }
    u32 slot_idx = (u32)(((u64)pte - POOL_VA) >> 3);
    u32 fr = (u32)(gpa >> 12);
    u32 old_head = rmap_head[fr];
    rmap_nodes[node].pte = slot_idx;
    rmap_nodes[node].prev = 0;
    rmap_nodes[node].next = old_head;
    if (old_head)
        rmap_nodes[old_head].prev = node;
    rmap_head[fr] = node;
    pte_rmap[slot_idx] = node;
    d->rw_count++;
}
static void rmap_add(u64 gpa, u64 *pte) {
    rmap_add_desc(gpa, pte, &desc[pool_index(pte)]);
}
static void rmap_remove(u64 gpa, u64 *pte) {
    u32 slot_idx = (u32)(((u64)pte - POOL_VA) >> 3);
    u32 node = pte_rmap[slot_idx];
    if (!node)
        return;
    pte_rmap[slot_idx] = 0;
    desc[pool_index(pte)].rw_count--;
    u32 fr = (u32)(gpa >> 12);
    RmapNode *n = &rmap_nodes[node];
    if (n->prev)
        rmap_nodes[n->prev].next = n->next;
    else
        rmap_head[fr] = n->next;
    if (n->next)
        rmap_nodes[n->next].prev = n->prev;
    n->next = rmap_free;
    rmap_free = node;
}

static inline u64 *rmap_pte(u32 v) { return (u64 *)(POOL_VA + (u64)v * 8); }
static u64 pte_va(const u64 *pte, const ShadowDesc *d) {
    u64 idx = ((u64)pte & 0xfff) >> 3;
    u64 va = d->va_base + (idx << (12 + 9 * d->level));
    return va;
}

// Clears writability of every shadow mapping of this frame.
static void write_protect_frame(u64 gpa) {
    u32 fr = (u32)(gpa >> 12);
    u32 it = rmap_head[fr];
    rmap_head[fr] = 0;
    u64 tlbi_ops[64];
    u32 tlbi_n = 0;
    while (it) {
        RmapNode *n = &rmap_nodes[it];
        u32 slot_idx = n->pte;
        pte_rmap[slot_idx] = 0;
        u64 *pte = rmap_pte(slot_idx);
        u32 next = n->next;
        n->next = rmap_free;
        rmap_free = it;
        ShadowDesc *d = &desc[pool_index(pte)];
        d->rw_count--;
        u64 e = *pte;
        if ((e & 1) && (e & AP_RO) == AP_RW) {
            *pte = (e & ~AP_RW) | AP_RO;
            u64 va = pte_va(pte, d);
            tlbi_ops[tlbi_n++] = (u64)view_tlbi_asid(d->view) << 48 | ((va >> 12) & 0xFFFFFFFFFFFULL);
            if (tlbi_n == 64) {
                __asm__ volatile("dsb ishst" : : : "memory");
                for (u32 k = 0; k < tlbi_n; k++)
                    tlbi_issue(tlbi_ops[k]);
                __asm__ volatile("dsb ish\n isb" : : : "memory");
                tlbi_n = 0;
            }
        }
        it = next;
    }
    if (tlbi_n) {
        __asm__ volatile("dsb ishst" : : : "memory");
        for (u32 k = 0; k < tlbi_n; k++)
            tlbi_issue(tlbi_ops[k]);
        __asm__ volatile("dsb ish\n isb" : : : "memory");
    }
}

// ---- Boundary lookup: ARM pc to x86 rip ----
static inline u64 capture_code_word(u64 pc) {
    u64 w = engine_capture_code_fault(pc, PRIV_VA + OFF_CC, PRIV_VA + OFF_CC + CC_SIZE, CC_SIZE);
    return w ? w : engine_capture_code_fault(pc, PRIV_VA + OFF_CC2, PRIV_VA + OFF_CC2, CC_SIZE);
}

static BlockEntry *find_block(u64 pc) {
    u64 cc = PRIV_VA + OFF_CC;
    if ((pc < cc || pc >= cc + CC0_SIZE) && (pc < PRIV_VA + OFF_CC2 || pc >= PRIV_VA + OFF_CC2 + CC_SIZE))
        return 0;
    if ((pc >= PRIV_VA + OFF_STUBS && pc < PRIV_VA + OFF_STUBS + STUBS_BYTES) ||
        (pc >= PRIV_VA + OFF_STUBS_0B && pc < PRIV_VA + OFF_STUBS_0B + STUBS_BYTES) ||
        (pc >= PRIV_VA + OFF_STUBS2 && pc < PRIV_VA + OFF_STUBS2 + STUBS_BYTES))
        return 0;
    u32 word = (u32)((pc - cc) >> 2);
    BlockEntry *t = (BlockEntry *)PRIV(OFF_BLOCKS);
    bool private_part = word >= CC_PART2_WORD; // two tables, each sorted
    u64 first = private_part ? (OFF_BLOCKS2 - OFF_BLOCKS) / sizeof(BlockEntry) : 0, lo = first, hi = first + (private_part ? c0->block_count_private : c0->block_count);
    while (lo < hi) {
        u64 mid = (lo + hi) / 2;
        if (t[mid].arm_off <= word)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == first)
        return 0;
    BlockEntry *b = &t[lo - 1];
    return word < b->arm_off + b->arm_words ? b : 0;
}

// x86 rip of the instruction containing pc. exact is set when pc is its first word.
static inline u64 stubs_of(u64 pc) {
    if (pc >= PRIV_VA + OFF_CC2)
        return PRIV_VA + OFF_STUBS2;
    return PRIV_VA + (pc >= PRIV_VA + OFF_CC + CC_SIZE ? OFF_STUBS_0B : OFF_STUBS);
} // of the copy in pc's bank
static inline bool in_rep_stub(u64 pc) {
    u64 s = stubs_of(pc);
    return pc >= s + STUB_OFF_REP_MOVS && pc < s + STUB_OFF_REP_PAGE_END;
}
static bool rep_page_site(u64 pc, bool *movs) {
    u64 s = stubs_of(pc);
    if (pc == s + STUB_OFF_REP_PAGE_MOVS_HEAD) {
        *movs = true;
        return true;
    }
    if (pc == s + STUB_OFF_REP_PAGE_STOS_HEAD) {
        *movs = false;
        return true;
    }
    return false;
}

static u64 rip_of_pc(u64 pc, bool *exact, bool *found) {
    if (in_rep_stub(pc)) { // inside a rep instruction, called from its block; the loop heads are boundaries
        bool e;
        u64 s = stubs_of(pc), rip = rip_of_pc(c->x[R_LR] - 4, &e, found);
        *exact = pc == s + STUB_OFF_REP_MOVS_HEAD || pc == s + STUB_OFF_REP_STOS_HEAD ||
                 pc == s + STUB_OFF_REP_PAGE_MOVS_HEAD || pc == s + STUB_OFF_REP_PAGE_STOS_HEAD;
        return rip;
    }
    BlockEntry *b = find_block(pc);
    *exact = false;
    *found = b != 0;
    if (!b)
        return 0;
    PcMap *m = (PcMap *)PRIV(OFF_PCMAP) + b->map_off;
    u32 word = (u32)((pc - (PRIV_VA + OFF_CC)) >> 2) - b->arm_off;
    u32 best = 0;
    for (u32 i = 0; i < b->map_count; i++) {
        if (m[i].arm_word <= word)
            best = i;
        else
            break;
    }
    *exact = m[best].arm_word == word;
    return b->rip + m[best].rip_off;
}

static u64 rip_here(u64 pc) {
    bool e, f;
    u64 rip = rip_of_pc(pc, &e, &f);
    if (!f)
        stop(STOP_MONITOR_FAULT, 0, c->esr, c->far, pc);
    return rip;
}

// ---- Stops ----
// A stop this instruction can come back from, in hybrid mode. The state is precise at every rip passed to stop: nothing guest-visible changes
// before an instruction's last access. Stops with no rip are about the engine's own limits, and stay final.
static void irq_deliver_now(u64 rip, u32 apic_vector);
_Noreturn static void stop(u64 reason, u64 rip, u64 a, u64 b, u64 d) {
    if (reason == STOP_MONITOR_FAULT)
        c->req_a[5] = capture_code_word(d);
    mon_unlock_all();
    bool resumable = c->hybrid && rip && (reason == STOP_UNTRANSLATED || reason == STOP_UNSUPPORTED || reason == STOP_FALLBACK);
    // A vector already taken from QEMU's APIC goes first. The instruction restarts on return from the handler, and the host never sits on
    // an interrupt it cannot see through a long stay on TCG.
    if (resumable && c->irq_pending && (c->rflags_sys & RF_IF) && rip != c->irq_shadow_rip) {
        irq_deliver_now(rip, 0);
        mon_restart();
    }
    c->req_a[0] = reason;
    c->req_a[1] = rip;
    c->req_a[2] = a;
    c->req_a[3] = b;
    c->req_a[4] = d;
    if (resumable) {
        c->req_r[0] = rip;
        hostcall(HC_FALLBACK);
        mon_resync = true;
        mon_restart();
    }
    for (;;)
        hostcall(HC_STOP);
}

void mon_bug(void) {
    stop(STOP_MONITOR_FAULT, 0, RSR(esr_el1), RSR(far_el1), RSR(elr_el1));
}

// ---- RFLAGS ----
static inline u32 parity_even(u64 v) { return !(__builtin_popcountll(v & 0xff) & 1); }

static u64 rflags_get(void) {
    u64 nz = c->spsr, r = c->rflags_sys;
    if (!(nz & SPSR_NZCV_C))
        r |= RF_CF;
    if (nz & (1ULL << 30))
        r |= RF_ZF;
    if (nz & (1ULL << 31))
        r |= RF_SF;
    if (nz & (1ULL << 28))
        r |= RF_OF;
    if (parity_even(c->x[R_PF]))
        r |= RF_PF;
    if ((c->x[R_AF] ^ c->x[R_PF]) & 0x10)
        r |= RF_AF;
    if (c->df < 0)
        r |= RF_DF;
    return r;
}

static void rflags_set(u64 r) {
    u64 s = c->spsr & ~(0xFULL << 28);
    if (!(r & RF_CF))
        s |= SPSR_NZCV_C;
    if (r & RF_ZF)
        s |= 1ULL << 30;
    if (r & RF_SF)
        s |= 1ULL << 31;
    if (r & RF_OF)
        s |= 1ULL << 28;
    c->spsr = s;
    c->x[R_PF] = (r & RF_PF) ? 0 : 1;
    c->x[R_AF] = c->x[R_PF] ^ (r & RF_AF);
    c->df = (r & RF_DF) ? -1 : 1;
    c->rflags_sys = (r & ~(RF_ARITH | RF_DF)) | RFLAGS_FIXED;
}

// ---- Views ----
static void view_rs_prepare(u32 idx) {
    me->rs_saved[idx] = view_rs_top(idx);
    u64 *sent = (u64 *)view_rs_top(idx);
    sent[0] = ~0ULL; // never equals a canonical return address, so popping the sentinel misses
    sent[1] = 0;
}

static void view_shared_slots_clear(u32 idx) {
    View *v = &views[idx];
    bool had_user = v->shared_slot_mask != 0;
    bool had_pt = v->shared_pt_epoch != 0;
    bool had_kern = v->kern_pml4_count != 0;
    if (!had_user && !had_pt && !had_kern)
        return;
    if (had_user) {
        v->shared_slot_mask = 0;
        for (u32 s = 0; s < 32; s++)
            v->shared_slot_key[s] = 0;
        v->shared_slot_gen++;
    }
    if (had_pt)
        v->shared_pt_epoch = 0;
    if (had_kern) {
        v->kern_pml4_count = 0;
        for (u32 s = 0; s < 4; s++) {
            v->kern_pml4_idx[s] = 0;
            v->kern_pml4_key[s] = 0;
        }
        v->kern_pml4_gen++;
    }
    for (u32 cpu = 0; cpu < c0->vcpu_count; cpu++) {
        EngineCtx *ec = (EngineCtx *)(PRIV_VA + OFF_CTX + (u64)cpu * CTX_SLOT);
        if (ec->view == idx) {
            if (had_user)
                __atomic_store_n(&ec->shared_slot_active, 0, __ATOMIC_RELEASE);
            if (had_pt)
                __atomic_store_n(&ec->shared_pt_epoch, 0, __ATOMIC_RELEASE);
            if (had_kern)
                __atomic_store_n(&ec->kern_pml4_active, 0, __ATOMIC_RELEASE);
        }
    }
}

static bool view_kern_pml4_set(View *v, u32 pml4_idx, u32 key) {
    if (v->cpl != 0 || pml4_idx < 256 || pml4_idx >= 512 || !key)
        return false;
    u32 idx = (u32)(v - views);
    u32 slot = 4;
    for (u32 s = 0; s < v->kern_pml4_count; s++) {
        if (v->kern_pml4_idx[s] == pml4_idx) {
            slot = s;
            break;
        }
    }
    if (slot == 4) {
        if (v->kern_pml4_count >= 4)
            return false;
        slot = v->kern_pml4_count++;
    }
    if (v->kern_pml4_idx[slot] == pml4_idx && v->kern_pml4_key[slot] == key) {
        if (c->view == idx && (!c->kern_pml4_active || c->kern_pml4_idx[slot] != pml4_idx || c->kern_pml4_key[slot] != key)) {
            for (u32 s = 0; s < 4; s++) {
                c->kern_pml4_idx[s] = v->kern_pml4_idx[s];
                c->kern_pml4_key[s] = v->kern_pml4_key[s];
            }
            __atomic_store_n(&c->kern_pml4_active, 1, __ATOMIC_RELEASE);
        }
        return true;
    }
    v->kern_pml4_idx[slot] = pml4_idx;
    v->kern_pml4_key[slot] = key;
    v->kern_pml4_gen++;
    for (u32 cpu = 0; cpu < c0->vcpu_count; cpu++) {
        EngineCtx *ec = (EngineCtx *)(PRIV_VA + OFF_CTX + (u64)cpu * CTX_SLOT);
        if (ec->view == idx) {
            if (!ec->kern_pml4_active) {
                for (u32 s = 0; s < 4; s++) {
                    ec->kern_pml4_idx[s] = v->kern_pml4_idx[s];
                    ec->kern_pml4_key[s] = v->kern_pml4_key[s];
                }
                __atomic_store_n(&ec->kern_pml4_active, 1, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&ec->kern_pml4_key[slot], key, __ATOMIC_RELEASE);
                __atomic_store_n(&ec->kern_pml4_idx[slot], pml4_idx, __ATOMIC_RELEASE);
            }
        }
    }
    return true;
}

static void view_shared_slot_set(View *v, u32 slot, u32 key) {
    if (slot >= 31 || !key)
        return;
    u32 idx = (u32)(v - views);
    if (v->shared_slot_key[slot] == key && (v->shared_slot_mask & (1u << slot))) {
        if (c->view == idx && (!c->shared_slot_active || c->shared_slot_key[slot] != key)) {
            for (u32 s = 0; s < 32; s++)
                c->shared_slot_key[s] = v->shared_slot_key[s];
            __atomic_store_n(&c->shared_slot_active, 1, __ATOMIC_RELEASE);
        }
        return;
    }
    v->shared_slot_key[slot] = key;
    v->shared_slot_mask |= (1u << slot);
    v->shared_slot_gen++;
    for (u32 cpu = 0; cpu < c0->vcpu_count; cpu++) {
        EngineCtx *ec = (EngineCtx *)(PRIV_VA + OFF_CTX + (u64)cpu * CTX_SLOT);
        if (ec->view == idx) {
            if (!ec->shared_slot_active) {
                for (u32 s = 0; s < 32; s++)
                    ec->shared_slot_key[s] = v->shared_slot_key[s];
                __atomic_store_n(&ec->shared_slot_active, 1, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&ec->shared_slot_key[slot], key, __ATOMIC_RELEASE);
            }
        }
    }
}

static void view_shared_pt_set(View *v, u64 rip, u32 key) {
    if (v->cpl != 3 || !key || !engine_shared_user_pt_address(rip))
        return;
    u32 idx = (u32)(v - views);
    if (!v->shared_pt_epoch) {
        u32 ep = ++shared_pt_epoch_seq;
        if (ep >= (1u << 18)) {
            for (u32 i = 0; i < view_count; i++)
                views[i].shared_pt_epoch = 0;
            for (u32 cpu = 0; cpu < c0->vcpu_count; cpu++) {
                EngineCtx *ec = (EngineCtx *)(PRIV_VA + OFF_CTX + (u64)cpu * CTX_SLOT);
                __atomic_store_n(&ec->shared_pt_epoch, 0, __ATOMIC_RELEASE);
                for (u32 k = 0; k < 256; k++)
                    ec->shared_pt_cache[k] = 0;
            }
            ep = shared_pt_epoch_seq = 1;
        }
        v->shared_pt_epoch = ep;
        for (u32 cpu = 0; cpu < c0->vcpu_count; cpu++) {
            EngineCtx *ec = (EngineCtx *)(PRIV_VA + OFF_CTX + (u64)cpu * CTX_SLOT);
            if (ec->view == idx)
                __atomic_store_n(&ec->shared_pt_epoch, ep, __ATOMIC_RELEASE);
        }
    }
    if (c->view == idx) {
        u32 slot2m = (u32)((rip - SHARED_USER_BASE) >> 21);
        u64 entry = ((u64)((v->shared_pt_epoch << 14) | slot2m) << 32) | (u64)key;
        __atomic_store_n(&c->shared_pt_cache[slot2m & 255u], entry, __ATOMIC_RELEASE);
        if (c->shared_pt_epoch != v->shared_pt_epoch)
            __atomic_store_n(&c->shared_pt_epoch, v->shared_pt_epoch, __ATOMIC_RELEASE);
    }
}

static u64 shared_hash_lookup(u32 key, u64 rip) {
    const SharedHashEntry *t = (const SharedHashEntry *)PRIV(OFF_SHARED_HASH);
    u32 h;
    u64 hk = rip ^ ((u64)key << 40);
    __asm__ volatile(".arch_extension crc\n crc32cx %w0, wzr, %x1" : "=r"(h) : "r"(hk));
    h &= (u32)(SHARED_HASH_ENTRIES - 1);
    for (u32 n = 0; n < SHARED_HASH_ENTRIES; n++, h = (h + 1) & (u32)(SHARED_HASH_ENTRIES - 1)) {
        u64 erip = __atomic_load_n(&t[h].rip, __ATOMIC_ACQUIRE);
        if (!erip)
            return 0;
        if (erip == rip && t[h].key == key)
            return t[h].arm;
    }
    return 0;
}

static void view_build(u32 idx, u64 key, u32 cpl) {
    View *v = &views[idx];
    v->cr3 = key;
    v->cpl = cpl;
    v->pin_count = 0;
    v->shared_slot_mask = 0;
    v->shared_pt_epoch = 0;
    for (u32 s = 0; s < 32; s++)
        v->shared_slot_key[s] = 0;
    v->kern_pml4_count = 0;
    for (u32 s = 0; s < 4; s++) {
        v->kern_pml4_idx[s] = 0;
        v->kern_pml4_key[s] = 0;
    }
    u32 r0 = pool_alloc(idx, 3, key & X_ADDR, 0);
    u32 r1 = pool_alloc(idx, 3, key & X_ADDR, 0xFFFF000000000000ULL); // upper half of the same guest table
    v->root0 = (u64)pool_page(r0);
    v->root1 = (u64)pool_page(r1);
    ((u64 *)v->root0)[(PRIV_VA >> 39) & 0x1ff] = hole_entry_priv;
    ((u64 *)v->root0)[(RAM_ALIAS_VA >> 39) & 0x1ff] = hole_entry_ram;
    v->ttbr0 = VA_TO_IPA(v->root0) | (u64)view_asid(idx) << 48;
    v->ttbr1 = VA_TO_IPA(v->root1);
    v->hash_va = PRIV_VA + OFF_HASH + (u64)idx * HASH_BYTES;
    view_rs_prepare(idx);
    // The monitor is about to fetch through this root. Unlike a guest access, a walk that sees the private slot before these stores reach memory can't refault
    // and retry: it is a fatal instruction abort at EL1.
    __asm__ volatile("dsb ishst");
    __atomic_store_n(&v->valid, 1, __ATOMIC_RELEASE);
}


static void zap_table(u32 idx);
static void reset_all_return_stacks(void);
static inline u32 view_asid(u32 v);

static inline u32 active_kpins(void) { return c0->vcpu_count <= 8 ? KPIN_N : 2; }
static inline u32 active_upins(void) { return c0->vcpu_count <= 8 ? UPIN_N : 2; }

static void flush_pending_view_forgets(void) {
    u32 n = me->pending_forget_count;
    if (!n)
        return;
    me->pending_forget_count = 0;
    for (u32 i = 0; i < n; i++) {
        c->req_a[0] = me->pending_forgets[i];
        hostcall(HC_VIEW_FORGET);
    }
}

static void flush_pending_view_drops(void) {
    u32 n = me->pending_drop_count;
    if (!n)
        return;
    me->pending_drop_count = 0;
    for (u32 i = 0; i < n; i++) {
        u32 vid = me->pending_drops[i];
        c->req_a[0] = vid;
        hostcall(HC_VIEW_DROP);
        __atomic_store_n(&views[vid].valid, 0, __ATOMIC_RELEASE);
    }
}

// Takes the least recently used view for reuse, or returns MAX_VIEWS if none may go. A view that keeps a shared kernel domain's marks stays.
static inline bool view_pinned(u32 idx) {
    return views[idx].pin_count != 0;
}

static void view_drop(u32 best);

static bool keepers_release_stale(void);

static u32 view_evict(void) {
    u32 best = MAX_VIEWS;
    for (u32 i = 0; i < view_count; i++) {
        if (views[i].valid != 1 || views[i].keeper || views[i].pin_count || i == c->view)
            continue;
        if (best != MAX_VIEWS && views[i].last_used >= views[best].last_used)
            continue;
        best = i;
    }
    if (best == MAX_VIEWS)
        return best;
    view_drop(best);
    return best;
}

static void view_drop(u32 best) {
    __atomic_fetch_add(&pt_write_seq, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&shadow_evict_seq, 1, __ATOMIC_RELEASE);
    View *v = &views[best];
    c->stat_view_evictions++;
    // Code marks need no invalidation one by one: the host drops all the view's own blocks together.
    evicting = true;
    zap_table(pool_index((void *)v->root0));
    zap_table(pool_index((void *)v->root1));
    evicting = false;
    __asm__ volatile("dsb ishst\n tlbi aside1is, %0\n dsb ish\n isb" : : "r"((u64)view_asid(best) << 48));
    view_shared_slots_clear(best);
    __atomic_add_fetch(&v->rs_gen, 1, __ATOMIC_RELEASE);
    if (smp && me->pending_drop_count < 8) {
        // Reserve slot as dropping (valid == 2) and run HC_VIEW_DROP after mon_unlock()
        // so host translatorLock waits never serialize other vCPUs on mon_lock.
        __atomic_store_n(&v->valid, 2, __ATOMIC_RELEASE);
        me->pending_drops[me->pending_drop_count++] = best;
    } else {
        c->req_a[0] = best;
        hostcall(HC_VIEW_DROP);
        __atomic_store_n(&v->valid, 0, __ATOMIC_RELEASE);
    }
}

// zap_why, for the tally: what the next zaps are for
static void zap_entry(u64 *e, const ShadowDesc *d);

// Every path that allocates shadow tables comes through here first, while it holds no pointer into them. Old views go first; if the running
// view and the keepers fill the pool alone, their shadows are dropped and refill on demand, and their translations go with their marks.
#define POOL_MARGIN 16
static void shadow_drop_all(void) {
    __atomic_fetch_add(&pt_write_seq, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&shadow_evict_seq, 1, __ATOMIC_RELEASE);
    for (u32 i = 0; i < view_count; i++) {
        if (views[i].valid != 1)
            continue;
        ShadowDesc *d0 = &desc[pool_index((void *)views[i].root0)], *d1 = &desc[pool_index((void *)views[i].root1)];
        for (int n = 0; n < 256; n++) {
            u64 *r0 = (u64 *)views[i].root0 + n, *r1 = (u64 *)views[i].root1 + 256 + n;
            if (*r0)
                zap_entry(r0, d0);
            if (*r1)
                zap_entry(r1, d1);
        }
    }
    for (u32 i = 0; i < kshared_count; i++)
        if (desc[kshared[i].idx].view == KV && desc[kshared[i].idx].level == 2)
            zap_table(kshared[i].idx);
    kshared_count = 0;
    tlbi_all();
    reset_all_return_stacks();
}

static void pool_reclaim(void) {
    u32 limit = c->pool_limit ? c->pool_limit : POOL_PAGES;
    while (pool_free_count + (limit > pool_next ? limit - pool_next : 0) < POOL_MARGIN ||
           (!rmap_free && rmap_next + 4096 >= RMAP_NODES)) {
        c->stat_pool_reclaim++;
        zap_why = KILL_RECLAIM;
        if (view_evict() != MAX_VIEWS)
            continue;
        shadow_drop_all();
        if (pool_free_count + (limit > pool_next ? limit - pool_next : 0) < POOL_MARGIN ||
            (!rmap_free && rmap_next + 4096 >= RMAP_NODES))
            stop(STOP_SHADOW_FULL, 0, 2, pool_free_count, 0);
    }
}

static View *view_find_locked(u64 cr3_key, u32 cpl) {
    static u16 hints[4096]; // the last view found under this hash, so that a guest crossing tables at every syscall doesn't scan them all under the lock
    for (;;) {
        u16 *hint = &hints[(cr3_key >> 12 ^ cr3_key >> 24 ^ cpl * 37) & 4095];
        View *hinted = &views[*hint];
        if (hinted->cr3 == cr3_key && hinted->cpl == cpl && hinted->valid == 1)
            return hinted;
        for (u32 i = 0; i < view_count; i++)
            if (views[i].cr3 == cr3_key && views[i].cpl == cpl && views[i].valid == 1) {
                *hint = (u16)i;
                return &views[i];
            }
        pool_reclaim();
        u32 idx = MAX_VIEWS;
        for (u32 i = 0; i < view_count; i++)
            if (__atomic_load_n(&views[i].valid, __ATOMIC_ACQUIRE) == 0) {
                idx = i;
                break;
            }
        if (idx == MAX_VIEWS) {
            if (view_count < KV) {
                idx = view_count++;
            } else {
                idx = view_evict();
                if (idx == MAX_VIEWS && keepers_release_stale())
                    idx = view_evict();
                if (idx == MAX_VIEWS) {
                    if (smp) {
                        bool any_dropping = false;
                        for (u32 i = 0; i < view_count; i++)
                            if (__atomic_load_n(&views[i].valid, __ATOMIC_ACQUIRE) == 2) {
                                any_dropping = true;
                                break;
                            }
                        if (any_dropping && me->lock_depth == 1) {
                            mon_unlock();
                            hostcall(HC_YIELD);
                            mon_lock();
                            me->lock_site = 1;
                            continue;
                        }
                    }
                    stop(STOP_UNSUPPORTED, 0, 2, 0, 0); // every view is a keeper or running
                }
                if (views[idx].valid == 2) {
                    if (smp && me->lock_depth == 1) {
                        // Drop mon_lock so HC_VIEW_DROP(idx) runs unlocked, then re-acquire and re-check.
                        mon_unlock();
                        mon_lock();
                        me->lock_site = 1;
                        continue;
                    }
                    flush_pending_view_drops();
                }
            }
        }
        view_build(idx, cr3_key, cpl);
        *hint = (u16)idx;
        return &views[idx];
    }
}

static inline View *view_pin_fast(u64 cr3_key, u32 cpl) {
    bool user = (cpl & 3) == 3;
    u32 *pins = user ? me->upin : me->kpin;
    u32 *ages = user ? me->upin_age : me->kpin_age;
    u32 n = user ? active_upins() : active_kpins();
    for (u32 j = 0; j < n; j++) {
        u32 p = pins[j];
        if (p) {
            View *v = &views[p - 1];
            if (v->cr3 == cr3_key && v->cpl == cpl) {
                ages[j] = ++me->pin_clock;
                return v;
            }
        }
    }
    return 0;
}

static void view_activate(View *v);

// Select, pin (evicting LRU slot if full), and optionally activate+isb under one mon_lock critical section.
static View *view_pin_miss(u64 cr3_key, u32 cpl, bool activate) {
    mon_lock();
    me->lock_site = 1;
    View *v = view_find_locked(cr3_key, cpl);
    u32 vi1 = (u32)(v - views) + 1;
    bool user = (cpl & 3) == 3;
    u32 *pins = user ? me->upin : me->kpin;
    u32 *ages = user ? me->upin_age : me->kpin_age;
    u32 n = user ? active_upins() : active_kpins();
    u32 slot = n;
    for (u32 j = 0; j < n; j++) {
        if (pins[j] == vi1) {
            slot = j;
            break;
        }
        if (!pins[j] && slot == n)
            slot = j;
    }
    if (slot == n) {
        u32 cur1 = c->view + 1;
        u32 best_j = 0;
        u32 best_age = ~0U;
        for (u32 j = 0; j < n; j++) {
            if (!activate && pins[j] == cur1)
                continue; // never unpin the currently-active root while still running on it
            if (ages[j] <= best_age) {
                best_age = ages[j];
                best_j = j;
            }
        }
        slot = best_j;
        if (pins[slot]) {
            static u64 unpin_stamp;
            views[pins[slot] - 1].last_used = ++unpin_stamp;
        }
    }
    u32 old_vi1 = pins[slot];
    if (old_vi1 != vi1) {
        if (old_vi1)
            views[old_vi1 - 1].pin_count--;
        views[vi1 - 1].pin_count++;
        pins[slot] = vi1;
    }
    ages[slot] = ++me->pin_clock;
    if (activate) {
        view_activate(v);
        // Do not publish retirement eligibility before the MMU uses the new root.
        __asm__ volatile("isb" : : : "memory");
    }
    mon_unlock();
    return v;
}

// A pinned view can't go away, so hot context switches and CPL changes touch nothing shared and stay off mon_lock.
static View *view_find(u64 cr3_key, u32 cpl) {
    View *v = view_pin_fast(cr3_key, cpl);
    if (v)
        return v;
    return view_pin_miss(cr3_key, cpl, false);
}

// The view that keeps code marks for a shared kernel domain: whichever view first translated from it. It is not evicted, so a write to a
// kernel PTE always meets a mark, however many views have come and gone. Shortcut: a fixed table, more slots than kernels use.
static struct {
    u64 target;
    u32 view;
} domain_keepers[16];
static u32 domain_keeper_count;
static View *domain_keeper(u64 pml4e_target, View *requester) {
    for (u32 i = 0; i < domain_keeper_count; i++)
        if (domain_keepers[i].target == pml4e_target)
            return &views[domain_keepers[i].view];
    if (domain_keeper_count == 16)
        stop(STOP_UNSUPPORTED, 0, 16, pml4e_target, 0);
    domain_keepers[domain_keeper_count].target = pml4e_target;
    domain_keepers[domain_keeper_count].view = (u32)(requester - views);
    domain_keeper_count++;
    requester->keeper = 1;
    return requester;
}

static inline u32 view_mode(void) { return c->cpl | (c->compat ? 4 : 0) | ((c->cpl == 0 && !(c->cr0 & (1ULL << 16))) ? 8 : 0); }
// The table alone: shadows are always in step, so a PCID separates nothing here, and XNU gives one address space a PCID per CPU, which would be a view per CPU.
static inline u64 cr3_key(u64 cr3) { return cr3 & X_ADDR; }

static View *view_current(void) { return &views[c->view]; }

static u32 asid_find(void) {
    for (u32 n = 0; n < 255; n++) {
        u32 a = (asid_next + n - 1) % 255 + 1;
        if (!(asid_map[a >> 6] >> (a & 63) & 1))
            return a;
    }
    return 0;
}
static void asid_rollover(void) {
    for (u32 i = 0; i < 4; i++)
        asid_map[i] = 0;
    u32 n = smp ? c0->vcpu_count : 1;
    for (u32 i = 0; i < n; i++) {
        u64 a = __atomic_exchange_n(&asid_active[i], 0, __ATOMIC_RELAXED);
        if (!a) // it has not switched since the last rollover: still running what it ran then
            a = asid_reserved[i];
        if (a)
            asid_map[(a & ASID8_MASK) >> 6] |= 1ULL << (a & 63);
        asid_reserved[i] = a;
    }
    tlbi_all();
}
static u64 asid_new(View *v) {
    LOCK_REQUIRED();
    u64 asid = v->asid_id, gen = asid_gen;
    if (asid) {
        u64 fresh = gen | (asid & ASID8_MASK);
        bool reserved = false;
        u32 n = smp ? c0->vcpu_count : 1;
        for (u32 i = 0; i < n; i++)
            if (asid_reserved[i] == asid) { // a vCPU was running it at the rollover: it stays this view's
                asid_reserved[i] = fresh;
                reserved = true;
            }
        if (reserved)
            return fresh;
        u32 a = (u32)(asid & ASID8_MASK);
        if (!(asid_map[a >> 6] >> (a & 63) & 1)) { // nobody took it this generation, and the rollover flushed it
            asid_map[a >> 6] |= 1ULL << (a & 63);
            return fresh;
        }
    }
    u32 a = asid_find();
    if (!a) {
        gen += ASID_GEN_ONE;
        __atomic_store_n(&asid_gen, gen, __ATOMIC_RELAXED);
        asid_rollover();
        a = asid_find();
        if (!a) // more vCPUs than ASIDs
            stop(STOP_UNSUPPORTED, 0, 18, 0, 0);
    }
    asid_map[a >> 6] |= 1ULL << (a & 63);
    asid_next = a + 1;
    return gen | a;
}
// v's ASID for this vCPU's TTBR0, current in this generation. Without mon_lock when v already has one.
static u32 asid_switch(View *v) {
    if (!asid8)
        return (u32)(v - views) + 1;
    u32 cpu = cpu_index();
    u64 a = __atomic_load_n(&v->asid_id, __ATOMIC_ACQUIRE);
    u64 old = __atomic_load_n(&asid_active[cpu], __ATOMIC_RELAXED);
    // The exchange in asid_rollover and this compare-exchange are on the same word: either the rollover sees a and keeps it,
    // or this fails and takes the lock.
    if (old && a && !((a ^ __atomic_load_n(&asid_gen, __ATOMIC_RELAXED)) >> 8) &&
        __atomic_compare_exchange_n(&asid_active[cpu], &old, a, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return (u32)(a & ASID8_MASK);
    mon_lock();
    a = v->asid_id;
    if (!a || ((a ^ asid_gen) >> 8)) {
        a = asid_new(v);
        __atomic_store_n(&v->asid_id, a, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&asid_active[cpu], a, __ATOMIC_RELAXED);
    mon_unlock();
    return (u32)(a & ASID8_MASK);
}
static inline u64 view_ttbr0(View *v, u32 asid) { return (v->ttbr0 & ~(0xFFFFULL << 48)) | (u64)asid << 48; }

static void view_activate(View *v) {
    View *old = view_current();
    if (old == v)
        return;
    u32 asid = asid_switch(v); // first: it may take mon_lock, whose release can run deferred work
    u32 vi = (u32)(v - views);
    if (((u64 *)v->root0)[(PRIV_VA >> 39) & 0x1ff] != hole_entry_priv) // caught here, a stomped root is a stop with a name and not an abort at EL1
        stop(STOP_UNSUPPORTED, 0, 17, vi, ((u64 *)v->root0)[(PRIV_VA >> 39) & 0x1ff]);
    me->rs_saved[old - views] = c->x[R_RS];
    u32 vgen = __atomic_load_n(&v->rs_gen, __ATOMIC_ACQUIRE);
    if (!me->rs_saved[vi]) { // built by another vCPU
        view_rs_prepare(vi);
        me->rs_gen_seen[vi] = vgen;
    } else if (me->rs_gen_seen[vi] != vgen) {
        me->rs_saved[vi] = view_rs_top(vi);
        me->rs_gen_seen[vi] = vgen;
    }
    c->x[R_RS] = me->rs_saved[vi];
    c->rs_top = view_rs_top(vi);
    c->x[R_HASH] = v->hash_va;
    c->view = vi;
    if (v->cpl == 3 && v->shared_slot_mask) {
        u32 sgen = v->shared_slot_gen;
        if (me->last_shared_view != vi + 1 || me->last_shared_gen != sgen) {
            for (u32 s = 0; s < 32; s++)
                c->shared_slot_key[s] = v->shared_slot_key[s];
            me->last_shared_view = vi + 1;
            me->last_shared_gen = sgen;
        }
        __atomic_store_n(&c->shared_slot_active, 1, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&c->shared_slot_active, 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&c->shared_pt_epoch, (v->cpl == 3) ? v->shared_pt_epoch : 0, __ATOMIC_RELEASE);
    if (v->cpl == 0 && v->kern_pml4_count) {
        u32 kgen = v->kern_pml4_gen;
        if (me->last_kern_view != vi + 1 || me->last_kern_gen != kgen) {
            for (u32 s = 0; s < 4; s++) {
                c->kern_pml4_idx[s] = v->kern_pml4_idx[s];
                c->kern_pml4_key[s] = v->kern_pml4_key[s];
            }
            me->last_kern_view = vi + 1;
            me->last_kern_gen = kgen;
        }
        __atomic_store_n(&c->kern_pml4_active, 1, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&c->kern_pml4_active, 0, __ATOMIC_RELEASE);
    }
    WSR(ttbr0_el1, view_ttbr0(v, asid));
    WSR(ttbr1_el1, v->ttbr1);
    __asm__ volatile("isb");
}

// A cached CPL change leaves both views pinned and needs no shared lock.
// Replacing/rotating a pin is different: another CPU can retire the old root
// after view_find drops its pin, while this CPU still fetches monitor code
// through it. Keep selection, pin publication and the hardware TTBR switch in
// one retirement-critical section. The recursive inner lock remains balanced.
static void view_switch(u64 key, u32 mode) {
    View *v = view_pin_fast(key, mode);
    if (v) {
        view_activate(v);
        return;
    }
    view_pin_miss(key, mode, true);
}

static void reset_my_return_stacks(void) {
    for (u32 i = 0; i < view_count; i++) {
        if (me->rs_saved[i])
            me->rs_saved[i] = view_rs_top(i);
        me->rs_gen_seen[i] = __atomic_load_n(&views[i].rs_gen, __ATOMIC_ACQUIRE);
    }
    c->x[R_RS] = c->rs_top;
    me->lstar_arm = 0;
    me->sysenter_arm = 0;
    me->pf_arm = 0;
    me->irq_arm = 0;
}
static void reset_all_return_stacks(void) {
    reset_my_return_stacks();
    if (smp)
        me->rs_epoch = __atomic_add_fetch(&rs_epoch_shared, 1, __ATOMIC_RELAXED);
}

// ---- Shadow fill ----
// Kernel views share their kernel half. XNU gives every address space the kernel's PML4 entries, so the same guest PDPTs
// sit under every process's root: one shadow of each, owned by KV, serves every ring-0 view (mode 0: not compat, CR0.WP set),
// instead of each process refilling the whole kernel and each kernel page-table store updating one copy per process. A view's
// root1 slot only points at it, and letting go of the slot leaves it standing. It has no single parent, so it is never
// unshadowed for being written often; shadow_drop_all and a guest PDPT frame changing role are what end it.
static u32 kshared_table(u64 gt, u64 base) {
    for (u32 i = 0; i < kshared_count; i++)
        if (kshared[i].guest_table == gt && desc[kshared[i].idx].guest_table == gt && desc[kshared[i].idx].view == KV &&
            desc[kshared[i].idx].level == 2 && desc[kshared[i].idx].va_base == base)
            return kshared[i].idx;
    if (kshared_count == KSHARED_MAX)
        return ~0u;
    u32 idx = pool_alloc(KV, 2, gt, base);
    desc[idx].parent = 0;
    kshared[kshared_count].guest_table = gt;
    kshared[kshared_count].idx = idx;
    kshared_count++;
    return idx;
}

static u64 *shadow_slot(View *v, u64 va, const Walk *w, int leaf_level_target, u64 **parent_out) {
    bool high = va >> 47;
    u64 table_va = high ? v->root1 : v->root0;
    u32 vi = (u32)(v - views), owner = vi;
    (void)parent_out;
    for (int level = 3; level > leaf_level_target; level--) {
        u64 *t = (u64 *)table_va;
        u64 *e = &t[(va >> (12 + 9 * level)) & 0x1ff];
        if (!(*e & 1)) {
            int child = level - 1;
            // The child mirrors the guest table this entry points at. Below a large page there is none: it is a fracture.
            u64 gt = level > w->leaf_level ? (w->read[level] & X_ADDR) : ~0ULL; // what the walk read: the live entry may be gone already
            u64 mask = ~((1ULL << (12 + 9 * (child + 1))) - 1);
            u64 base = va & mask;
            u32 idx = ~0u;
            bool shared = level == 3 && high && kshare_on && c->share_user && v->cpl == 0 && gt != ~0ULL && gt < c->ram_size;
            if (shared)
                idx = kshared_table(gt, base);
            if (idx == ~0u) {
                shared = false;
                idx = pool_alloc(owner, (u32)child, gt, base);
                desc[idx].parent = e;
            }
            desc[idx].writes = 0;
            if (gt != ~0ULL && gt < c->ram_size && !(page_info[gt >> 12] & PI_PT)) {
                page_info[gt >> 12] |= PI_PT;
                write_protect_frame(gt);
                me->tracked_new = true;
            }
            *e = VA_TO_IPA((u64)pool_page(idx)) | PTE_VALID;
        }
        table_va = IPA_TO_VA(*e & PTE_ADDR);
        ShadowDesc *td = &desc[pool_index((void *)table_va)];
        owner = td->view; // below a shared table, everything is shared
        if (td->writes)
            td->writes = 0;
    }
    return &((u64 *)table_va)[(va >> (12 + 9 * leaf_level_target)) & 0x1ff];
}

static void track_root(View *v, u64 va, const Walk *w);

// Installs a 4 KB entry into an already-located shadow leaf slot.
static u64 *shadow_install_slot(u64 *slot, const Walk *w, bool want_write) {
    u64 old = *slot;
    u64 gpa = w->gpa & ~0xfffULL;
    u64 pte = gpa | PTE_VALID | PTE_AF | PTE_SH | PTE_NG | PTE_PXN | PTE_UXN | (old & PTE_X_MARK);
    bool rmap_room = rmap_free != 0 || rmap_next + 4096 < RMAP_NODES;
    bool allow_write = w->write || (c->cpl == 0 && !(c->cr0 & (1ULL << 16)));
    bool writable = (want_write || rmap_room) && allow_write && w->dirty;
    u8 pi = gpa < c->ram_size ? page_info[gpa >> 12] : 0;
    if (writable && (pi & (PI_CODE | PI_PT)))
        writable = false;
    pte |= writable ? AP_RW : AP_RO;
    if ((old & 1) && (old & AP_RO) == AP_RW && (!writable || (old & PTE_ADDR) != gpa))
        rmap_remove(old & PTE_ADDR, slot);
    bool was_rw = (old & 1) && (old & AP_RO) == AP_RW && (old & PTE_ADDR) == gpa;
    *slot = pte;
    if (writable && !was_rw && gpa < c->ram_size && !(pi & PI_DIRECT)) // nothing write-protects these, and there can be far more than rmap holds
        rmap_add(gpa, slot);
    return slot;
}

// Installs a 4 KB entry for va. A large x86 page fractures into shadow leaves, each still honouring A/D at the x86 leaf.
static u64 *shadow_install(View *v, u64 va, const Walk *w, bool want_write) {
    track_root(v, va, w);
    return shadow_install_slot(shadow_slot(v, va, w, 0, 0), w, want_write);
}

// Prefill empty neighbor slots in an already-allocated shadow leaf table while mon_lock is held.
// Write faults prefill an 8-page (32 KB) chunk; read faults expand to a 32-page (128 KB) chunk,
// installing zero-rmap AP_RO entries in the outer 24 pages ONLY for genuinely read-only guest pages
// (!allow_w) so writable heap/stack pages never suffer spurious dirty-upgrade faults.
static void shadow_prefill_neighbors(u64 *slot, const Walk *w, bool want_write) {
    u64 *leaf = (u64 *)((u64)slot & ~0xfffULL);
    u32 idx = (u32)(((u64)slot & 0xfffULL) >> 3);
    u32 base8 = idx & ~7u;
    bool wp_off = (c->cpl == 0 && !(c->cr0 & (1ULL << 16)));
    u64 ram_size = c->ram_size;
    u32 leaf_slot0 = (u32)(((u64)leaf - POOL_VA) >> 3);
    u64 rmap_gpas[8];
    u32 rmap_js[8];
    u32 rmap_cnt = 0;
    if (w->leaf_level >= 1) {
        bool allow_w = w->write || wp_off;
        u32 base = (!want_write && !allow_w) ? (idx & ~31u) : base8;
        u32 end = (!want_write && !allow_w) ? (base + 32) : (base8 + 8);
        bool can_rw = allow_w && w->dirty && (rmap_free != 0 || rmap_next + 4096 < RMAP_NODES);
        u64 chunk_gpa = (w->gpa & ~0xfffULL) - (u64)(idx - base) * 4096;
        for (u32 j = base; j < end; j++) {
            if (j == idx || leaf[j])
                continue;
            u64 gj = chunk_gpa + (u64)(j - base) * 4096;
            if (!is_ram(gj) && !is_direct(gj))
                continue;
            u8 pij = gj < ram_size ? page_info[gj >> 12] : 0;
            bool in8 = (j >= base8 && j < base8 + 8);
            bool rwj = in8 && can_rw && !(pij & (PI_CODE | PI_PT));
            leaf[j] = gj | PTE_VALID | PTE_AF | PTE_SH | PTE_NG | PTE_PXN | PTE_UXN | (rwj ? AP_RW : AP_RO);
            if (rwj && gj < ram_size && !(pij & PI_DIRECT)) {
                __builtin_prefetch(&rmap_head[gj >> 12], 1, 0);
                __builtin_prefetch(&pte_rmap[leaf_slot0 + j], 1, 0);
                rmap_gpas[rmap_cnt] = gj;
                rmap_js[rmap_cnt++] = j;
            }
        }
        if (rmap_cnt) {
            ShadowDesc *leaf_desc = &desc[pool_index(leaf)];
            for (u32 k = 0; k < rmap_cnt; k++)
                rmap_add_desc(rmap_gpas[k], &leaf[rmap_js[k]], leaf_desc);
        }
        return;
    }
    const u64 *gpt = (const u64 *)((u64)w->leaf & ~0xfffULL);
    bool parent_user = (w->read[3] & w->read[2] & w->read[1] & X_US) != 0;
    bool parent_write = (w->read[3] & w->read[2] & w->read[1] & X_RW) != 0;
    bool need_user = c->cpl == 3;
    if (need_user && !parent_user)
        return;
    bool expand_ro = !want_write && !w->write && !wp_off;
    u32 base = expand_ro ? (idx & ~31u) : base8;
    u32 end = expand_ro ? (base + 32) : (base8 + 8);
    bool rmap_room = rmap_free != 0 || rmap_next + 4096 < RMAP_NODES;
    for (u32 j = base; j < end; j++) {
        if (j == idx || leaf[j])
            continue;
        u64 ge = __atomic_load_n(&gpt[j], __ATOMIC_RELAXED);
        if ((ge & (X_P | X_A)) != (X_P | X_A))
            continue;
        if (need_user && !(ge & X_US))
            continue;
        bool in8 = (j >= base8 && j < base8 + 8);
        bool allow_w = (parent_write && (ge & X_RW)) || wp_off;
        if (!in8 && allow_w)
            continue; // never install AP_RO on writable outer pages (avoids dirty-upgrade storms)
        u64 gj = ge & X_ADDR;
        if (!is_ram(gj) && !is_direct(gj))
            continue;
        u8 pij = gj < ram_size ? page_info[gj >> 12] : 0;
        bool rwj = in8 && allow_w && (ge & X_D) && rmap_room && !(pij & (PI_CODE | PI_PT));
        leaf[j] = gj | PTE_VALID | PTE_AF | PTE_SH | PTE_NG | PTE_PXN | PTE_UXN | (rwj ? AP_RW : AP_RO);
        if (rwj && gj < ram_size && !(pij & PI_DIRECT)) {
            __builtin_prefetch(&rmap_head[gj >> 12], 1, 0);
            __builtin_prefetch(&pte_rmap[leaf_slot0 + j], 1, 0);
            rmap_gpas[rmap_cnt] = gj;
            rmap_js[rmap_cnt++] = j;
        }
    }
    if (rmap_cnt) {
        ShadowDesc *leaf_desc = &desc[pool_index(leaf)];
        for (u32 k = 0; k < rmap_cnt; k++)
            rmap_add_desc(rmap_gpas[k], &leaf[rmap_js[k]], leaf_desc);
    }
}

static void track_root(View *v, u64 va, const Walk *w) {
    (void)va;
    (void)w;
    u64 gt = v->cr3 & X_ADDR;
    if (gt < c->ram_size && !(page_info[gt >> 12] & PI_PT)) {
        page_info[gt >> 12] |= PI_PT;
        write_protect_frame(gt);
        me->tracked_new = true;
    }
}

// ---- Delivering x86 events ----
// For the tally: what processes start, how they end, and their faults. Rare, so a host call each. shortcut: one wait4 tracked per address space, and the next
// return in that space counts as its return, which another thread of the same process could get wrong.
static void note_process_syscall(u64 next) {
    u64 n = c->x[0];
    bool console_write = (n == 0x2000004 || n == 0x200018d) && c->x[7] <= 2;
    if (!c->hybrid || (!console_write && n != 0x2000001 && n != 0x2000007 && n != 0x2000190 && n != 0x200003b && n != 0x20000f4 && n != 0x2000037))
        return;
    c->req_a[0] = 1;
    c->req_a[1] = next;
    hostcall(HC_NOTE);
    if (n == 0x2000007 || n == 0x2000190) {
        note_wait_cr3 = c->cr3;
        note_wait_status = c->x[6];
    }
}
static void note_wait_returned(u64 rip, u64 user_flags) {
    if (!note_wait_cr3 || note_wait_cr3 != c->cr3)
        return;
    c->req_a[0] = 2;
    c->req_a[1] = rip;
    c->req_a[2] = note_wait_status;
    c->req_a[3] = user_flags & 1; // CF: Darwin's way of saying rax is an errno
    note_wait_cr3 = 0;
    hostcall(HC_NOTE);
}

static inline void note_event(u32 kind, u64 rip, u64 a, u32 vector) {
    if (!c->hybrid)
        return;
    EngineEvent *e = &c->events[c->event_next++ % EVENT_RING];
    e->kind = kind;
    e->vector = vector;
    e->rip = rip;
    e->a = a;
    e->cr3 = c->cr3;
}

static u64 translate_here(u64 rip, u64 site, u32 kind, bool single);
static void reset_all_return_stacks(void);
static void deliver(u32 vector, u32 err, bool has_err, u64 ret_rip, bool sw_int);

static void raise_gp(u32 err, u64 rip) { deliver(13, err, true, rip, false); }

static void shim_fault(u32 vector, u32 err, u64 rip, u64 cr2) {
    c->req_a[5] = cr2;
    stop(STOP_GUEST_FAULT_NO_IDT, rip, vector, err, cr2);
}

static void raise_pf(u64 va, u32 err, u64 rip) {
    if (!c->model_kernel)
        shim_fault(14, err, rip, va);
    c->cr2 = va;
    c->stat_pf_delivered++;
    deliver(14, err, true, rip, false);
}

// ---- Translation requests ----
// The view's indirect-branch table answers for control transfers made here too: a hit was validated at translation time, and any later
// change to that mapping invalidates the entry (PTE_X_MARK). No host exit, no walk.
static u64 view_lookup(u64 rip) {
    u64 *t = (u64 *)c->x[R_HASH];
    u32 h;
    __asm__ volatile(".arch_extension crc\n crc32cx %w0, wzr, %x1" : "=r"(h) : "r"(rip));
    h &= HASH_ENTRIES - 1;
    for (;;) {
        u64 key = t[h * 2];
        if (!key)
            return 0;
        if (key == rip)
            return t[h * 2 + 1];
        h = (h + 1) & (HASH_ENTRIES - 1);
    }
}

static inline void code_changed(u32 *word) {
    __asm__ volatile("dc cvau, %0\n dsb ish\n ic ivau, %0\n dsb ish\n isb" : : "r"(word) : "memory");
}

// tr_link, for a target this view already knows, with no way out of the VM. Half of all host calls in a fork loop did only this.
static void link_here(u64 site, u32 kind, u64 arm) {
    BlockEntry *from = find_block(site), *to = find_block(arm);
    if (from && to && from->key != to->key && (kind == SVC_CALL || kind == SVC_DIRECT || kind == SVC_JCC)) {
        c->req_a[0] = site;
        c->req_a[1] = to->rip;
        hostcall(HC_CALL_TAIL);
        return;
    }
    if (!from || !to || from->key != to->key)
        return; // a link is forever, so it may only join blocks of one domain
    u32 *s = (u32 *)site, was = *s;
    if (site == arm || (kind != SVC_CALL && (was & 0xFFE0001Fu) != 0xD4000001u)) // as in tr_link: a dead block's entry may have come back
        return;
    i64 d = ((i64)arm - (i64)site) >> 2;
    if (d < -(1 << 25) || d >= (1 << 25)) // the parts of the cache are out of reach of each other
        return;
    if (!__atomic_compare_exchange_n(s, &was, (kind == SVC_CALL ? 0x94000000u : 0x14000000u) | ((u32)d & 0x3ffffff), false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    code_changed(s);
    if (kind == SVC_JCC) { // as in tr_link: straight from the conditional branch if it reaches
        u32 *cond = s - s[3];
        i64 off = ((i64)arm - (i64)cond) >> 2;
        if (off >= -(1 << 18) && off < (1 << 18)) {
            *cond = (*cond & ~(0x7ffffu << 5)) | ((u32)off & 0x7ffff) << 5;
            code_changed(cond);
        }
    }
    c->stat_links_here++;
}

// ---- Shared user translation domains ----
// A view may look up a shared block only while its own tables lead to the shared directory: zap_entry has it forget them when that slot changes. The directory's
// contents can change for every view at once, and only the keeper sees that: its shadow carries the code marks, and it stays while it maps the directory.
static struct {
    u64 directory, first_cr3;
    u64 va; // an address inside the domain, where keepers_release_stale walks a keeper's tables
    u32 first_view, keeper; // keeper is valid once shared
} shared_seen[SHARED_USER_DIRS + 256];
#define SHARED_SEEN (SHARED_USER_DIRS + 256)
static u32 shared_seen_next, shared_seen_used;

static int shared_row_lookup_or_add(u64 directory, const View *v, u64 rip) {
    for (u32 i = 0; i < shared_seen_used; i++) {
        if (shared_seen[i].directory != directory)
            continue;
        for (u32 d = 0; d < c0->shared_dir_count; d++)
            if (c0->shared_dirs[d] == directory)
                return (int)i;
        if (shared_seen[i].first_cr3 == v->cr3 || c0->shared_dir_count == SHARED_USER_DIRS)
            return -1;
        u32 nd = c0->shared_dir_count;
        c0->shared_dirs[nd] = directory;
        __atomic_store_n(&c0->shared_dir_count, nd + 1, __ATOMIC_RELEASE);
        View *first = &views[shared_seen[i].first_view];
        shared_seen[i].keeper = first->valid == 1 && first->cr3 == shared_seen[i].first_cr3 && first->cpl == v->cpl ? shared_seen[i].first_view : (u32)(v - views);
        views[shared_seen[i].keeper].keeper = 1;
        return (int)i;
    }
    for (u32 n = 0; n < SHARED_SEEN; n++, shared_seen_next = (shared_seen_next + 1) % SHARED_SEEN) { // a row in use as shared stays
        bool in_use = false;
        for (u32 d = 0; d < c0->shared_dir_count; d++)
            in_use = in_use || c0->shared_dirs[d] == shared_seen[shared_seen_next].directory;
        if (!in_use)
            break;
    }
    shared_seen[shared_seen_next].directory = directory;
    shared_seen[shared_seen_next].first_cr3 = v->cr3;
    shared_seen[shared_seen_next].first_view = (u32)(v - views);
    shared_seen[shared_seen_next].va = rip;
    if (shared_seen_next + 1 > shared_seen_used)
        shared_seen_used = shared_seen_next + 1;
    shared_seen_next = (shared_seen_next + 1) % SHARED_SEEN;
    return -1;
}

// Whether the rip's directory (or L1 2 MB page table on macOS 10.6-10.12) is shared, deciding it now if a second address space has just reached it. Returns its row, or -1.
static int shared_row(const Walk *w, const View *v, u64 rip) {
    bool compat = c->compat && engine_shared_compat_address(rip);
    if (!c->share_user || (c->cpl != 3 && !(compat && c->cpl == 0)) ||
        (!compat && (c->compat || !engine_shared_user_address(rip))) ||
        w->leaf_level > (compat ? 0 : 1))
        return -1;
    if (compat) {
        u64 directory = engine_shared_compat_domain(rip, w->read[1] & X_ADDR);
        if (c->cpl == 0)
            directory |= SHARED_COMPAT_KERNEL;
        return shared_row_lookup_or_add(directory, v, rip);
    }
    int row = shared_row_lookup_or_add(w->read[2] & X_ADDR, v, rip);
    if (row >= 0)
        return row;
    if (w->leaf_level == 0 && engine_shared_user_pt_address(rip))
        return shared_row_lookup_or_add(engine_shared_user_pt_domain(rip, w->read[1] & X_ADDR), v, rip);
    return -1;
}

static inline void mark_x_slot(u64 *slot) {
    if (!(*slot & PTE_X_MARK)) {
        *slot |= PTE_X_MARK;
        desc[pool_index(slot)].xmark_count++;
    }
}

static inline u64 shared_domain_of_walk(const Walk *own, u64 va, u64 directory) {
    bool compat = (directory & SHARED_COMPAT_TAG) != 0;
    bool user_pt = engine_shared_is_user_pt_domain(directory);
    bool is_l1 = compat || user_pt;
    if (!own->ok || own->leaf_level > (is_l1 ? 0 : 1))
        return ~0ULL; // matches no domain: a failed walk must never pass for one, or shadow_slot follows its missing entries
    if (compat)
        return engine_shared_compat_domain(va, own->read[1] & X_ADDR) | (directory & SHARED_COMPAT_KERNEL);
    if (user_pt)
        return engine_shared_user_pt_domain(va, own->read[1] & X_ADDR);
    return own->read[2] & X_ADDR;
}

// Puts the code mark for a shared page on the keeper, choosing a new one if this one has stopped mapping the directory. Its zap then killed what it marked.
static void shared_mark(int row, u64 va, View *v) {
    u64 directory = shared_seen[row].directory;
    View *k = &views[shared_seen[row].keeper];
    walk_any_tables = true; // it may be a dead process's, with its tables freed and poisoned
    Walk own = x86_walk(k->cr3, va, 0, false);
    walk_any_tables = false;
    u64 identity = shared_domain_of_walk(&own, va, directory);
    if (k->valid != 1 || identity != directory) {
        k->keeper = 0;
        shared_seen[row].keeper = (u32)(v - views);
        k = v;
        k->keeper = 1;
        own = x86_walk(k->cr3, va, 0, false);
        if (shared_domain_of_walk(&own, va, directory) != directory)
            return; // the block's own page is gone from under it: its next use faults
    }
    k->keeper = 1; // keepers_release_stale may have released it, and its slot may hold a new view since
    track_root(k, va, &own);
    mark_x_slot(shadow_slot(k, va, &own, 0, 0));
}

// Every view is a keeper or running: frees one for view_evict. A shared domain's keeper stays only while it maps the domain: once its tables
// lead elsewhere, the zap that changed them killed what it had marked (shared_mark hands the role on lazily, at the domain's next mark).
// Processes that came and went leave such keepers behind, one per domain, and on a host with 8-bit ASIDs (255 views) live and stale keepers
// alike can fill every view. First releases each keeper that maps none of the active domains it keeps and is no kernel domain's keeper. If
// none, the least recently used user-domain keeper loses its shadow as shadow_drop_all would take it, with zaps that kill what it marked,
// and its role: shared_mark gives the role to the next view that marks there. True if a view may now go.
static void keeper_drop_shadow(u32 k);
static bool keepers_release_stale(void) {
    static u8 needed[MAX_VIEWS];
    for (u32 i = 0; i < view_count; i++)
        needed[i] = 0;
    for (u32 i = 0; i < domain_keeper_count; i++)
        needed[domain_keepers[i].view] = 1;
    for (u32 r = 0; r < shared_seen_used; r++) {
        u64 directory = shared_seen[r].directory;
        u32 k = shared_seen[r].keeper;
        if (k >= view_count || needed[k] || views[k].valid != 1 || !views[k].keeper)
            continue;
        bool active = false;
        for (u32 d = 0; d < c0->shared_dir_count && !active; d++)
            active = c0->shared_dirs[d] == directory;
        if (!active)
            continue;
        u64 va = shared_seen[r].va;
        walk_any_tables = true; // as in shared_mark: it may be a dead process's tables
        Walk own = x86_walk(views[k].cr3, va, 0, false);
        walk_any_tables = false;
        if (shared_domain_of_walk(&own, va, directory) == directory)
            needed[k] = 1;
    }
    bool any = false;
    for (u32 i = 0; i < view_count; i++)
        if (views[i].valid == 1 && views[i].keeper && !needed[i]) {
            views[i].keeper = 0;
            any = true;
        }
    if (any)
        return true;
    for (u32 i = 0; i < domain_keeper_count; i++)
        needed[domain_keepers[i].view] = 2;
    u32 best = MAX_VIEWS;
    for (u32 i = 0; i < view_count; i++) {
        if (views[i].valid != 1 || !views[i].keeper || needed[i] == 2 || views[i].pin_count || i == c->view)
            continue;
        if (best != MAX_VIEWS && views[i].last_used >= views[best].last_used)
            continue;
        best = i;
    }
    if (best == MAX_VIEWS)
        return false;
    keeper_drop_shadow(best);
    views[best].keeper = 0;
    return true;
}

// Zaps every entry of view k's shadow while it is still a keeper, so that each code mark it carries takes its translations with it.
static void keeper_drop_shadow(u32 k) {
    __atomic_fetch_add(&pt_write_seq, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&shadow_evict_seq, 1, __ATOMIC_RELEASE);
    zap_why = KILL_RECLAIM;
    View *v = &views[k];
    ShadowDesc *d0 = &desc[pool_index((void *)v->root0)], *d1 = &desc[pool_index((void *)v->root1)];
    for (int n = 0; n < 256; n++) {
        u64 *r0 = (u64 *)v->root0 + n, *r1 = (u64 *)v->root1 + 256 + n;
        if (*r0)
            zap_entry(r0, d0);
        if (*r1)
            zap_entry(r1, d1);
    }
    __asm__ volatile("dsb ishst\n tlbi aside1is, %0\n dsb ish\n isb" : : "r"((u64)view_asid(k) << 48));
    reset_all_return_stacks();
}

// The stack grows down from the top of this vCPU's slot toward its MonCpu, with nothing between. Going past would write over this vCPU's own state and show up as anything at all.
static inline void stack_check(void) {
    u64 sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    u64 used = (u64)me + CTX_SLOT - sp;
    if (used > c->stat_stack_deepest) {
        c->stat_stack_deepest = used;
        if (used > CTX_SLOT - sizeof(MonCpu) - 4096)
            stop(STOP_MONITOR_FAULT, 0, 0x57ACC, sp, used);
    }
}

static void apic_timer_check(void);
static void apic_merge_host(void);
static u32 apic_ready_vector(void);
static void sync_host_irq(bool can_acknowledge);

static u64 translate_here(u64 rip, u64 site, u32 kind, bool single) {
    stack_check();
    u32 attempts = 0;
    bool no_busy = false;
again:;
    View *v = view_current();
    if (!single) {
        u64 hit = view_lookup(rip);
        if (hit && *(u32 *)hit != 0) {
            bool far_site = false;
            if (site && kind) {
                i64 d = ((i64)hit - (i64)site) >> 2;
                if (d < -(1 << 25) || d >= (1 << 25))
                    far_site = true;
            }
            if (!far_site) {
                if (site && kind)
                    link_here(site, kind, hit);
                return hit;
            }
        }
        // Lock-free fast path targeting an already-validated shared kernel PML4 or shared 1 GB user directory
        // in this view: avoids x86_walk() and mon_lock() for both direct links and indirect/return lookups.
        if (!c->tr_flushed) {
            u32 fast_key = 0;
            if (c->cpl == 0 && (rip >> 47) && c->kern_pml4_active) {
                u32 pml4 = (u32)((rip >> 39) & 0x1ff);
                for (u32 s = 0; s < 4; s++) {
                    if (c->kern_pml4_idx[s] == pml4) {
                        fast_key = c->kern_pml4_key[s];
                        break;
                    }
                }
            } else if (c->cpl == 3 && !c->compat && c->shared_slot_active && engine_shared_user_address(rip)) {
                fast_key = c->shared_slot_key[(rip - SHARED_USER_BASE) >> 30];
            }
            if (!fast_key && c->cpl == 3 && !c->compat && c->shared_pt_epoch && engine_shared_user_pt_address(rip)) {
                u32 slot2m = (u32)((rip - SHARED_USER_BASE) >> 21);
                u64 entry = c->shared_pt_cache[slot2m & 255u];
                if ((u32)(entry >> 32) == ((c->shared_pt_epoch << 14) | slot2m))
                    fast_key = (u32)entry;
            }
            if (fast_key) {
                u64 arm = shared_hash_lookup(fast_key, rip);
                if (arm && *(u32 *)arm != 0 && *(u32 *)arm != (0xD4000001u | SVC_DEAD << 5)) {
                    if (!site || !kind)
                        return arm;
                    i64 d = ((i64)arm - (i64)site) >> 2;
                    if (d >= -(1 << 25) && d < (1 << 25)) {
                        link_here(site, kind, arm);
                        return arm;
                    }
                }
            }
        }
        if (!site && !kind)
            kind = SVC_LOOKUP_MISS;
    }
    Walk w = x86_walk(c->cr3, rip, 16 | (c->cpl == 3 ? 4 : 0), true);
    if (!w.ok) {
        if (w.fault_err == ~0u) {
            if (!c->model_kernel)
                shim_fault(13, 0, rip, rip);
            raise_gp(0, rip);
        } else
            raise_pf(rip, w.fault_err, rip);
        return c->elr;
    }
    if (c->hybrid && !is_ram(w.gpa))
        stop(STOP_FALLBACK, rip, FB_FETCH_NOT_RAM, w.gpa, 0);
    int shared = -1;
    bool need_shared_row = false;
    bool take_pre_lock = false;
    if (!single && c->share_user) {
        bool compat_shared = c->compat && engine_shared_compat_address(rip) && w.leaf_level <= 0;
        bool user64_shared = !c->compat && c->cpl == 3 && engine_shared_user_address(rip) && w.leaf_level <= 1;
        bool kern64_shared = !c->compat && c->cpl == 0 && (rip >> 47);
        if (compat_shared) {
            take_pre_lock = true;
        } else if (kern64_shared) {
            if (!c->tr_flushed) {
                u32 dk = 0x40000000u | (u32)((w.read[3] >> 12) & 0x3FFFFFFFu);
                u64 arm = shared_hash_lookup(dk, rip);
                if (arm && *(u32 *)arm != 0 && *(u32 *)arm != (0xD4000001u | SVC_DEAD << 5))
                    take_pre_lock = true;
            }
        } else if (user64_shared) {
            u64 directory = w.read[2] & X_ADDR;
            u64 pt_dir = (w.leaf_level == 0 && engine_shared_user_pt_address(rip)) ? engine_shared_user_pt_domain(rip, w.read[1] & X_ADDR) : 0;
            u32 nd = __atomic_load_n(&c0->shared_dir_count, __ATOMIC_ACQUIRE);
            u32 reg_dk = 0;
            for (u32 d = 0; d < nd; d++) {
                u64 sd = c0->shared_dirs[d];
                if (sd == directory) {
                    reg_dk = 0x40000000u | (u32)((directory >> 12) & 0x3FFFFFFFu);
                    break;
                }
                if (pt_dir && sd == pt_dir)
                    reg_dk = 0xC0000000u | d;
            }
            if (!reg_dk) {
                take_pre_lock = true;
            } else {
                need_shared_row = true;
                if (!c->tr_flushed) {
                    u64 arm = shared_hash_lookup(reg_dk, rip);
                    if (arm && *(u32 *)arm != 0 && *(u32 *)arm != (0xD4000001u | SVC_DEAD << 5))
                        take_pre_lock = true;
                }
            }
        }
    }
    if (take_pre_lock) {
        mon_lock();
        me->lock_site = 2;
        shared = shared_row(&w, v, rip);
        need_shared_row = false;
        if (!c->tr_flushed) {
            u32 domain_key = 0;
            bool is_kern_shared = false;
            bool is_l2_user = false;
            if (c->share_user && c->cpl == 0 && (rip >> 47)) {
                domain_key = 0x40000000u | (u32)((w.read[3] >> 12) & 0x3FFFFFFFu);
                is_kern_shared = true;
            } else if (shared >= 0) {
                u64 sdir = shared_seen[shared].directory;
                if (sdir & (SHARED_COMPAT_TAG | SHARED_USER_PT_TAG)) {
                    for (u32 d = 0; d < c0->shared_dir_count; d++) {
                        if (c0->shared_dirs[d] == sdir) {
                            domain_key = 0xC0000000u | d;
                            break;
                        }
                    }
                } else {
                    domain_key = 0x40000000u | (u32)((sdir >> 12) & 0x3FFFFFFFu);
                    is_l2_user = true;
                }
            }
            if (domain_key) {
                u64 arm = shared_hash_lookup(domain_key, rip);
                if (arm && *(u32 *)arm != 0 && *(u32 *)arm != (0xD4000001u | SVC_DEAD << 5)) {
                    bool far_site = false;
                    if (site) {
                        i64 d = ((i64)arm - (i64)site) >> 2;
                        if (d < -(1 << 25) || d >= (1 << 25))
                            far_site = true;
                    }
                    if (!far_site) {
                        bool el0_cached = false;
                        if (is_kern_shared) {
                            el0_cached = view_kern_pml4_set(v, (u32)((rip >> 39) & 0x1ff), domain_key);
                        } else if (is_l2_user) {
                            view_shared_slot_set(v, (u32)((rip - SHARED_USER_BASE) >> 30), domain_key);
                            el0_cached = true;
                        } else if (shared >= 0 && engine_shared_is_user_pt_domain(shared_seen[shared].directory)) {
                            view_shared_pt_set(v, rip, domain_key);
                            el0_cached = true;
                        }
                        // For SVC_LOOKUP_MISS (site == 0), only skip HC_TRANSLATE when EL0 _stub_lookup_shared
                        // will hit on subsequent indirect calls/returns; otherwise let HC_TRANSLATE populate v->hash_va.
                        if (site || el0_cached) {
                            pool_reclaim();
                            track_root(v, rip, &w);
                            int track_lvl = is_kern_shared ? 2 : (is_l2_user ? 1 : 0);
                            shadow_slot(v, rip, &w, track_lvl, 0);
                            v->sees_shared = 1;
                            mon_unlock();
                            if (site)
                                link_here(site, kind, arm);
                            return arm;
                        }
                    }
                }
            }
        }
        mon_unlock();
    }
    if (!single && is_ram(w.gpa)) {
        u64 fgpa = w.gpa & ~0xfffULL;
        if (!(__atomic_load_n(&page_info[fgpa >> 12], __ATOMIC_ACQUIRE) & PI_CODE)) {
            mon_lock();
            me->lock_site = 3;
            bool held_by_peer = false;
            for (u32 cpu = 0; smp && cpu < c0->vcpu_count; cpu++) {
                MonCpu *m = (MonCpu *)(PRIV_VA + OFF_MON_CPU + cpu * CTX_SLOT);
                if (m != me && __atomic_load_n(&m->smc_held, __ATOMIC_ACQUIRE) == fgpa + 1) {
                    held_by_peer = true;
                    break;
                }
            }
            if (!held_by_peer && !(page_info[fgpa >> 12] & PI_CODE)) {
                pool_reclaim();
                write_protect_frame(fgpa);
                __atomic_store_n(&page_info[fgpa >> 12], page_info[fgpa >> 12] | PI_CODE, __ATOMIC_RELEASE);
            }
            mon_unlock();
        }
    }
    c->req_a[0] = c->view;
    c->req_a[1] = rip;
    c->req_a[2] = site;
    c->req_a[3] = kind;
    // rip is an x86 boundary with all state in place: while another vCPU holds the translator, an interrupt may be
    // taken here instead of waiting for it, and the instruction asks again on return.
    bool may_busy = c->hybrid && smp && !single && !no_busy && (c->rflags_sys & RF_IF) && rip != c->irq_shadow_rip;
    c->req_a[4] = (u64)single | (may_busy ? 2 : 0);
    c->req_a[5] = c->cr3;
    hostcall(HC_TRANSLATE);
    if (may_busy && c->req_r[3] == TR_BUSY && !c->req_r[0] && !c->req_r[1]) {
        apic_merge_host();
        apic_timer_check();
        if (__atomic_load_n(&c->irq_line, __ATOMIC_ACQUIRE) && !c->irq_pending)
            sync_host_irq(true);
        u32 vector = apic_ready_vector();
        if (vector || c->irq_pending) {
            irq_deliver_now(rip, vector);
            mon_restart();
        }
        no_busy = true; // nothing to take after all: wait for the translator this time
        goto again;
    }
    u64 fault = c->req_r[1];
    if (fault) {
        if (!c->model_kernel)
            shim_fault(14, 0x10, rip, fault - 1);
        Walk f = x86_walk(c->cr3, fault - 1, 16 | (c->cpl == 3 ? 4 : 0), false);
        if (c->hybrid && f.ok) // mapped, but the rest of the instruction is not in RAM
            stop(STOP_FALLBACK, rip, FB_FETCH_NOT_RAM, f.gpa, 0);
        raise_pf(fault - 1, f.fault_err, rip);
        return c->elr;
    }
    if (c->tr_flushed) {
        c->tr_flushed = 0;
        code_cache_reset = true;
        reset_all_return_stacks();
    }
    if (single)
        return c->req_r[0]; // runs once and stays unregistered: nothing to protect, and its page must stay writable
    if (c->req_r[0] && !c->req_r[3] && !need_shared_row && (c->req_r[2] & 1)) {
        u64 fgpa = c->req_r[2] & ~1ULL;
        u64 fva = rip & ~0xfffULL;
        if (me->last_x_view == c->view + 1 && me->last_x_va == fva && me->last_x_gpa == fgpa &&
            (__atomic_load_n(&page_info[fgpa >> 12], __ATOMIC_ACQUIRE) & PI_CODE) &&
            __atomic_load_n(&pt_write_seq, __ATOMIC_ACQUIRE) == me->last_x_pt_seq &&
            __atomic_load_n(&shadow_evict_seq, __ATOMIC_ACQUIRE) == me->last_x_evict_seq)
            return c->req_r[0];
    }
    mon_lock();
    me->lock_site = 3;
    // A vCPU writing a code frame gets to finish first. Otherwise another calling into that frame translates and protects it again before the one-off store runs, and the
    // store faults for ever. It lets go at its next monitor entry, one instruction away, so this is short and needs nothing from here.
    for (u32 cpu = 0; smp && cpu < c0->vcpu_count; cpu++) {
        MonCpu *m = (MonCpu *)(PRIV_VA + OFF_MON_CPU + cpu * CTX_SLOT);
        u64 held = __atomic_load_n(&m->smc_held, __ATOMIC_ACQUIRE);
        if (m != me && held && (held == (c->req_r[2] & ~1ULL) + 1 || held == (c->req_r[3] & ~1ULL) + 1)) {
            mon_unlock();
            __asm__ volatile("yield");
            if (c->stop_requested) // that vCPU may itself be waiting for this one to leave the code cache, which it can do here
                hostcall(HC_PARK);
            if (c->tr_flushed) { // and what the host translated above went with it
                c->tr_flushed = 0;
                code_cache_reset = true;
                reset_all_return_stacks();
                site = 0;
                kind = 0;
                goto again;
            }
            mon_lock();
            cpu = ~0u; // and look at them all again
        }
    }
    pool_reclaim();
    bool newly_code = false;
    // Every frame code was read from is write-protected, so a later store invalidates it, and every page-table entry on the
    // way is tracked by marking the leaf slot.
    for (int i = 2; i < 4; i++) {
        u64 fr = c->req_r[i];
        if (!(fr & 1))
            continue;
        u64 gpa = fr & ~1ULL;
        if (!(page_info[gpa >> 12] & PI_CODE)) {
            write_protect_frame(gpa); // then the mark: the translator reads a frame only once it sees that
            __atomic_store_n(&page_info[gpa >> 12], page_info[gpa >> 12] | PI_CODE, __ATOMIC_RELEASE);
            newly_code = true;
        }
    }
    if (!c->req_r[0]) { // the host refused until the frame was protected, which it is now
        mon_unlock();
        if (++attempts >= 8) { // a writer keeps opening it: one instruction from a one-off block is progress
            single = true;
            site = 0;
            kind = 0;
        }
        goto again;
    }
    if (need_shared_row) {
        shared = shared_row(&w, v, rip);
        need_shared_row = false;
    }
    track_root(v, rip, &w);
    if (shared >= 0) { // this view just needs its own path down to the shared directory/PT slot, so a change above it reaches zap_entry
        u64 sdir = shared_seen[shared].directory;
        bool is_l2_user = !(sdir & (SHARED_COMPAT_TAG | SHARED_USER_PT_TAG));
        int track_lvl = is_l2_user ? 1 : 0;
        shadow_slot(v, rip, &w, track_lvl, 0);
        v->sees_shared = 1;
        shared_mark(shared, rip, v);
        if (c->req_r[3])
            shared_mark(shared, (rip & ~0xfffULL) + 4096, v);
        if (is_l2_user) {
            view_shared_slot_set(v, (u32)((rip - SHARED_USER_BASE) >> 30),
                0x40000000u | (u32)((sdir >> 12) & 0x3FFFFFFFu));
        } else if (engine_shared_is_user_pt_domain(sdir)) {
            for (u32 d = 0; d < c0->shared_dir_count; d++) {
                if (c0->shared_dirs[d] == sdir) {
                    view_shared_pt_set(v, rip, 0xC0000000u | d);
                    break;
                }
            }
        }
    } else if (c->share_user && c->cpl == 0 && (rip >> 47)) {
        // As for a shared user domain: only the keeper's marks kill, as this view may well be a process about to exit, which would take the kernel's translations with it.
        shadow_slot(v, rip, &w, 2, 0);
        v->sees_shared = 1;
        View *keeper = domain_keeper(w.read[3] & X_ADDR, v);
        mark_x_slot(shadow_slot(keeper, rip, &w, 0, 0));
        if (c->req_r[3]) {
            u64 next = (rip & ~0xfffULL) + 4096;
            Walk w2 = x86_walk(c->cr3, next, 0, false);
            if (w2.ok)
                mark_x_slot(shadow_slot(keeper, next, &w2, 0, 0));
        }
        view_kern_pml4_set(v, (u32)((rip >> 39) & 0x1ff),
            0x40000000u | (u32)((w.read[3] >> 12) & 0x3FFFFFFFu));
    } else {
        mark_x_slot(shadow_slot(v, rip, &w, 0, 0));
        if (c->cpl == 0 && (rip >> 47)) { // shared with other views: the domain's keeper must see writes to this mapping too
            View *keeper = domain_keeper(w.read[3] & X_ADDR, v);
            if (keeper != v)
                mark_x_slot(shadow_slot(keeper, rip, &w, 0, 0));
        }
        if (c->req_r[3]) { // a straddling instruction: a change to the next page's mapping must invalidate this block as well
            u64 next = (rip & ~0xfffULL) + 4096;
            Walk w2 = x86_walk(c->cr3, next, 0, false);
            if (w2.ok)
                mark_x_slot(shadow_slot(v, next, &w2, 0, 0));
        }
    }
    if (smp) {
        // The host read tables with nothing protecting them, and a frame's mark may have gone since. From here a store or remap finds this block, and anything earlier
        // shows now: look again, and if it moved or the frame needed marking again, what was translated may be stale.
        Walk now = x86_walk(c->cr3, rip, 16 | (c->cpl == 3 ? 4 : 0), true);
        bool moved = !now.ok || (now.gpa & ~0xfffULL) != (c->req_r[2] & ~1ULL);
        if (c->req_r[3]) { // a block that runs onto the next page
            Walk next = x86_walk(c->cr3, (rip & ~0xfffULL) + 4096, 16 | (c->cpl == 3 ? 4 : 0), false);
            moved = moved || !next.ok || (next.gpa & ~0xfffULL) != (c->req_r[3] & ~1ULL);
        }
        if (newly_code || moved) {
            u64 r2 = c->req_r[2], r3 = c->req_r[3];
            mon_unlock();
            c->req_a[1] = KILL_STORE;
            c->req_a[0] = r2 & ~1ULL;
            hostcall(HC_SMC);
            if (r3 & 1) {
                c->req_a[0] = r3 & ~1ULL;
                hostcall(HC_SMC);
            }
            reset_all_return_stacks();
            // Over again, unless another vCPU keeps storing to this frame, as with code and busy data on one page. Then one instruction, from a one-off block no store can take
            // away, is progress however often that happens.
            site = 0;
            kind = 0;
            single = ++attempts >= 8;
            goto again;
        }
    }
    if (!c->req_r[3] && (c->req_r[2] & 1)) {
        me->last_x_view = c->view + 1;
        me->last_x_va = rip & ~0xfffULL;
        me->last_x_gpa = c->req_r[2] & ~1ULL;
        me->last_x_pt_seq = __atomic_load_n(&pt_write_seq, __ATOMIC_ACQUIRE);
        me->last_x_evict_seq = __atomic_load_n(&shadow_evict_seq, __ATOMIC_ACQUIRE);
    }
    mon_unlock();
    return c->req_r[0];
}

// ---- Page-table writes ----


static inline void mmu_xmark_zap(u64 old, u32 view) {
    if (c->profile_mmu_observations && zap_why < KILL_KINDS)
        c->stat_mmu_xmark_zaps[zap_why * 4 + (views[view].keeper != 0) * 2 + (old & 1)]++;
}

static void inv_batch_flush(void) {
    if (!c->inv_count)
        return;
    hostcall(HC_VIEW_INVALIDATE_BATCH);
    c->inv_count = 0;
    reset_all_return_stacks();
}

static void inv_batch_queue(u32 view, u64 va, u32 why, bool unmoved, bool keeper) {
    u32 n = c->inv_count;
    if (n >= INV_BATCH_MAX) {
        inv_batch_flush();
        n = 0;
    }
    c->inv_va[n] = va;
    c->inv_meta[n] = (u64)(view & 0xffffu) | ((u64)(why & 0xffu) << 16) | ((u64)(unmoved ? 1u : 0u) << 24) | ((u64)(keeper ? 1u : 0u) << 25);
    c->inv_count = n + 1;
}

static void zap_entry(u64 *e, const ShadowDesc *d) {
    u64 v = *e;
    if (!v)
        return;
    *e = 0;
    if (d->level == 0) {
        u64 va = pte_va(e, d);
        if (v & 1) {
            if ((v & AP_RO) == AP_RW && (v & PTE_ADDR) < c->ram_size)
                rmap_remove(v & PTE_ADDR, e);
            if (!evicting && !me->batch_tlbi) {
                if (me->batch_tlbi_va) {
                    if (!me->batch_tlbi_va_dirty) {
                        __asm__ volatile("dsb ishst" : : : "memory");
                        me->batch_tlbi_va_dirty = true;
                    }
                    u64 op = ((u64)view_tlbi_asid(d->view) << 48) | ((va >> 12) & ((1ULL << 44) - 1));
                    tlbi_issue(op);
                } else {
                    tlbi_va(view_tlbi_asid(d->view), va);
                }
            }
        }
        if (v & PTE_X_MARK) {
            desc[pool_index(e)].xmark_count--;
            __atomic_fetch_add(&shadow_evict_seq, 1, __ATOMIC_RELEASE);
            if (!evicting) {
                mmu_xmark_zap(v, d->view);
                bool unmoved = false;
                if ((v & 1) && zap_why == KILL_PT_FLOOD) {
                    walk_any_tables = true;
                    Walk now = x86_walk(views[d->view].cr3, va, 0, false);
                    walk_any_tables = false;
                    unmoved = now.ok && (now.gpa & ~0xfffULL) == (v & PTE_ADDR);
                }
                bool keeper = views[d->view].keeper || !c->share_user;
                if (me->batch_inv || (smp && me->lock_depth)) {
                    inv_batch_queue(d->view, va, zap_why, unmoved, keeper);
                } else {
                    c->req_a[0] = d->view;
                    c->req_a[1] = va;
                    c->req_a[2] = zap_why;
                    c->req_a[3] = unmoved;
                    c->req_a[4] = keeper;
                    hostcall(HC_VIEW_INVALIDATE_VA);
                    reset_all_return_stacks();
                }
            }
        }
    } else if (v & 1) {
        bool kernel_slot = d->level == 3 && (((u64)e & 0xfff) >> 3) >= 256;
        bool compat_parent = false;
        // Follow the actual shared-table edge, not every low-address parent
        // mutation. XNU's based copy windows change unrelated kernel mappings
        // constantly; forgetting all translations there defeats kernel sharing.
        // Higher-level removal visits these level-1 edges through zap_table.
        if (d->level == 1 && views[d->view].sees_shared && !evicting &&
            (views[d->view].cpl & 4) && pte_va(e, d) < (1ULL << 32)) {
            const ShadowDesc *child = &desc[pool_index((void *)IPA_TO_VA(v & PTE_ADDR))];
            u64 domain = engine_shared_compat_domain(pte_va(e, d), child->guest_table);
            if (!(views[d->view].cpl & 3))
                domain |= SHARED_COMPAT_KERNEL;
            for (u32 i = 0; i < c0->shared_dir_count; i++) {
                if (c0->shared_dirs[i] == domain) {
                    compat_parent = true;
                    break;
                }
            }
        }
        bool user_pt_parent = false;
        if (d->level == 1 && views[d->view].sees_shared && !evicting &&
            !(views[d->view].cpl & 4) && (views[d->view].cpl & 3) == 3) {
            u64 sva = pte_va(e, d);
            if (sva >= SHARED_USER_BASE && sva < SHARED_USER_END) {
                const ShadowDesc *child = &desc[pool_index((void *)IPA_TO_VA(v & PTE_ADDR))];
                u64 domain = engine_shared_user_pt_domain(sva, child->guest_table);
                for (u32 i = 0; i < c0->shared_dir_count; i++) {
                    if (c0->shared_dirs[i] == domain) {
                        user_pt_parent = true;
                        break;
                    }
                }
            }
        }
        bool user_shared_slot = false;
        if (d->level == 2) {
            u64 sva = pte_va(e, d);
            if (sva >= SHARED_USER_BASE && sva < SHARED_USER_END) {
                u32 sidx = (u32)((sva - SHARED_USER_BASE) >> 30);
                user_shared_slot = (sidx < 32) ? ((views[d->view].shared_slot_mask & (1u << sidx)) != 0) : true;
            }
        }
        if ((kernel_slot || compat_parent || user_pt_parent || user_shared_slot) && views[d->view].sees_shared && !evicting) { // what its lookups mean may have changed
            views[d->view].sees_shared = 0;
            view_shared_slots_clear(d->view);
            __atomic_fetch_add(&shadow_evict_seq, 1, __ATOMIC_RELEASE);
            if (smp && me->lock_depth && me->pending_forget_count < 8) {
                bool dup = false;
                for (u32 k = 0; k < me->pending_forget_count; k++)
                    if (me->pending_forgets[k] == d->view) {
                        dup = true;
                        break;
                    }
                if (!dup)
                    me->pending_forgets[me->pending_forget_count++] = d->view;
            } else {
                c->req_a[0] = d->view;
                hostcall(HC_VIEW_FORGET);
            }
            // Reset return stack only for the affected view instead of all 512 views across all vCPUs.
            u32 ngen = __atomic_add_fetch(&views[d->view].rs_gen, 1, __ATOMIC_RELEASE);
            if (d->view == c->view) {
                c->x[R_RS] = c->rs_top;
                me->rs_saved[d->view] = c->rs_top;
                me->rs_gen_seen[d->view] = ngen;
            }
        }
        u32 child = pool_index((void *)IPA_TO_VA(v & PTE_ADDR));
        if (desc[child].view == KV && d->view != KV) { // the view lets go of a shared kernel table, which other views still use
            if (!evicting)
                tlbi_asid_all(view_asid(d->view));
            return;
        }
        zap_table(child);
    }
}

static void zap_table(u32 idx) {
    LOCK_REQUIRED();
    bool prev_batch = me->batch_tlbi;
    bool prev_inv = me->batch_inv;
    me->batch_tlbi = true;
    me->batch_inv = true;
    ShadowDesc *d = &desc[idx];
    if (!prev_batch && !evicting) {
        // The parent slot pointing here is already zeroed under mon_lock.
        // Flush the view's TLB and walk caches across all cores BEFORE clearing
        // children or recycling pages onto pool_free_head (which writes non-zero
        // freelist links into t[0]).
        tlbi_asid_all(view_tlbi_asid(d->view));
    }
    u64 *t = pool_page(idx);
    if (d->level == 3) {
        for (int i = 0; i < 512; i++) {
            if ((u64)i == ((PRIV_VA >> 39) & 0x1ff))
                continue; // the private slots of a root are not shadows
            if ((u64)i == ((RAM_ALIAS_VA >> 39) & 0x1ff))
                continue;
            if (t[i])
                zap_entry(&t[i], d);
        }
    } else if (d->level == 0) {
        if (evicting) {
            // pool_alloc() zeroes every recycled page; skip leaf tables with zero live rmap entries completely.
            if (d->rw_count) {
                for (int i = 0; i < 512 && d->rw_count; i += 4) {
                    if ((t[i] | t[i + 1] | t[i + 2] | t[i + 3]) == 0)
                        continue;
                    for (int k = 0; k < 4; k++) {
                        u64 v = t[i + k];
                        if ((v & 1) && (v & AP_RO) == AP_RW && (v & PTE_ADDR) < c->ram_size)
                            rmap_remove(v & PTE_ADDR, &t[i + k]);
                    }
                }
            }
        } else if (d->rw_count || d->xmark_count) {
            // Already flushed TLB via tlbi aside1is above and pool_alloc() zeroes on reuse:
            // skip leaf tables with neither live rmap entries nor PTE_X_MARKs completely.
            for (int i = 0; i < 512 && (d->rw_count || d->xmark_count); i += 4) {
                if ((t[i] | t[i + 1] | t[i + 2] | t[i + 3]) == 0)
                    continue;
                if (t[i])
                    zap_entry(&t[i], d);
                if (t[i + 1])
                    zap_entry(&t[i + 1], d);
                if (t[i + 2])
                    zap_entry(&t[i + 2], d);
                if (t[i + 3])
                    zap_entry(&t[i + 3], d);
            }
        }
    } else {
        for (int i = 0; i < 512; i += 4) {
            if ((t[i] | t[i + 1] | t[i + 2] | t[i + 3]) == 0)
                continue;
            if (t[i])
                zap_entry(&t[i], d);
            if (t[i + 1])
                zap_entry(&t[i + 1], d);
            if (t[i + 2])
                zap_entry(&t[i + 2], d);
            if (t[i + 3])
                zap_entry(&t[i + 3], d);
        }
    }
    me->batch_tlbi = prev_batch;
    me->batch_inv = prev_inv;
    if (!prev_inv && (!smp || !me->lock_depth))
        inv_batch_flush();
    if (d->guest_table != ~0ULL && d->guest_table < c->ram_size) {
        u32 fr = (u32)(d->guest_table >> 12);
        if (d->prev_mirror)
            desc[d->prev_mirror - 1].next_mirror = d->next_mirror;
        else if (mirror_head[fr] == idx + 1)
            mirror_head[fr] = d->next_mirror;
        if (d->next_mirror)
            desc[d->next_mirror - 1].prev_mirror = d->prev_mirror;
        d->next_mirror = 0;
        d->prev_mirror = 0;
    }

    *(u32 *)t = pool_free_head;
    pool_free_head = idx + 1;
    pool_free_count++;
}

// A guest wrote a tracked table: drop every shadow entry that mirrors the slot. The next access refaults and refills.
// A frame written many times with no walk through it in between has stopped being a page table (a freed one reused as data, say). Unshadow
// it, or every store to it would trap for as long as the frame lives.
#define PT_FLOOD_WRITES 64
static inline bool pt_flood_decision(ShadowDesc *d, bool nobody_home) {
    if (!(d->level < 3 && d->parent))
        return false;
    bool has_code = c->hybrid && d->level == 0 && d->xmark_count > 0;
    u32 max_writes = has_code ? 128u : PT_FLOOD_WRITES;
    bool threshold = ++d->writes > max_writes;
    if (c->keeper_inactive_guard && nobody_home && views[d->view].keeper) {
        if (!threshold) {
            c->stat_keeper_inactive_suppressed++;
            return false; // Keep tracking: the caller still zaps the written slot, including all affected execute marks.
        }
        c->stat_keeper_inactive_threshold_fallbacks++;
    }
    u32 nh_limit = has_code ? 32u : c->nobody_home_flood_writes;
    if (nobody_home && !views[d->view].keeper && nh_limit && d->writes <= nh_limit)
        return false;
    if (!(threshold || nobody_home))
        return false;
    if (c->profile_mmu_observations) {
        u32 cause = threshold ? (nobody_home ? 2 : 0) : 1;
        c->stat_mmu_flood_decisions[cause * 2 + (views[d->view].keeper != 0)]++;
    }
    return true;
}

// Mac OS X 10.4's pmap_clear_4GB_pagezero clears the four directory entries through which a 64-bit process's tables map
// the kernel, while it still runs on those tables, and only then loads the kernel's CR3. A real CPU carries on from its
// TLB until that CR3 write; this shadow follows every table store at once, so the kernel lost its own stack and the
// fault that followed ended in a triple fault. So when a vCPU in a 32-bit kernel (compatibility mode, CPL 0) clears a
// present page-directory-pointer entry (1 GB) of the address space it is in, it keeps that entry, for its own walks and
// in its own view, until its next CR0, CR3 or CR4 write, its next INVLPG or INVPCID, or until the slot is written
// again. Other address spaces drop it at once. Only that level: Leopard's 32-bit kernel clears page-directory entries
// whenever it frees a page table and flushes them with INVLPG or on another vCPU, and keeping those let processes read
// freed tables (mktemp, syslogd and automount died with SIGBUS in dyld on the first RC5 boot of Leopard 3).
static void pt_retain_forget(u64 gpa_slot) {
    for (u32 k = 0; k < me->retain_n; k++)
        if (me->retain_slot[k] == gpa_slot) {
            me->retain_n--;
            me->retain_slot[k] = me->retain_slot[me->retain_n];
            me->retain_val[k] = me->retain_val[me->retain_n];
            return;
        }
}
static bool pt_retain_begin(u64 gpa_slot) {
    bool known = me->pt_old_valid;
    u64 old = me->pt_old;
    me->pt_old_valid = false;
    if (me->retain_n)
        pt_retain_forget(gpa_slot);
    if (!known || !c->hybrid || !c->compat || c->cpl != 0 || !(old & X_P) || (old & X_PS) || !is_ram(gpa_slot))
        return false;
    if (__atomic_load_n((u64 *)RAM(gpa_slot), __ATOMIC_RELAXED) & X_P)
        return false;
    u64 root = c->cr3 & X_ADDR;
    if (me->retain_n == 4 || (me->retain_n && me->retain_cr3 != root))
        return false;
    u32 fr = (u32)(gpa_slot >> 12), i = (u32)((gpa_slot & 0xfff) >> 3);
    bool mine = false;
    for (u32 it = mirror_head[fr]; it && !mine; it = desc[it - 1].next_mirror)
        mine = desc[it - 1].view == c->view && desc[it - 1].level == 2 && (pool_page(it - 1)[i] & 1);
    if (!mine)
        return false;
    me->retain_cr3 = root;
    me->retain_slot[me->retain_n] = gpa_slot;
    me->retain_val[me->retain_n++] = old;
    return true;
}
static void pt_slot_changed(u64 gpa_slot);
// The CR0, CR3 or CR4 write, or the INVLPG, that ends what a TLB would have kept.
static void pt_retain_release(void) {
    if (!me->retain_n)
        return;
    u64 slots[4];
    u32 n = me->retain_n;
    for (u32 k = 0; k < n; k++)
        slots[k] = me->retain_slot[k];
    me->retain_n = 0;
    mon_lock();
    for (u32 k = 0; k < n; k++)
        pt_slot_changed(slots[k]);
    mon_unlock();
}

static void root_untrack(u32 fr) {
    for (u32 it = mirror_head[fr]; it; it = desc[it - 1].next_mirror)
        if (desc[it - 1].level != 3)
            return;
    zap_why = KILL_PT_FLOOD;
    for (u32 it = mirror_head[fr]; it; it = desc[it - 1].next_mirror) {
        u64 *t = pool_page(it - 1);
        for (u32 i = 0; i < 512; i++)
            if (t[i] && i != ((PRIV_VA >> 39) & 0x1ff) && i != ((RAM_ALIAS_VA >> 39) & 0x1ff))
                zap_entry(&t[i], &desc[it - 1]);
        desc[it - 1].writes = 0;
    }
    zap_why = KILL_PT_LEAF;
    c->stat_pt_unshadow++;
    page_info[fr] &= ~PI_PT;
}

static void pt_slot_changed_impl(u64 gpa_slot, bool same64, bool exec_same64) {
    if (!same64)
        __atomic_fetch_add(&pt_write_seq, 1, __ATOMIC_RELEASE);
    bool retain = (me->pt_old_valid || me->retain_n) && pt_retain_begin(gpa_slot);
    u32 fr = (u32)(gpa_slot >> 12), i = (u32)((gpa_slot & 0xfff) >> 3);
    bool prev_tlbi_va = me->batch_tlbi_va;
    bool prev_inv = me->batch_inv;
    me->batch_tlbi_va = true;
    me->batch_inv = true;
    zap_why = KILL_PT_LEAF;
    for (u32 it = mirror_head[fr], next; it; it = next) {
        ShadowDesc *d = &desc[it - 1];
        u64 *t = pool_page(it - 1);
        next = d->next_mirror;
        if (retain && d->view == c->view)
            continue;
        if (d->level == 0 && t[i] && exec_same64 && (t[i] & PTE_X_MARK) && c->hybrid) {
            u64 v = t[i];
            t[i] = PTE_X_MARK;
            if (v & 1) {
                if ((v & AP_RO) == AP_RW && (v & PTE_ADDR) < c->ram_size)
                    rmap_remove(v & PTE_ADDR, &t[i]);
                if (!me->batch_tlbi_va_dirty) {
                    __asm__ volatile("dsb ishst" : : : "memory");
                    me->batch_tlbi_va_dirty = true;
                }
                u64 op = ((u64)view_tlbi_asid(d->view) << 48) | ((pte_va(&t[i], d) >> 12) & ((1ULL << 44) - 1));
                tlbi_issue(op);
            }
            continue;
        }
        // A user table of an address space no vCPU is in: it is being torn down or its frame reused, and every store would trap. It refills if that address space ever runs.
        bool nobody_home = d->view != c->view && d->va_base >> 47 == 0 && !view_pinned(d->view);
        if (pt_flood_decision(d, nobody_home)) {
            u64 *parent = d->parent;
            ShadowDesc pd = desc[pool_index(parent)];
            c->stat_pt_unshadow++;
            zap_why = KILL_PT_FLOOD;
            zap_entry(parent, &pd); // zap_table already broadcasts tlbi aside1is for d->view
            zap_why = KILL_PT_LEAF;
            next = mirror_head[fr]; // the list changed; anything still on it restarts, each has a bounded counter
            if (!next)
                page_info[fr] &= ~PI_PT;
            continue;
        }
        if (d->level == 3) {
            View *v = &views[d->view];
            // The user half of a root going to zero with nobody in it: the address space is gone and its frame is being cleared, one trap per slot. It rebuilds if it was not gone.
            if (nobody_home && i < 256 && !*(u64 *)RAM((u64)fr << 12 | (u64)i << 3) && !v->keeper) {
                view_drop(d->view);
                zap_why = KILL_PT_LEAF;
                next = mirror_head[fr];
                if (!next)
                    page_info[fr] &= ~PI_PT;
                continue;
            }
            if (++d->writes > PT_FLOOD_WRITES) {
                root_untrack(fr);
                if (!(page_info[fr] & PI_PT))
                    break;
            }
            u64 *r = (i < 256) ? (u64 *)v->root0 : (u64 *)v->root1;
            if (i == ((PRIV_VA >> 39) & 0x1ff) || i == ((RAM_ALIAS_VA >> 39) & 0x1ff))
                continue;
            if (r[i]) {
                ShadowDesc rd = *d;
                rd.level = 3;
                zap_why = KILL_PT_TABLE;
                zap_entry(&r[i], &rd); // zap_table already broadcasts tlbi aside1is for d->view
                zap_why = KILL_PT_LEAF;
            }
            continue;
        }
        if (t[i]) {
            // Only an exact pre-store value returned by the opt-in aligned64
            // atomic exchange supplies this witness. Still run every flood,
            // root-retirement and higher-level action above/as before: repeated
            // identical stores may be a freed table being overwritten as data.
            if (same64 && d->level == 0) {
                c->stat_pte_same64_leaf_skips++;
                if (t[i] & PTE_X_MARK)
                    c->stat_pte_same64_xmark_skips++;
                continue;
            }
            if (exec_same64 && d->level == 0 && (t[i] & PTE_X_MARK)) {
                // Only X_A/X_D/X_RW or software bits changed (e.g., XNU pmap_clear_refmod); the page stays
                // present, executable, with identical X_US and physical frame. Drop only the data shadow PTE
                // and preserve PTE_X_MARK so live code translations survive without HC_VIEW_INVALIDATE_VA.
                u64 v = t[i];
                t[i] = PTE_X_MARK;
                if (v & 1) {
                    if ((v & AP_RO) == AP_RW && (v & PTE_ADDR) < c->ram_size)
                        rmap_remove(v & PTE_ADDR, &t[i]);
                    if (!me->batch_tlbi_va_dirty) {
                        __asm__ volatile("dsb ishst" : : : "memory");
                        me->batch_tlbi_va_dirty = true;
                    }
                    u64 op = ((u64)view_tlbi_asid(d->view) << 48) | ((pte_va(&t[i], d) >> 12) & ((1ULL << 44) - 1));
                    tlbi_issue(op);
                }
                continue;
            }
            bool table = d->level > 0;
            zap_why = table ? KILL_PT_TABLE : KILL_PT_LEAF;
            zap_entry(&t[i], d);
            if (table) {
                c->stat_pt_writes_zap++;
            }
        }
    }
    me->batch_tlbi_va = prev_tlbi_va;
    if (!prev_tlbi_va && me->batch_tlbi_va_dirty) {
        me->batch_tlbi_va_dirty = false;
        __asm__ volatile("dsb ish\n isb" : : : "memory");
    }
    me->batch_inv = prev_inv;
    if (!prev_inv && (!smp || !me->lock_depth))
        inv_batch_flush();
}

// All legacy callers retain their original invalidation and retirement behavior.
static void pt_slot_changed(u64 gpa_slot) { pt_slot_changed_impl(gpa_slot, false, false); }

// ---- ARM load and store decode, for the forms the translator emits ----
typedef struct {
    u8 bytes, rt, rn;
    bool load, sign, sign32, writeback;
    i64 wb_delta;
} ArmAccess;

static bool arm_decode(u32 w, ArmAccess *a) {
    if ((w & 0x3F000000u) != 0x38000000u && (w & 0x3F000000u) != 0x39000000u)
        return false; // bit 26 set is SIMD; pairs and exclusives live elsewhere
    u32 opc = (w >> 22) & 3, size = w >> 30;
    a->bytes = (u8)(1u << size);
    a->rt = w & 31;
    a->rn = (w >> 5) & 31;
    a->load = opc != 0;
    a->sign = opc >= 2;
    a->sign32 = opc == 3;
    a->writeback = false;
    a->wb_delta = 0;
    if (w & (1u << 24))
        return true; // unsigned immediate
    if (w & (1u << 21)) {
        // Atomics share this space with register offset: only option bits 10 = 2 means a register offset.
        return ((w >> 10) & 3) == 2;
    }
    u32 kind = (w >> 10) & 3;
    if (kind == 2)
        return false; // unprivileged forms are never emitted
    if (kind != 0) {
        a->writeback = true;
        a->wb_delta = (i64)(int32_t)(w << 11) >> 23;
    }
    return true;
}

// Finishes an emulated access: load value into the register, writeback, skip the word.
static void arm_finish(const ArmAccess *a, u64 r) {
    if (a->load && a->rt != 31) {
        if (a->sign) {
            u32 bits = a->bytes * 8u;
            r = (u64)((i64)(r << (64 - bits)) >> (64 - bits));
            if (a->sign32)
                r &= 0xffffffffULL;
        }
        c->x[a->rt] = r;
    }
    if (a->writeback)
        c->x[a->rn] += (u64)a->wb_delta;
    c->elr += 4;
}

// When only the second page refuses a split access, FAR is that page's start, so FAR can't say whether an access is split: work out its real address.
static u64 arm_address(u32 w, const ArmAccess *a) {
    u64 ea = c->x[a->rn]; // rn is never sp: the translator reaches guest memory through general registers
    if (w & (1u << 24)) {
        ea += (u64)((w >> 10) & 0xfff) << (w >> 30);
    } else if (w & (1u << 21)) {
        u32 rm = (w >> 16) & 31, option = (w >> 13) & 7;
        u64 off = rm == 31 ? 0 : c->x[rm];
        if (option == 2)
            off = (u32)off;
        else if (option == 6)
            off = (u64)(i64)(int32_t)off;
        ea += (w & (1u << 12)) ? off << (w >> 30) : off;
    } else if (((w >> 10) & 3) != 1) { // post-index accesses the base as it stands
        ea += (u64)((i64)(int32_t)(w << 11) >> 23);
    }
    return ea;
}
static bool arm_splits(u64 ea, const ArmAccess *a) { return (ea & 0xfff) + a->bytes > 4096; }

static bool is_ram(u64 gpa);
static void pt_slot_changed(u64 gpa);

// A store across a page boundary with a tracked frame on either side. Boots do hundreds of these, mostly file data landing on frames once
// used as tables. Both pages are checked first, so a fault leaves memory as it was.
static void pt_split_store(u64 ea, const ArmAccess *a, u64 val) {
    u64 here = rip_here(c->elr), second = (ea | 0xfff) + 1;
    u32 access = 2 | (c->cpl == 3 ? 4 : 0), first = 4096 - (u32)(ea & 0xfff);
    Walk w1 = x86_walk(c->cr3, ea, access, true);
    if (w1.ok) {
        Walk w2 = x86_walk(c->cr3, second, access, true);
        if (w2.ok && is_ram(w1.gpa) && is_ram(w2.gpa) && !((page_info[w1.gpa >> 12] | page_info[w2.gpa >> 12]) & PI_CODE)) {
            memcpy(RAM(w1.gpa), &val, first);
            memcpy(RAM(w2.gpa), (u8 *)&val + first, a->bytes - first);
            if (page_info[w1.gpa >> 12] & PI_PT)
                pt_slot_changed(w1.gpa & ~7ULL);
            if (page_info[w2.gpa >> 12] & PI_PT)
                pt_slot_changed(w2.gpa & ~7ULL);
            arm_finish(a, 0);
            return;
        }
        if (!w2.ok && w2.fault_err != ~0u) {
            raise_pf(second, w2.fault_err, here);
            return;
        }
    } else if (w1.fault_err != ~0u) {
        raise_pf(ea, w1.fault_err, here);
        return;
    }
    stop(STOP_UNSUPPORTED, here, 5, ea, c->esr); // code on one side, a device or a non-canonical address: TCG has the whole of it
}

// ---- Virtual local APIC ----
// The hot registers answer here without leaving the VM. Registers that need another CPU or a level-triggered EOI go to the host.
static inline bool vapic_owns(u64 gpa) { return c->apic_enabled && !c->apic_x2apic && (gpa & ~0xfffULL) == c->apic_base; }

static inline u32 apic_highest(const u32 *bits) {
    for (int i = 7; i >= 0; i--)
        if (bits[i])
            return (u32)i * 32 + 31 - (u32)__builtin_clz(bits[i]);
    return 0;
}

static u32 apic_ppr(void) {
    u32 isr = apic_highest(c->apic_isr), tpr = c->apic_tpr;
    return (tpr >> 4) >= (isr >> 4) ? tpr : (isr & 0xf0);
}

static void apic_merge_host(void) {
    for (int i = 0; i < 8; i++) {
        u32 edge = __atomic_load_n(&c->apic_host_irr[i], __ATOMIC_RELAXED);
        u32 lvl = __atomic_load_n(&c->apic_host_level[i], __ATOMIC_RELAXED);
        if (edge | lvl) {
            if (edge)
                edge = __atomic_exchange_n(&c->apic_host_irr[i], 0, __ATOMIC_ACQ_REL);
            if (lvl)
                lvl = __atomic_exchange_n(&c->apic_host_level[i], 0, __ATOMIC_ACQ_REL);
            c->apic_irr[i] |= (edge | lvl);
            c->apic_tmr[i] = (c->apic_tmr[i] & ~edge) | lvl;
            __atomic_store_n(&c->apic_irr_pending, 1, __ATOMIC_RELEASE);
        }
    }
}

static void apic_update_pending_flag(void) {
    u32 any = 0;
    for (int i = 0; i < 8; i++)
        any |= c->apic_irr[i] |
               __atomic_load_n(&c->apic_host_irr[i], __ATOMIC_ACQUIRE) |
               __atomic_load_n(&c->apic_host_level[i], __ATOMIC_ACQUIRE);
    if (!any)
        __atomic_store_n(&c->apic_irr_pending, 0, __ATOMIC_RELEASE);
}

// The vector that may be delivered now, or 0.
static u32 apic_ready_vector(void) {
    if (!c->apic_enabled || !(c->apic_svr & 0x100))
        return 0;
    u32 v = apic_highest(c->apic_irr);
    if (!v || (v & 0xf0) <= (apic_ppr() & 0xf0))
        return 0;
    return v;
}

static inline void apic_set_irr(u32 vector) {
    c->apic_irr[vector / 32] |= 1u << (vector & 31);
    c->apic_tmr[vector / 32] &= ~(1u << (vector & 31));
    __atomic_store_n(&c->apic_irr_pending, 1, __ATOMIC_RELEASE);
}

static inline u64 apic_cnt(void) { return RSR(cntvct_el0); }
// The APIC timer runs at 1 GHz before its divider, like the TSC here: 125/3 of the 24 MHz counter.
static inline u64 apic_ticks_to_cnt(u64 ticks) { return ticks * 3 / 125; }

static void apic_timer_arm(void) {
    if (c->apic_deadline_cnt && !(c->apic_lvt_timer & 0x10000)) {
        WSR(cntv_cval_el0, c->apic_deadline_cnt);
        WSR(cntv_ctl_el0, 1);
    } else
        WSR(cntv_ctl_el0, 2);
}

static void apic_timer_start(void) {
    u32 div = c->apic_tdcr & 0xb;
    u32 shift = ((div & 3) | ((div >> 1) & 4));
    shift = shift == 7 ? 0 : shift + 1;
    c->apic_timer_shift = shift;
    c->apic_timer_start_cnt = apic_cnt();
    c->apic_deadline_cnt = c->apic_tmict ? c->apic_timer_start_cnt + (apic_ticks_to_cnt((u64)c->apic_tmict << shift) | 1) : 0;
    apic_timer_arm();
}

// Called when the counter passed the deadline. Sets the vector and rearms a periodic timer.
static void apic_timer_check(void) {
    if (!c->apic_deadline_cnt || apic_cnt() < c->apic_deadline_cnt)
        return;
    u32 lvt = c->apic_lvt_timer;
    if (!(lvt & 0x10000))
        apic_set_irr(lvt & 0xff);
    c->stat_apic_timer++;
    if (((lvt >> 17) & 3) == 1 && c->apic_tmict) {
        u64 period = apic_ticks_to_cnt((u64)c->apic_tmict << c->apic_timer_shift) | 1;
        u64 next = c->apic_deadline_cnt + period, now = apic_cnt();
        if (next <= now) // missed ticks do not queue, as on hardware a period only fires once per IRR
            next = now + period;
        c->apic_timer_start_cnt = next - period;
        c->apic_deadline_cnt = next;
    } else
        c->apic_deadline_cnt = 0;
    apic_timer_arm();
}

static bool vapic_read_reg(u32 reg, u64 *out, bool is_msr) {
    if (reg >= 0x100 && reg < 0x180) {
        *out = c->apic_isr[(reg - 0x100) >> 4];
        return true;
    }
    if (reg >= 0x180 && reg < 0x200) {
        *out = c->apic_tmr[(reg - 0x180) >> 4];
        return true;
    }
    if (reg >= 0x200 && reg < 0x280) {
        apic_merge_host();
        *out = c->apic_irr[(reg - 0x200) >> 4];
        return true;
    }
    switch (reg) {
        case 0x20:
            *out = c->apic_x2apic ? c->apic_id_x2 : c->apic_id;
            return true;
        case 0x30:
            *out = 0x00050014;
            return true;
        case 0x80:
            *out = c->apic_tpr;
            return true;
        case 0x90:
            *out = 0;
            return true;
        case 0xA0:
            *out = apic_ppr();
            return true;
        case 0xB0:
            *out = 0;
            return true;
        case 0xD0:
            *out = c->apic_ldr;
            return true;
        case 0xE0:
            if (is_msr)
                return false;
            *out = c->apic_dfr;
            return true;
        case 0xF0:
            *out = c->apic_svr;
            return true;
        case 0x280:
            *out = 0;
            return true;
        case 0x300:
            *out = is_msr ? (((u64)c->apic_icr_hi << 32) | c->apic_icr_lo) : c->apic_icr_lo;
            return true;
        case 0x310:
            if (is_msr)
                return false;
            *out = c->apic_icr_hi;
            return true;
        case 0x320:
            *out = c->apic_lvt_timer;
            return true;
        case 0x330:
        case 0x340:
        case 0x350:
        case 0x360:
        case 0x370:
            *out = c->apic_lvt[(reg - 0x330) >> 4];
            return true;
        case 0x380:
            *out = c->apic_tmict;
            return true;
        case 0x390: {
            if (!c->apic_deadline_cnt) {
                *out = 0;
                return true;
            }
            u64 now = apic_cnt();
            if (now >= c->apic_deadline_cnt) {
                *out = 0;
                return true;
            }
            *out = (u32)((c->apic_deadline_cnt - now) * 125 / 3 >> c->apic_timer_shift);
            return true;
        }
        case 0x3E0:
            *out = c->apic_tdcr;
            return true;
        default:
            *out = 0;
            return !is_msr;
    }
}

static bool vapic_write_reg(u32 reg, u64 val, bool is_msr) {
    u32 v = (u32)val;
    switch (reg) {
        case 0x20:
            if (is_msr)
                return false;
            c->apic_id = v;
            return true;
        case 0x30:
        case 0x90:
        case 0xA0:
            return true;
        case 0x80:
            c->apic_tpr = v & 0xff;
            return true;
        case 0xB0: { // EOI
            u32 vec = apic_highest(c->apic_isr);
            if (vec) {
                c->apic_isr[vec / 32] &= ~(1u << (vec & 31));
                // Do not clear apic_tmr on EOI: hardware and QEMU keep TMR until that
                // vector is re-accepted with a different trigger mode, so level-triggered
                // IO-APIC interrupts still broadcast EOI if handed back to TCG mid-flight.
                if ((c->apic_tmr[vec / 32] & (1u << (vec & 31))) && !(c->apic_svr & 0x1000)) {
                    c->req_a[0] = vec;
                    hostcall(HC_APIC_EOI);
                }
            }
            return true;
        }
        case 0xD0:
            if (is_msr)
                return false;
            c->apic_ldr = v;
            return true;
        case 0xE0:
            if (is_msr)
                return false;
            c->apic_dfr = v;
            return true;
        case 0xF0:
            c->apic_svr = v & 0x1ff;
            return true;
        case 0x280:
            return true;
        case 0x300: {
            u32 hi = is_msr ? (u32)(val >> 32) : c->apic_icr_hi;
            c->apic_icr_lo = v & ~0x1000u; // delivery status always idle
            c->apic_icr_hi = hi;
            u32 mode = (v >> 8) & 7, dest_mode = (v >> 11) & 1, shorthand = (v >> 18) & 3, vec = v & 0xff;
            if (mode == 0 && vec >= 16) {
                u32 me_idx = cpu_index(), ncpu = c0->vcpu_count;
                u64 remote_mask = 0;
                bool send_self = false, matched = false;
                if (shorthand == 1) {
                    send_self = true;
                    matched = true;
                } else if (shorthand == 2) {
                    send_self = true;
                    remote_mask = (ncpu < 64 ? ((1ULL << ncpu) - 1) : ~0ULL) & ~(1ULL << me_idx);
                    matched = true;
                } else if (shorthand == 3) {
                    remote_mask = (ncpu < 64 ? ((1ULL << ncpu) - 1) : ~0ULL) & ~(1ULL << me_idx);
                    matched = true;
                } else if (dest_mode == 0) {
                    u32 dest = is_msr ? hi : (hi >> 24);
                    bool bcast = is_msr ? (dest == 0xffffffffu) : (dest == 0xffu);
                    for (u32 i = 0; i < ncpu; i++) {
                        EngineCtx *ec = (EngineCtx *)(PRIV_VA + OFF_CTX + (u64)i * CTX_SLOT);
                        if (!__atomic_load_n(&ec->apic_enabled, __ATOMIC_ACQUIRE)) {
                            if (bcast) {
                                matched = false;
                                break;
                            }
                            continue;
                        }
                        if (bcast || (is_msr ? (ec->apic_id_x2 == dest) : ((ec->apic_id >> 24) == dest))) {
                            matched = true;
                            if (i == me_idx)
                                send_self = true;
                            else
                                remote_mask |= 1ULL << i;
                        }
                    }
                } else {
                    // Logical destination mode (x2APIC cluster, xAPIC flat DFR==0xF, xAPIC cluster DFR==0x0).
                    u32 dest = is_msr ? hi : (hi >> 24);
                    for (u32 i = 0; i < ncpu; i++) {
                        EngineCtx *ec = (EngineCtx *)(PRIV_VA + OFF_CTX + (u64)i * CTX_SLOT);
                        if (!__atomic_load_n(&ec->apic_enabled, __ATOMIC_ACQUIRE)) {
                            matched = false;
                            break;
                        }
                        bool hit = false;
                        if (is_msr) {
                            u32 ldr = ec->apic_ldr;
                            hit = ((ldr >> 16) == (dest >> 16)) && ((ldr & 0xffffu & dest) != 0);
                        } else {
                            u32 dfr = ec->apic_dfr >> 28;
                            u32 ldr = ec->apic_ldr >> 24;
                            if (dfr == 0xfu)
                                hit = (ldr & dest) != 0;
                            else if (dfr == 0x0u)
                                hit = ((ldr >> 4) == (dest >> 4)) && ((ldr & 0xfu & dest) != 0);
                        }
                        if (hit) {
                            matched = true;
                            if (i == me_idx)
                                send_self = true;
                            else
                                remote_mask |= 1ULL << i;
                        }
                    }
                }
                if (matched) {
                    if (remote_mask) {
                        c->req_a[0] = remote_mask;
                        c->req_a[1] = vec;
                        hostcall(HC_APIC_KICK);
                        if (c->req_r[0]) { // one or more targets are on TCG: let QEMU deliver atomically
                            c->req_a[0] = (u64)hi << 32 | v;
                            hostcall(HC_APIC_ICR);
                            return true;
                        }
                    }
                    if (send_self) {
                        apic_set_irr(vec);
                        c->stat_ipi_self++;
                    }
                    return true;
                }
            }
            c->req_a[0] = (u64)hi << 32 | v;
            hostcall(HC_APIC_ICR);
            return true;
        }
        case 0x310:
            if (is_msr)
                return false;
            c->apic_icr_hi = v;
            return true;
        case 0x320:
            c->apic_lvt_timer = v;
            apic_timer_arm();
            return true;
        case 0x330:
        case 0x340:
        case 0x350:
        case 0x360:
        case 0x370:
            c->apic_lvt[(reg - 0x330) >> 4] = v;
            return true;
        case 0x380:
            c->apic_tmict = v;
            apic_timer_start();
            return true;
        case 0x390:
            return true;
        case 0x3E0: {
            c->apic_tdcr = v & 0xb;
            u32 shift = (c->apic_tdcr & 3) | ((c->apic_tdcr >> 1) & 4);
            c->apic_timer_shift = shift == 7 ? 0 : shift + 1;
            return true;
        }
        case 0x3F0:
            if (!is_msr)
                return false;
            apic_set_irr(v & 0xff);
            c->stat_ipi_self++;
            return true;
        default:
            if (reg >= 0x100 && reg < 0x280)
                return true;
            return !is_msr;
    }
}

static u32 vapic_read(u32 off) {
    u64 out = 0;
    vapic_read_reg(off & 0xff0, &out, false);
    return (u32)out;
}

static void vapic_write(u32 off, u32 v) {
    vapic_write_reg(off & 0xff0, v, false);
}

// ---- Faults ----
static void step_on(void) {
    c->spsr |= SPSR_SS;
    if (!c->stepping) { // MDSCR_EL1.SS with SPSR.SS clear would trap at once, so it is only on while stepping
        WSR(mdscr_el1, 1);
        c->stepping = 1;
    }
}
static void step_off(void) {
    c->spsr &= ~SPSR_SS;
    if (c->stepping) {
        WSR(mdscr_el1, 0);
        c->stepping = 0;
    }
}

// pt_step_slot: nonzero while one store runs on a temporarily writable page-table page

static void shadow_write_finish(void);

// Timing wraps the two existing call sites, not x86_walk itself: recursive A/D retries remain inside their caller's sample.
// Counter reads are deliberately not serialized; these are sampled diagnostic ticks, not instruction-cycle measurements.
typedef struct {
    u64 began;
    bool sampled; // CNTVCT zero is a valid sample, not a disabled sentinel.
} MmuWalkSample;

static inline MmuWalkSample mmu_walk_begin(bool locked) {
    if (!c->profile_mmu_observations)
        return (MmuWalkSample){0, false};
    if (!c->stat_mmu_counter_hz)
        c->stat_mmu_counter_hz = RSR(cntfrq_el0);
    u64 count = locked ? ++c->stat_mmu_locked_rewalk_calls : ++c->stat_mmu_first_walk_calls;
    bool sample = (count & 255) == 0;
    return (MmuWalkSample){sample ? RSR(cntvct_el0) : 0, sample};
}

static inline void mmu_walk_end(bool locked, MmuWalkSample sample) {
    if (!sample.sampled)
        return;
    u64 elapsed = RSR(cntvct_el0) - sample.began;
    if (locked) {
        c->stat_mmu_locked_rewalk_samples++;
        c->stat_mmu_locked_rewalk_ticks += elapsed;
    } else {
        c->stat_mmu_first_walk_samples++;
        c->stat_mmu_first_walk_ticks += elapsed;
    }
}

static inline void mmu_observe_store(u32 kind, u64 before, u64 after) {
    if (!c->profile_mmu_observations)
        return;
    if (!(kind & 1)) { // The value actually stored by W-sized LSE/plain stores, including wraparound.
        before = (u32)before;
        after = (u32)after;
    }
    c->stat_mmu_store_observed[kind]++;
    c->stat_mmu_store_unchanged[kind] += before == after;
}

static void handle_data_abort(bool lower) {
    (void)lower;
    u64 far = c->far, esr = c->esr;
    u32 dfsc = esr & 0x3f;
    bool write = esr & (1 << 6);
    View *v = view_current();
    if ((dfsc & 0x3c) == 0x20 || dfsc == 0x21)
        stop(STOP_UNSUPPORTED, rip_here(c->elr), 3, far, esr); // an alignment fault: split locked access
    // The return-stack guard: drop all the entries and retry the one ARM store.
    u64 rs_base = PRIV_VA + engine_off_rstacks(cpu_index());
    if (far >= rs_base && far < rs_base + MAX_VIEWS * RSTACK_SLOT) {
        c->x[R_RS] = c->rs_top;
        return;
    }
    if (!canonical(far)) {
        if (!c->model_kernel)
            shim_fault(13, 0, rip_here(c->elr), far);
        raise_gp(0, rip_here(c->elr));
        return;
    }
    u32 access = (write ? 2 : 0) | (c->cpl == 3 ? 4 : 0);
    u64 walk_seq = smp ? __atomic_load_n(&pt_write_seq, __ATOMIC_ACQUIRE) : 0;
    MmuWalkSample walk_sample = mmu_walk_begin(false);
    Walk w = x86_walk(c->cr3, far, access, true);
    mmu_walk_end(false, walk_sample);
    if (!w.ok) {
        if (in_rep_stub(c->elr)) { // the fault is one element's, and the frame must show the registers there: on with the plain loop, which stops at it
            c->elr = c->x[R_LR];
            return;
        }
        raise_pf(far, w.fault_err, rip_here(c->elr));
        return;
    }
    if (!is_ram(w.gpa) && !is_direct(w.gpa)) { // device hole: emulate the ARM access itself, so all x86 forms of a move or RMW work
        if (in_rep_stub(c->elr)) { // string instruction on a device: back to the plain per-element loop
            c->elr = c->x[R_LR];
            return;
        }
        ArmAccess a;
        if (!arm_decode(*(u32 *)c->elr, &a))
            stop(STOP_UNSUPPORTED, rip_here(c->elr), 4, far, esr); // pair, atomic or SIMD access to a device
        if (arm_splits(arm_address(*(u32 *)c->elr, &a), &a))
            stop(STOP_UNSUPPORTED, rip_here(c->elr), 15, far, esr); // part of it is on another page
        u64 val = a.rt == 31 ? 0 : c->x[a.rt];
        u64 r = 0;
        u64 reg = (w.gpa & ~0xfffULL) == c->hybrid_apic_page && a.bytes == 4 ? w.gpa & 0xfff : 0;
        if (vapic_owns(w.gpa)) {
            u32 aoff = (u32)(w.gpa & 0xfff);
            if (a.load)
                r = vapic_read(aoff);
            else {
                vapic_write(aoff, (u32)val);
                // Keep QEMU's APIC routing registers coherent for IO-APIC logical-destination IRQs and NMIs
                // (written only once per vCPU at boot: ID=0x20, LDR=0xD0, DFR=0xE0, SVR=0xF0).
                u32 areg = aoff & 0xff0;
                if (c->hybrid && (areg == 0x20 || areg == 0xD0 || areg == 0xE0 || areg == 0xF0)) {
                    c->req_a[0] = w.gpa;
                    c->req_a[1] = a.bytes;
                    c->req_a[2] = 1;
                    c->req_a[3] = val;
                    c->req_a[4] = 0;
                    hostcall(HC_MMIO);
                }
            }
            c->stat_mmio_vm++;
        } else if (reg == 0x300 || reg == 0x310) { // the kernel reads both and writes both for each IPI, and only the last write needs QEMU
            if (a.load)
                r = reg == 0x300 ? c->apic_icr_lo : c->apic_icr_hi;
            else if (reg == 0x310)
                c->apic_icr_hi = (u32)val;
            else {
                c->apic_icr_lo = (u32)val & ~0x1000u; // delivery status always idle
                c->req_a[0] = (u64)c->apic_icr_hi << 32 | (u32)val;
                hostcall(HC_APIC_ICR);
            }
            c->stat_mmio_vm++;
        } else {
            c->req_a[0] = w.gpa;
            c->req_a[1] = a.bytes;
            c->req_a[2] = !a.load;
            c->req_a[3] = val;
            c->req_a[4] = (c->stat_mmio & 255) ? 0 : rip_here(c->elr); // a sample for the tally: finding the rip costs a search
            c->stat_mmio++;
            hostcall(HC_MMIO);
            r = c->req_r[0];
        }
        arm_finish(&a, r);
        return;
    }
    mon_lock();
    me->lock_site = 4;
    if (smp && (!w.all_tracked || __atomic_load_n(&pt_write_seq, __ATOMIC_RELAXED) != walk_seq)) {
        // Fast-verify the 4 walked guest PTEs before paying for a full re-walk under mon_lock.
        // Even when !w.all_tracked, shadow_slot() below write-protects the tables and re-verifies
        // all 4 PTEs after write-protection is active, so an eager full re-walk here is only
        // needed if a PTE actually changed since the unlocked walk.
        bool stale = false;
        for (int l = 3; l >= w.leaf_level; l--) {
            if (!(w.retained & (1u << l)) && __atomic_load_n(w.chain[l], __ATOMIC_RELAXED) != w.read[l]) {
                stale = true;
                break;
            }
        }
        if (stale) {
            walk_sample = mmu_walk_begin(true);
            w = x86_walk(c->cr3, far, access, true);
            mmu_walk_end(true, walk_sample);
            if (!w.ok || (!is_ram(w.gpa) && !is_direct(w.gpa))) {
                mon_unlock();
                return; // retry the access, which sorts out which of the above it is now
            }
        }
    }
    u64 gpa = w.gpa & ~0xfffULL;
    u8 pi = page_info[gpa >> 12];
    if (write && (pi & PI_CODE)) {
        pool_reclaim();
        // A store to a frame holding translated code. Kill those translations, run the store from a one-off block so that later
        // instructions in the same block see the new bytes, and leave the page writable until code runs from it again.
        c->req_a[0] = gpa;
        c->req_a[1] = KILL_STORE;
        c->stat_smc++;
        __atomic_store_n(&page_info[gpa >> 12], pi & ~PI_CODE, __ATOMIC_RELEASE); // before the kill: see frame_unprotected
        hostcall(HC_SMC);
        reset_all_return_stacks();
        shadow_install(v, far, &w, true);
        tlbi_va(view_asid(c->view), far);
        if (smp)
            __atomic_store_n(&me->smc_held, gpa + 1, __ATOMIC_RELEASE);
        mon_unlock();
        c->elr = translate_here(rip_here(c->elr), 0, 0, true);
        return;
    }
    if (write && (pi & PI_PT) && !mirror_head[gpa >> 12]) { // no shadow mirrors it any more: an old table now holding data, which need not trap
        pi &= ~PI_PT;
        page_info[gpa >> 12] = pi;
        __atomic_fetch_add(&pt_write_seq, 1, __ATOMIC_RELEASE);
        c->stat_pt_stale++;
    }
    if (write && (pi & PI_PT)) {
        me->lock_site = 5;
        if (in_rep_stub(c->elr)) { // 32 bytes at a time is more slots than the one-step path below resyncs: on with the plain loop, one element per store
            c->elr = c->x[R_LR];
            mon_unlock();
            return;
        }
        c->stat_pt_writes++;
        ArmAccess a;
        if (arm_decode(*(u32 *)c->elr, &a) && !a.load) { // a stage-1 fault has no register syndrome here, so decode the word
            u64 val = a.rt == 31 ? 0 : c->x[a.rt];
            u32 n = a.bytes;
            u64 ea = arm_address(*(u32 *)c->elr, &a);
            if (arm_splits(ea, &a)) {
                pt_split_store(ea, &a, val);
                mon_unlock();
                return;
            }
            // Observation only: other walkers can CAS A/D bits outside this lock. Equality does NOT prove a future
            // skipped write/zap would be safe. Restrict the extra read to existing aligned 4/8-byte RAM store forms.
            bool observe_plain = c->profile_mmu_observations && ((n == 8 && !(w.gpa & 7)) || (n == 4 && !(w.gpa & 3)));
            u64 observed_old = 0;
            if (observe_plain && n != 8)
                observed_old = *(u32 *)RAM(w.gpa);
            if (n == 8 && !(w.gpa & 7) && is_ram(w.gpa)) {
                // Atomic exchange sees any intervening lock-free walker A/D CAS and reveals non-present -> present demand paging.
                u64 old = __atomic_exchange_n((u64 *)RAM(w.gpa), val, __ATOMIC_ACQ_REL);
                if (c->pte_same64) {
                    c->stat_pte_same64_exchanges++;
                    if (old == val)
                        c->stat_pte_same64_equal++;
                    else
                        c->stat_pte_same64_changed++;
                }
                if (observe_plain)
                    mmu_observe_store(1, old, val);
                if (c->hybrid && !(old & X_P) && (val & X_P) &&
                    !(val & 0x000FFF0000000000ULL) && (val & X_ADDR) >= 0x1000ULL && (val & X_ADDR) < c->ram_size) {
                    arm_finish(&a, 0);
                    mon_unlock();
                    return;
                }
                me->pt_old = old;
                me->pt_old_valid = true;
                bool same64 = c->pte_same64 && (old == val);
                u64 exec_mask = c->hybrid ? (X_P | X_US | X_NX | X_ADDR) : (X_P | X_US | X_NX | X_A | X_ADDR);
                bool exec_same64 = !same64 && ((old ^ val) & exec_mask) == 0 && (val & X_P) && !(val & X_NX);
                pt_slot_changed_impl(w.gpa & ~7ULL, same64, exec_same64);
                arm_finish(&a, 0);
                mon_unlock();
                return;
            }
            if (n == 8)
                *(u64 *)RAM(w.gpa) = val;
            else if (n == 4 && !(w.gpa & 3)) // one piece: another vCPU can read the table while this runs
                *(u32 *)RAM(w.gpa) = (u32)val;
            else
                memcpy(RAM(w.gpa), &val, n);
            if (observe_plain)
                mmu_observe_store(0, observed_old, val);
            pt_slot_changed_impl(w.gpa & ~7ULL, false, false);
            if (((w.gpa & 7) + n) > 8)
                pt_slot_changed((w.gpa & ~7ULL) + 8);
            arm_finish(&a, 0);
            mon_unlock();
            return;
        }
        // Compare-and-swap and swap are how kernels update live PTEs. Both
        // W and X forms can hit a tracked frame (including either PTE half).
        // Lock-free walkers update A/D outside mon_lock, so the memory operation
        // itself must be atomic; a locked load followed by a store can lose A/D.
        u32 word = *(u32 *)c->elr;
        bool is_cas = (word & 0xBFE0FC00u) == 0x88E0FC00u;
        bool is_swap = (word & 0xBFE0FC00u) == 0xB8E08000u;
        bool wide_atomic = (word >> 30) & 1;
        if (!(w.gpa & (wide_atomic ? 7 : 3)) && (is_cas || is_swap)) {
            u32 rs = (word >> 16) & 31, rt = word & 31;
            u64 rs_v = rs == 31 ? 0 : c->x[rs], rt_v = rt == 31 ? 0 : c->x[rt];
            u64 old, next;
            if (wide_atomic) {
                u64 expected = rs_v;
                bool changed = is_cas && __atomic_compare_exchange_n((u64 *)RAM(w.gpa), &expected, rt_v,
                    false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                old = is_cas ? expected : __atomic_exchange_n((u64 *)RAM(w.gpa), rs_v, __ATOMIC_SEQ_CST);
                next = is_cas ? (changed ? rt_v : old) : rs_v;
            } else {
                u32 expected = (u32)rs_v;
                bool changed = is_cas && __atomic_compare_exchange_n((u32 *)RAM(w.gpa), &expected, (u32)rt_v,
                    false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                old = is_cas ? expected : __atomic_exchange_n((u32 *)RAM(w.gpa), (u32)rs_v, __ATOMIC_SEQ_CST);
                next = is_cas ? (changed ? (u32)rt_v : old) : (u32)rs_v;
            }
            if (next != old) {
                bool demand_fill = c->hybrid && wide_atomic && !(old & X_P) &&
                    (next & X_P) && !(next & 0x000FFF0000000000ULL) && (next & X_ADDR) >= 0x1000ULL && (next & X_ADDR) < c->ram_size;
                if (!demand_fill) {
                    bool exec_same = false;
                    if (wide_atomic) {
                        exec_same = ((old ^ next) & (X_P | X_US | X_NX | X_ADDR)) == 0 && (next & X_P) && !(next & X_NX);
                    } else if (c->hybrid && !(w.gpa & 7) && ((old ^ next) & (X_P | X_US | 0xFFFFF000ULL)) == 0 && (next & X_P)) {
                        u64 full = __atomic_load_n((u64 *)RAM(w.gpa), __ATOMIC_RELAXED);
                        exec_same = (full & X_P) && !(full & X_NX);
                    }
                    me->pt_old = old;
                    me->pt_old_valid = wide_atomic;
                    pt_slot_changed_impl(w.gpa & ~7ULL, false, exec_same);
                }
            }
            if (is_cas) {
                if (rs != 31)
                    c->x[rs] = old;
            } else if (rt != 31)
                c->x[rt] = old;
            c->elr += 4;
            mon_unlock();
            return;
        }
        // LOCK AND/OR/XOR/ADD as LSE. Guest stores trap, but the independent
        // A/D walkers do not: use the corresponding atomic RMW on the RAM alias.
        if ((word & 0xBF20CC00u) == 0xB8200000u && !(far & ((word >> 30) & 1 ? 7 : 3))) {
            bool wide = (word >> 30) & 1;
            u32 rs = (word >> 16) & 31, rt = word & 31, op = (word >> 12) & 3;
            u64 *slot8 = (u64 *)RAM(w.gpa);
            u32 *slot4 = (u32 *)RAM(w.gpa);
            u64 v = rs == 31 ? 0 : c->x[rs];
            if (!wide) v = (u32)v;
            u64 old;
            if (wide)
                old = op == 0 ? __atomic_fetch_add(slot8, v, __ATOMIC_SEQ_CST) :
                    op == 1 ? __atomic_fetch_and(slot8, ~v, __ATOMIC_SEQ_CST) :
                    op == 2 ? __atomic_fetch_xor(slot8, v, __ATOMIC_SEQ_CST) :
                              __atomic_fetch_or(slot8, v, __ATOMIC_SEQ_CST);
            else
                old = op == 0 ? __atomic_fetch_add(slot4, (u32)v, __ATOMIC_SEQ_CST) :
                    op == 1 ? __atomic_fetch_and(slot4, ~(u32)v, __ATOMIC_SEQ_CST) :
                    op == 2 ? __atomic_fetch_xor(slot4, (u32)v, __ATOMIC_SEQ_CST) :
                              __atomic_fetch_or(slot4, (u32)v, __ATOMIC_SEQ_CST);
            u64 next = op == 0 ? old + v : op == 1 ? old & ~v : op == 2 ? old ^ v : old | v;
            if (!wide) next = (u32)next;
            mmu_observe_store(wide ? 3 : 2, old, next);
            if (next != old) {
                bool demand_fill = c->hybrid && wide && !(old & X_P) &&
                    (next & X_P) && !(next & 0x000FFF0000000000ULL) && (next & X_ADDR) >= 0x1000ULL && (next & X_ADDR) < c->ram_size;
                if (!demand_fill) {
                    bool exec_same = false;
                    if (wide) {
                        exec_same = ((old ^ next) & (X_P | X_US | X_NX | X_ADDR)) == 0 && (next & X_P) && !(next & X_NX);
                    } else if (c->hybrid && !(w.gpa & 7) && ((old ^ next) & (X_P | X_US | 0xFFFFF000ULL)) == 0 && (next & X_P)) {
                        u64 full = __atomic_load_n((u64 *)RAM(w.gpa), __ATOMIC_RELAXED);
                        exec_same = (full & X_P) && !(full & X_NX);
                    }
                    me->pt_old = old;
                    me->pt_old_valid = wide;
                    pt_slot_changed_impl(w.gpa & ~7ULL, false, exec_same);
                }
            }
            if (rt != 31)
                c->x[rt] = old;
            c->elr += 4;
            mon_unlock();
            return;
        }
        // Other atomics and pairs: let the instruction itself run on a writable mapping for exactly one step, then resync.
        if (pt_step_slot) { // split across two tracked frames, and one step opens one: close it, or the first stays writable and its later writes go unseen
            shadow_write_finish();
            step_off();
            stop(STOP_UNSUPPORTED, rip_here(c->elr), 5, far, esr);
        }
        if ((*(u32 *)c->elr & 0x3F200C00u) == 0x38000800u) // sttr is fxsave's probe, before it writes its image from EL0: on a tracked frame that is TCG's, as when the monitor wrote it
            stop(c->hybrid ? STOP_FALLBACK : STOP_UNSUPPORTED, rip_here(c->elr), c->hybrid ? FB_FX : 12, far, 0);
        if (smp)
            stop(STOP_UNSUPPORTED, rip_here(c->elr), 5, far, esr); // shortcut: one step opens the page to every vCPU in this view; the monitor should emulate these atomics before a guest can reach it
        c->stat_pt_step++;
        pool_reclaim();
        Walk w2 = w;
        w2.write = true;
        u64 *slot = shadow_slot(v, far, &w, 0, 0);
        u64 old = *slot;
        *slot = (w.gpa & ~0xfffULL) | PTE_VALID | PTE_AF | PTE_SH | PTE_NG | PTE_PXN | PTE_UXN | (old & PTE_X_MARK) | AP_RW;
        tlbi_va(view_asid(c->view), far);
        pt_step_slot = w.gpa | 1;
        pt_step_pte = slot;
        pt_step_va = far;
        step_on();
        mon_unlock();
        return;
    }
    pool_reclaim();
    bool perm = (dfsc & 0x3c) == 0x0c;
    me->tracked_new = false;
    track_root(v, far, &w);
    u64 *slot = shadow_slot(v, far, &w, 0, 0);
    u64 *installed;
    if (smp && me->tracked_new) {
        // Table frame(s) are now write-protected; fast-verify the 4 walked guest PTEs before paying
        // for a second full x86_walk() + shadow_slot() under mon_lock.
        bool changed = false;
        for (int l = 3; l >= w.leaf_level; l--) {
            if (!(w.retained & (1u << l)) && __atomic_load_n(w.chain[l], __ATOMIC_ACQUIRE) != w.read[l]) {
                changed = true;
                break;
            }
        }
        if (!changed) {
            installed = shadow_install_slot(slot, &w, write);
        } else {
            walk_sample = mmu_walk_begin(true);
            w = x86_walk(c->cr3, far, access, true);
            mmu_walk_end(true, walk_sample);
            if (!w.ok || (!is_ram(w.gpa) && !is_direct(w.gpa))) {
                mon_unlock();
                return;
            }
            u64 gpa2 = w.gpa & ~0xfffULL;
            if (write && (page_info[gpa2 >> 12] & (PI_CODE | PI_PT))) {
                mon_unlock();
                return;
            }
            me->tracked_new = false;
            installed = shadow_install(v, far, &w, write);
            if (me->tracked_new) {
                u64 old = *installed;
                if ((old & 1) && (old & AP_RO) == AP_RW)
                    rmap_remove(old & PTE_ADDR, installed);
                *installed = old & PTE_X_MARK;
                tlbi_va(view_tlbi_asid(desc[pool_index(installed)].view), far);
                mon_unlock();
                return;
            }
        }
    } else {
        installed = shadow_install_slot(slot, &w, write);
    }
    u32 asid = view_asid(c->view);
    if (perm) {
        c->stat_dirty++;
    } else {
        shadow_prefill_neighbors(installed, &w, write);
        c->stat_fills++;
        c->prof_fill_kind[(far >> 47) ? 2 : engine_shared_user_address(far) ? 1 : far < (1ULL << 32) ? 3 : 0]++;
    }
    mon_unlock();
    // Both paths are permission upgrades / new fills: run the local MMU barrier
    // or local TLBI after mon_unlock() so other vCPUs do not stall on it.
    if (perm) {
        tlbi_va_local(asid, far);
    } else {
        __asm__ volatile("dsb ishst");
    }
}

static void shadow_write_finish(void) {
    u64 gpa = pt_step_slot & ~1ULL;
    pt_step_slot = 0;
    u64 e = *pt_step_pte;
    *pt_step_pte = (e & ~AP_RW) | AP_RO;
    tlbi_va(view_tlbi_asid(desc[pool_index(pt_step_pte)].view), pt_step_va);
    for (int i = 0; i < 3; i++) { // the slot, and any further slots a 16-byte store reached
        u64 g = (gpa & ~7ULL) + (u64)i * 8;
        if ((g >> 12) == (gpa >> 12))
            pt_slot_changed(g);
    }
}

// ---- Event delivery ----
typedef struct {
    u32 lo, hi;
} Desc32;

static bool guest_read_cached_sup(u64 va, void *out, u32 n, u64 *c_va, u64 *c_gpa, u64 *c_cr3, u32 *c_seq) {
    if ((va & 0xfff) + n <= 4096) {
        u32 seq = __atomic_load_n(&pt_write_seq, __ATOMIC_ACQUIRE);
        u64 page_va = va & ~0xfffULL;
        if (*c_gpa && *c_va == page_va && *c_cr3 == c->cr3 && *c_seq == seq) {
            memcpy(out, RAM((*c_gpa - 1) + (va & 0xfff)), n);
            return true;
        }
        Walk w = x86_walk(c->cr3, va, 0, true);
        if (!w.ok)
            return false;
        if (is_ram(w.gpa)) {
            if (w.all_tracked) {
                *c_va = page_va;
                *c_cr3 = c->cr3;
                *c_seq = seq;
                *c_gpa = (w.gpa & ~0xfffULL) + 1;
            }
            memcpy(out, RAM(w.gpa), n);
            return true;
        }
    }
    return guest_read(va, out, n, 0);
}

// XNU's 32-bit user selectors are in the LDT.
static bool desc_read(u32 sel, u64 *out) {
    u32 idx = sel & ~7u;
    if (idx + 7 > ((sel & 4) ? c->ldt_limit : c->gdtr_limit))
        return false;
    if (!(sel & 4))
        return guest_read_cached_sup(c->gdtr_base + idx, out, 8, &me->gdt_base_va, &me->gdt_page_gpa, &me->gdt_cr3, &me->gdt_pt_seq);
    return guest_read(c->ldt_base + idx, out, 8, 0);
}

static inline u64 desc_base(u64 d) { return ((d >> 16) & 0xffffff) | ((d >> 32) & 0xff000000ULL); }
static inline u64 desc_limit(u64 d) {
    u64 limit = (d & 0xffff) | ((d >> 32) & 0xf0000);
    return (d >> 55) & 1 ? limit << 12 | 0xfff : limit;
}
static inline u32 desc_dpl(u64 d) { return (u32)(d >> 45) & 3; }
static inline bool desc_flat(u64 d) { return !desc_base(d) && desc_limit(d) == 0xffffffffULL; }
#define DESC_P (1ULL << 47)
#define DESC_S (1ULL << 44)
#define DESC_CODE (1ULL << 43)
#define DESC_CONFORMING (1ULL << 42) // expand-down in a data segment
#define DESC_RW (1ULL << 41) // readable code, writable data
#define DESC_L (1ULL << 53)
#define DESC_D (1ULL << 54)
#define SEG_ES 0
#define SEG_SS 2
#define SEG_DS 3
#define SEG_FS 4
#define SEG_GS 5

// Translated 32-bit code uses es, ds, cs and ss as flat, and fs and gs by base alone, with no limit check: XNU's cthread segment is 8 KB and its users stay inside.
// A register holding anything else sets its bit in seg_bad, and while one is set compatibility mode runs on TCG, which also does the nulling of ring-0 selectors on
// the way out to ring 3. Noted at the load, as a CPU caches a descriptor, and from CPUX86State at each hand-back: hvdbt_seg_bad in hvdbt.c has to agree.
static void seg_note(u32 sr, u64 d, u16 selector) {
    u32 mask=(1u<<sr)|(1u<<(sr+8));
    c->seg_bad=(c->seg_bad&~mask)|engine_compat_segment_bad(sr,selector,(u32)(d>>32),desc_base(d),desc_limit(d));
}

static void set_mode(u32 cpl, bool compat) {
    if (compat) // what every 32-bit emitter counts on. The SDM leaves these undefined across the switch.
        for (int i = 0; i < 8; i++)
            c->x[i] = (u32)c->x[i];
    if (c->cpl == cpl && c->compat == compat)
        return;
    c->cpl = cpl;
    c->compat = compat;
    view_switch(cr3_key(c->cr3), view_mode());
}

// Whether entering compatibility mode with this CS and SS can stay here. False: it raised #GP or #SS, or it never returns because TCG takes the instruction at `here`.
static bool compat_entry_ok(u64 cd, u32 ss, u32 cpl, u64 here) {
    if ((cpl != 0 && cpl != 3) || !(cd & DESC_D) || !desc_flat(cd) || engine_compat_segments_bad(c->seg_bad,cpl))
        stop(STOP_UNSUPPORTED, here, 8, ss, cd);
    u64 sd;
    if (!(ss & ~3u)) {
        raise_gp(0, here);
        return false;
    }
    if (!desc_read(ss, &sd) || (ss & 3) != cpl || desc_dpl(sd) != cpl || !(sd & DESC_S) || (sd & DESC_CODE) || !(sd & DESC_RW)) {
        raise_gp(ss & ~3u, here);
        return false;
    }
    if (!(sd & DESC_P)) {
        deliver(12, ss & ~3u, true, here, false);
        return false;
    }
    if (!desc_flat(sd) || !(sd & DESC_D) || (sd & DESC_CONFORMING))
        stop(STOP_UNSUPPORTED, here, 8, ss, sd);
    return true;
}

static void deliver(u32 vector, u32 err, bool has_err, u64 ret_rip, bool sw_int) {
    if (!c->model_kernel) {
        shim_fault(vector, err, ret_rip, c->far);
        return;
    }
    c->irq_shadow_rip = ~0ULL;
    me->shadow_stepping = false;
    event_delivered = true;
    c->stat_vector[vector & 255]++;
    c->vector_last_rip[vector & 255] = ret_rip;
    c->vector_last_err[vector & 255] = err;
    c->vector_last_cr3[vector & 255] = c->cr3;
    note_event('E', ret_rip, err, vector);
    if (c->hybrid && c->cpl == 3 && vector < 32 && vector != 7) {
        if (vector == 14) {
            EngineEvent *e = &c->user_pf[c->user_pf_next++ % 32];
            e->rip = ret_rip;
            e->a = c->cr2;
            e->vector = err;
            e->cr3 = c->cr3;
        } else {
            c->req_a[0] = 3;
            c->req_a[1] = ret_rip;
            c->req_a[2] = vector;
            c->req_a[3] = err;
            hostcall(HC_NOTE);
        }
    }
    if (deliver_depth >= 3)
        stop(STOP_TRIPLE_FAULT, ret_rip, vector, err, c->cr2);
    deliver_depth++;
    u64 gate[2];
    if ((vector * 16 + 15) > c->idtr_limit ||
        !guest_read_cached_sup(c->idtr_base + vector * 16, gate, 16, &me->idt_base_va, &me->idt_page_gpa, &me->idt_cr3, &me->idt_pt_seq)) {
        deliver(vector == 8 ? 8 : 8, 0, true, ret_rip, false); // an unreadable or short IDT goes to #DF, then triple
        deliver_depth--;
        return;
    }
    u32 attr = (u32)(gate[0] >> 32);
    u32 type = (attr >> 8) & 15, dpl = (attr >> 13) & 3, ist = attr & 7;
    if (!(attr & 0x8000) || (type != 14 && type != 15)) {
        deliver(13, vector * 8 + 2, true, ret_rip, false);
        deliver_depth--;
        return;
    }
    if (sw_int && dpl < c->cpl) {
        deliver(13, vector * 8 + 2, true, ret_rip, false);
        deliver_depth--;
        return;
    }
    u64 target = (gate[0] & 0xffff) | ((gate[0] >> 32) & 0xffff0000ULL) | (gate[1] << 32);
    u32 sel = (u32)(gate[0] >> 16) & 0xffff;
    u64 cdesc;
    if (!desc_read(sel, &cdesc) || !(cdesc & (1ULL << 47)) || !(cdesc & (1ULL << 53))) {
        deliver(13, sel & ~3u, true, ret_rip, false);
        deliver_depth--;
        return;
    }
    u32 new_cpl = (u32)(cdesc >> 45) & 3;
    u64 rsp = c->x[4], old_rsp = rsp;
    u64 rflags = rflags_get();
    u32 old_cs = c->seg_sel[1], old_ss = c->seg_sel[2];
    bool switched = new_cpl < c->cpl;
    if (new_cpl > c->cpl) {
        deliver(13, sel & ~3u, true, ret_rip, false);
        deliver_depth--;
        return;
    }
    if (switched || ist) {
        u32 off = ist ? 36 + 8 * (ist - 1) : 4 + 8 * new_cpl;
        if (off + 7 > c->tss_limit ||
            !guest_read_cached_sup(c->tss_base + off, &rsp, 8, &me->tss_base_va, &me->tss_page_gpa, &me->tss_cr3, &me->tss_pt_seq)) {
            deliver(10, c->tr & ~3u, true, ret_rip, false);
            deliver_depth--;
            return;
        }
    }
    rsp &= ~0xFULL;
    u64 frame[6];
    int n = 0;
    if (has_err)
        frame[n++] = err;
    frame[n++] = ret_rip;
    frame[n++] = old_cs;
    frame[n++] = rflags;
    frame[n++] = old_rsp;
    frame[n++] = old_ss;
    rsp -= (u64)n * 8;
    // Frames are written with supervisor rights on the handler's stack. If that faults, the event becomes a double fault.
    if (!guest_write(rsp, frame, (u32)n * 8, 0)) {
        if (vector == 8)
            stop(STOP_TRIPLE_FAULT, ret_rip, vector, err, rsp);
        c->cr2 = rsp;
        deliver(8, 0, true, ret_rip, false);
        deliver_depth--;
        return;
    }
    c->seg_sel[1] = (u16)((sel & ~3u) | new_cpl);
    if (switched)
        c->seg_sel[2] = (u16)new_cpl;
    c->x[4] = rsp;
    u64 keep = rflags & ~(RF_TF | RF_NT | RF_RF | RF_VM);
    if (type == 14)
        keep &= ~RF_IF;
    rflags_set(keep);
    set_mode(new_cpl, false);
    c->halted = 0;
    deliver_depth--;
    if (vector == 14) {
        u32 rgen = __atomic_load_n(&views[c->view].rs_gen, __ATOMIC_ACQUIRE);
        if (!c->tr_flushed && me->pf_arm && me->pf_view == c->view && me->pf_rgen == rgen &&
            me->pf_rip == target && me->pf_cr3 == views[c->view].cr3 && *(u32 *)me->pf_arm != 0 &&
            *(u32 *)me->pf_arm != (0xD4000001u | SVC_DEAD << 5)) {
            c->elr = me->pf_arm;
            return;
        }
        u64 arm = translate_here(target, 0, 0, false);
        if (!c->tr_flushed && arm && *(u32 *)arm != 0 && *(u32 *)arm != (0xD4000001u | SVC_DEAD << 5)) {
            me->pf_view = c->view;
            me->pf_rgen = __atomic_load_n(&views[c->view].rs_gen, __ATOMIC_ACQUIRE);
            me->pf_rip = target;
            me->pf_cr3 = views[c->view].cr3;
            me->pf_arm = arm;
        }
        c->elr = arm;
        return;
    }
    if (vector >= 32) {
        u32 rgen = __atomic_load_n(&views[c->view].rs_gen, __ATOMIC_ACQUIRE);
        if (!c->tr_flushed && me->irq_arm && me->irq_view == c->view && me->irq_rgen == rgen &&
            me->irq_rip == target && me->irq_cr3 == views[c->view].cr3 && *(u32 *)me->irq_arm != 0 &&
            *(u32 *)me->irq_arm != (0xD4000001u | SVC_DEAD << 5)) {
            c->elr = me->irq_arm;
            return;
        }
        u64 arm = translate_here(target, 0, 0, false);
        if (!c->tr_flushed && arm && *(u32 *)arm != 0 && *(u32 *)arm != (0xD4000001u | SVC_DEAD << 5)) {
            me->irq_view = c->view;
            me->irq_rgen = __atomic_load_n(&views[c->view].rs_gen, __ATOMIC_ACQUIRE);
            me->irq_rip = target;
            me->irq_cr3 = views[c->view].cr3;
            me->irq_arm = arm;
        }
        c->elr = arm;
        return;
    }
    c->elr = translate_here(target, 0, 0, false);
}

static void irq_deliver_now(u64 rip, u32 apic_vector) {
    u32 vector;
    if (apic_vector) {
        vector = apic_vector;
        c->apic_irr[vector / 32] &= ~(1u << (vector & 31));
        c->apic_isr[vector / 32] |= 1u << (vector & 31);
        apic_update_pending_flag();
    } else {
        vector = c->irq_pending - 1;
        c->irq_pending = 0;
    }
    c->stat_irq++;
    deliver(vector, 0, false, rip, false);
}

// Frames written behind the monitor's back. Same treatment as a store that traps, except that nothing has to be re-run.
static void note_apply(u32 fr) {
    u8 pi = page_info[fr];
    if (pi & PI_CODE) {
        c->req_a[0] = (u64)fr << 12;
        c->req_a[1] = KILL_NOTE;
        c->stat_note_code++;
        __atomic_store_n(&page_info[fr], pi & ~PI_CODE, __ATOMIC_RELEASE); // before the kill: see frame_unprotected
        hostcall(HC_SMC);
        reset_all_return_stacks();
    }
    if (pi & PI_PT) {
        c->stat_note_pt++;
        for (u32 i = 0; i < 512; i++)
            pt_slot_changed(((u64)fr << 12) + i * 8);
    }
}

// One ring for the VM, in the first context, and any vCPU may drain it. A note is only looked at on the way out of the monitor, and what reaches the monitor first is not
// a guest that has acted on the write: that takes an interrupt or a serialising instruction, which come through here.
static void notes_drain(void) {
    if (__atomic_load_n(&c0->note_head, __ATOMIC_ACQUIRE) == __atomic_load_n(&c0->note_tail, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&c0->note_overflow, __ATOMIC_ACQUIRE))
        return;
    u64 observed_at = c->profile_mmu_observations ? RSR(cntvct_el0) : 0;
    mon_lock();
    // Overflow: drain exact recorded frames from the 2-level overflow bitmap (plus any pending ring slots)
    // instead of rescanning and invalidating every PI_CODE/PI_PT frame in guest RAM.
    if (__atomic_load_n(&c0->note_overflow, __ATOMIC_ACQUIRE)) {
        u64 before_code = c->stat_note_code, before_tables = c->stat_note_pt;
        if (observed_at)
            c->note_rescans.active_start_ticks = observed_at + c->tsc_counter_offset;
        __atomic_store_n(&c0->note_overflow, 0, __ATOMIC_SEQ_CST);
        u32 head = __atomic_load_n(&c0->note_head, __ATOMIC_ACQUIRE);
        for (u32 i = 0; i < NOTE_RING_EXT_LEN; i++) {
            u32 v = __atomic_exchange_n(&c0->note_ring_ext[i], 0, __ATOMIC_ACQ_REL);
            if (v)
                note_apply(v - 1);
        }
        __atomic_store_n(&c0->note_tail, head, __ATOMIC_RELEASE);
        u64 *note_l0 = (u64 *)PRIV(OFF_NOTE_BITMAP);
        u64 *note_l1 = (u64 *)PRIV(OFF_NOTE_L1);
        u32 max_fr = (u32)(c->ram_size >> 12);
        u32 l1_words = ((max_fr + 4095u) >> 12);
        for (u32 w1 = 0; w1 < l1_words; w1++) {
            u64 b1 = __atomic_load_n(&note_l1[w1], __ATOMIC_RELAXED);
            if (!b1)
                continue;
            b1 = __atomic_exchange_n(&note_l1[w1], 0, __ATOMIC_ACQ_REL);
            while (b1) {
                u32 idx1 = (u32)__builtin_ctzll(b1);
                b1 &= b1 - 1;
                u32 w0 = (w1 << 6) | idx1;
                u64 b0 = __atomic_exchange_n(&note_l0[w0], 0, __ATOMIC_ACQ_REL);
                while (b0) {
                    u32 idx0 = (u32)__builtin_ctzll(b0);
                    b0 &= b0 - 1;
                    u32 fr = (w0 << 6) | idx0;
                    if (fr < max_fr && (page_info[fr] & (PI_CODE | PI_PT)))
                        note_apply(fr);
                }
            }
        }
        mon_unlock();
        if (observed_at)
            engine_note_rescan_record(&c->note_rescans,
                observed_at + c->tsc_counter_offset, RSR(cntvct_el0) - observed_at,
                c->stat_note_code - before_code, c->stat_note_pt - before_tables);
        return;
    }
    u32 head = __atomic_load_n(&c0->note_head, __ATOMIC_ACQUIRE);
    while (c0->note_tail != head) {
        u32 v = __atomic_exchange_n(&c0->note_ring_ext[c0->note_tail % NOTE_RING_EXT_LEN], 0, __ATOMIC_ACQ_REL);
        if (!v)
            break; // reserved, not stored yet: its kick comes after the store
        note_apply(v - 1);
        __atomic_store_n(&c0->note_tail, c0->note_tail + 1, __ATOMIC_RELEASE);
    }
    mon_unlock();
}

static void fp_trap_sync(void);
static void mxcsr_apply(u32 v);

// The host may have run instructions: anything the monitor derives from x86 state is stale.
static void host_resync(void) {
    mxcsr_apply(c->resume_mxcsr);
    fp_trap_sync();
    if (c->compat) // TCG leaves the top halves as it found them
        for (int i = 0; i < 8; i++)
            c->x[i] = (u32)c->x[i];
    view_switch(cr3_key(c->cr3), view_mode());
    if (c->irq_shadow_rip != c->req_r[0])
        c->irq_shadow_rip = ~0ULL;
    me->shadow_stepping = false;
    deliver_depth = 0;
    if (c->tr_flushed) { // the code cache was reset while this vCPU was out: its return stacks hold old addresses
        c->tr_flushed = 0;
        code_cache_reset = true;
        reset_all_return_stacks();
    }
    c->elr = translate_here(c->req_r[0], 0, 0, false);
}

static void sync_host_irq(bool can_acknowledge) {
    c->req_a[0] = can_acknowledge;
    hostcall(HC_IRQ);
    if (c->req_r[0] != ~0ULL)
        c->irq_pending = (u32)c->req_r[0] + 1;
}

static void exit_check(bool after_sync_progress, bool refresh_host_irq);

// Reached through mon_restart with the monitor's stack reset: a stop abandons whatever called it.
void mon_after_stop(void) {
    if (mon_resync) {
        mon_resync = false;
        host_resync();
    }
    deliver_depth = 0;
    exit_check(false, false);
}

// Called on every way out of the monitor. If an interrupt is due and the pc is at an x86 boundary, take it. Otherwise step ARM
// instructions until it is: one trap per ARM word, only while an interrupt waits. Costs nothing when none does.
static void exit_check(bool after_sync_progress, bool refresh_host_irq) {
    stack_check();
again:
    if (__atomic_load_n(&rs_epoch_shared, __ATOMIC_RELAXED) != me->rs_epoch) { // shortcut: one load, and at one vCPU it never differs
        me->rs_epoch = __atomic_load_n(&rs_epoch_shared, __ATOMIC_RELAXED);
        reset_my_return_stacks();
    } else {
        u32 vgen = __atomic_load_n(&views[c->view].rs_gen, __ATOMIC_ACQUIRE);
        if (vgen != me->rs_gen_seen[c->view]) {
            c->x[R_RS] = c->rs_top;
            me->rs_saved[c->view] = c->rs_top;
            me->rs_gen_seen[c->view] = vgen;
        }
    }
    step_off();
    if (pt_step_slot) {
        if (refresh_host_irq)
            sync_host_irq(false);
        step_on();
        return;
    }
    if (c->direct_flush) {
        mon_lock();
        c->direct_flush = 0;
        zap_why = KILL_DEVICE_MOVED;
        shadow_drop_all();
        mon_unlock();
    }
    if (c->hybrid)
        notes_drain();
    bool stop_now = c->stop_requested;
    u32 apic_vector = 0;
    bool if_open = c->rflags_sys & RF_IF;
    if (if_open && c->apic_enabled) {
        if (c->apic_deadline_cnt)
            apic_timer_check();
        if (__atomic_load_n(&c->apic_irr_pending, __ATOMIC_ACQUIRE)) {
            apic_merge_host();
            apic_vector = apic_ready_vector();
        }
    }
    bool waiting = if_open && (apic_vector || c->irq_pending || (c->hybrid && c->irq_line));
    if (!stop_now && !waiting && !me->shadow_stepping && !(if_open && refresh_host_irq)) {
        if (refresh_host_irq)
            sync_host_irq(false);
        return; // none waiting, or masked: sti, popf and iret come back through here
    }
    bool exact, found;
    u64 rip = rip_of_pc(c->elr, &exact, &found);
    if (me->shadow_stepping) {
        if (me->shadow_step_rip != c->irq_shadow_rip) {
            me->shadow_stepping = false; // the protected instruction established a new shadow
        } else if (after_sync_progress && found && exact) {
            c->irq_shadow_rip = ~0ULL;
            me->shadow_stepping = false;
        }
    }
    // Do not dequeue an interrupt before a complete x86 boundary. In the
    // shadowed fallback case the pending vector must stay visible to TCG.
    bool can_acknowledge = !stop_now && if_open && found && exact && rip != c->irq_shadow_rip;
    if (refresh_host_irq || (c->hybrid && can_acknowledge && !c->irq_pending && c->irq_line)) {
        sync_host_irq(can_acknowledge);
        refresh_host_irq = false;
    }
    waiting = if_open && (apic_vector || c->irq_pending || (c->hybrid && c->irq_line));
    if (!stop_now && !waiting)
        return;
    if (found && exact) {
        if (stop_now && rip != c->irq_shadow_rip) { // the host wants the vCPU at an x86 boundary, with all state in place. Not inside sti's shadow, which resuming would lose: the next boundary will do
            c->stop_requested = 0;
            c->req_a[0] = rip;
            c->req_r[0] = rip;
            hostcall(HC_BOUNDARY);
            if (c->hybrid)
                host_resync();
            else if (c->req_r[0] != rip || c->tr_flushed) { // the host moved the x86 pc, or reset the code cache this pc is in
                event_delivered = false;
                c->elr = translate_here(c->req_r[0], 0, 0, false);
            }
            after_sync_progress = false;
            goto again;
        }
        if (rip != c->irq_shadow_rip) {
            if (!waiting || (!apic_vector && !c->irq_pending))
                return;
            irq_deliver_now(rip, apic_vector);
            after_sync_progress = false;
            goto again;
        }
        me->shadow_stepping = true; // the instruction after sti runs first
        me->shadow_step_rip = rip;
    }
    c->stat_steps++;
    step_on();
}

// ---- SVC dispatch ----
static inline u64 *lit(u64 elr) { return (u64 *)elr; }

static inline u64 next_rip_lit(void) { return *lit(c->elr + 4); } // the fall-through stub's literal after the svc

static void x86_ud(void) {
    u64 rip = rip_here(c->elr - 4);
    deliver(6, 0, false, rip, false);
}
static void x86_gp0(void) { raise_gp(0, rip_here(c->elr - 4)); }


static void do_syscall(void) {
    u64 next = next_rip_lit();
    if (!c->model_kernel) {
        // User-mode shim: the host plays the kernel. rcx and r11 are clobbered as the instruction defines.
        c->x[1] = next;
        c->x[11] = rflags_get();
        c->req_a[0] = next;
        hostcall(HC_SYSCALL);
        return;
    }
    if (!(c->efer & 1)) {
        x86_ud();
        return;
    }
    c->stat_syscall++;
    note_event('S', next, c->x[0], 0);
    note_process_syscall(next);
    c->x[1] = next;
    u64 fl = rflags_get();
    c->x[11] = fl;
    rflags_set((fl & ~c->sfmask) & ~RF_RF);
    u16 cs = (u16)((c->star >> 32) & 0xfffc);
    c->seg_sel[1] = cs;
    c->seg_sel[2] = (u16)(cs + 8);
    set_mode(0, false);
    u64 lstar = c->lstar;
    u64 arm = 0;
    if (!c->tr_flushed && me->lstar_arm && me->lstar_view == c->view && me->lstar_rip == lstar &&
        me->lstar_cr3 == views[c->view].cr3 && *(u32 *)me->lstar_arm != 0 && *(u32 *)me->lstar_arm != (0xD4000001u | SVC_DEAD << 5)) {
        arm = me->lstar_arm;
    } else {
        bool prev_ev = event_delivered;
        event_delivered = false;
        arm = translate_here(lstar, 0, 0, false);
        if (!event_delivered && !c->tr_flushed && arm) {
            me->lstar_view = c->view;
            me->lstar_cr3 = views[c->view].cr3;
            me->lstar_rip = lstar;
            me->lstar_arm = arm;
        }
        event_delivered |= prev_ev;
    }
    c->elr = arm;
}

// The 32-bit fast path XNU's libsystem takes. The hidden parts of CS and SS come from the instruction, not a table: hvdbt.c forces CS's size bits to match.
static void do_sysenter(void) {
    u16 cs = (u16)(c->sysenter_cs & 0xfffc);
    if (!cs) {
        raise_gp(0, rip_here(c->elr - 4));
        return;
    }
    note_event('S', 0, c->x[0], 1);
    c->rflags_sys &= ~(RF_IF | RF_RF | RF_VM);
    c->seg_sel[1] = cs;
    c->seg_sel[2] = (u16)(cs + 8);
    c->x[4] = c->sysenter_esp;
    set_mode(0, false);
    u64 eip = c->sysenter_eip;
    u64 arm = 0;
    if (!c->tr_flushed && me->sysenter_arm && me->sysenter_view == c->view && me->sysenter_rip == eip &&
        me->sysenter_cr3 == views[c->view].cr3 && *(u32 *)me->sysenter_arm != 0 && *(u32 *)me->sysenter_arm != (0xD4000001u | SVC_DEAD << 5)) {
        arm = me->sysenter_arm;
    } else {
        bool prev_ev = event_delivered;
        event_delivered = false;
        arm = translate_here(eip, 0, 0, false);
        if (!event_delivered && !c->tr_flushed && arm) {
            me->sysenter_view = c->view;
            me->sysenter_cr3 = views[c->view].cr3;
            me->sysenter_rip = eip;
            me->sysenter_arm = arm;
        }
        event_delivered |= prev_ev;
    }
    c->elr = arm;
}

// From a 64-bit kernel, normally to 32-bit code. The selectors follow from IA32_SYSENTER_CS, and no table is read.
static void do_sysexit(void) {
    bool op64 = c->x[R_S0];
    u16 cs = (u16)c->sysenter_cs;
    if (!(cs & 0xfffc)) {
        raise_gp(0, rip_here(c->elr - 4));
        return;
    }
    if (!op64 && (c->seg_bad & (1u << SEG_ES | 1u << SEG_DS | 1u << SEG_FS | 1u << SEG_GS)))
        stop(STOP_UNSUPPORTED, rip_here(c->elr - 4), 8, cs, 0);
    u64 rip = op64 ? c->x[2] : (u32)c->x[2], rsp = op64 ? c->x[1] : (u32)c->x[1];
    if (!canonical(rip)) {
        raise_gp(0, rip_here(c->elr - 4));
        return;
    }
    note_event('R', rip, c->x[0], 1);
    note_wait_returned(rip, rflags_get());
    c->seg_sel[1] = (u16)(((cs + (op64 ? 32 : 16)) & 0xfffc) | 3);
    c->seg_sel[2] = (u16)(((cs + (op64 ? 40 : 24)) & 0xfffc) | 3);
    c->x[4] = rsp;
    set_mode(3, !op64);
    c->elr = translate_here(rip, 0, 0, false);
}

static void do_sysret(void) {
    u64 rip = c->x[1];
    u64 op64 = c->x[R_S0];
    if (!(c->efer & 1)) {
        x86_ud();
        return;
    }
    if (!op64 && (c->seg_bad & (1u << SEG_ES | 1u << SEG_DS | 1u << SEG_FS | 1u << SEG_GS)))
        stop(STOP_UNSUPPORTED, rip_here(c->elr - 4), 8, 0, 0);
    if (!op64)
        rip = (u32)rip;
    if (!canonical(rip)) {
        x86_gp0();
        return;
    }
    note_event('R', rip, c->x[0], 0);
    note_wait_returned(rip, c->x[11]);
    u64 fl = (c->x[11] & 0x3C7FD7ULL) | RFLAGS_FIXED;
    rflags_set(fl);
    u16 base = (u16)((c->star >> 48) & 0xffff);
    c->seg_sel[1] = (u16)((op64 ? base + 16 : base) | 3);
    c->seg_sel[2] = (u16)((base + 8) | 3);
    set_mode(3, !op64);
    c->elr = translate_here(rip, 0, 0, false);
}

static void do_iret(void) {
    if (c->compat && c->x[R_S0] == 4) { // 32-bit code's own: no change of ring or mode here, or TCG has it
        u64 here = rip_here(c->elr - 4);
        // XNU normally returns through its 64-bit interrupt trampoline.
        // Leave supervisor IRETD's privilege-changing forms to TCG rather
        // than interpreting their stack as the ring3-only frame below.
        if(c->cpl!=3)stop(STOP_UNSUPPORTED,here,7,4,0);
        u32 f[3];
        if (!guest_read(c->x[4], f, 12, 4)) {
            Walk w = x86_walk(c->cr3, c->x[4], 4, false);
            if (w.ok) // the second page of the frame
                w = x86_walk(c->cr3, (c->x[4] | 0xfff) + 1, 4, false), raise_pf((c->x[4] | 0xfff) + 1, w.fault_err, here);
            else
                raise_pf(c->x[4], w.fault_err, here);
            return;
        }
        u32 cs = f[1] & 0xffff;
        u64 cd;
        if (!(cs & ~3u) || !desc_read(cs, &cd) || !(cd & DESC_S) || !(cd & DESC_CODE) || (cs & 3) != 3 || desc_dpl(cd) != 3 || !(cd & DESC_P)) {
            raise_gp(cs & ~3u, here);
            return;
        }
        if ((cd & DESC_L) || !(cd & DESC_D) || !desc_flat(cd) || (f[2] & RF_VM))
            stop(STOP_UNSUPPORTED, here, 7, cs, cd);
        u64 cur = rflags_get(), mask = RF_ARITH | RF_DF | RF_TF | RF_NT | RF_RF | RF_AC | (1ULL << 21);
        if (((cur >> 12) & 3) == 3)
            mask |= RF_IF;
        u64 fl = (cur & ~mask) | (f[2] & mask) | RFLAGS_FIXED;
        if (fl & RF_TF)
            stop(STOP_UNSUPPORTED, here, 9, fl, 0);
        rflags_set(fl);
        c->x[4] = (u32)(c->x[4] + 12);
        c->seg_sel[1] = (u16)cs;
        c->elr = translate_here(f[0], 0, 0, false);
        return;
    }
    if (c->x[R_S0] != 8)
        stop(STOP_UNSUPPORTED, rip_here(c->elr - 4), 7, c->x[R_S0], 0); // 16 or 32-bit iret
    c->stat_iret++;
    u64 f[5];
    if (!guest_read(c->x[4], f, 40, c->cpl == 3 ? 4 : 0)) {
        Walk w = x86_walk(c->cr3, c->x[4], c->cpl == 3 ? 4 : 0, false);
        raise_pf(c->x[4], w.fault_err, rip_here(c->elr - 4));
        return;
    }
    u64 rip = f[0], rfl = f[2], rsp = f[3];
    note_event('I', 0, rip, (u32)f[1] & 0xffff);
    u32 cs = (u32)f[1] & 0xffff, ss = (u32)f[4] & 0xffff;
    u32 new_cpl = cs & 3;
    if (new_cpl == 3)
        note_wait_returned(rip, rfl);
    if (new_cpl < c->cpl) {
        raise_gp(cs & ~3u, rip_here(c->elr - 4));
        return;
    }
    u64 cd;
    if (!desc_read(cs, &cd) || !(cd & (1ULL << 47)) || !(cd & (1ULL << 44)) || !(cd & (1ULL << 43))) {
        raise_gp(cs & ~3u, rip_here(c->elr - 4));
        return;
    }
    bool to_compat = !(cd & DESC_L);
    if (to_compat) {
        if (!compat_entry_ok(cd, ss, new_cpl, rip_here(c->elr - 4)))
            return;
        rip = (u32)rip;
    }
    if (!canonical(rip)) {
        raise_gp(0, rip_here(c->elr - 4));
        return;
    }
    u64 mask = RF_ARITH | RF_DF | RF_TF | RF_NT | RF_RF | RF_AC | (1ULL << 21);
    u64 cur = rflags_get();
    u32 iopl = (u32)(cur >> 12) & 3;
    if (c->cpl == 0)
        mask |= RF_IOPL | RF_IF;
    else if (c->cpl <= iopl)
        mask |= RF_IF;
    u64 fl = (cur & ~mask) | (rfl & mask) | RFLAGS_FIXED;
    if (fl & RF_TF)
        stop(STOP_UNSUPPORTED, rip_here(c->elr - 4), 9, fl, 0); // single-step trap flag
    rflags_set(fl);
    c->x[4] = rsp;
    c->seg_sel[1] = (u16)cs;
    c->seg_sel[2] = (u16)ss;
    set_mode(new_cpl, to_compat);
    c->elr = translate_here(rip, 0, 0, false);
}

// The page of [va, va + n) that refused the access, as the fault it is.
static void raise_range_fault(u64 va, u32 n, u32 access, u64 here) {
    Walk w = x86_walk(c->cr3, va, access, false);
    if (w.ok) {
        va = (va | 0xfff) + 1;
        w = x86_walk(c->cr3, va, access, false);
    }
    if (w.ok)
        stop(STOP_UNSUPPORTED, here, 19, va, n);
    if (w.fault_err == ~0u)
        raise_gp(0, here);
    else
        raise_pf(va, w.fault_err, here);
}

// Ring-0 far jumps from 64-bit IDT handlers into 32-bit compatibility mode often
// arrive with a null SS (cleared by 64-bit interrupt delivery) or a temporary
// non-flat data selector (e.g. an interrupt during copyin/copyout) and immediately
// restore flat kernel selectors via mov r, imm + mov sreg, r. Stepping that
// pure-register selector-restore prefix directly inside EL1 avoids a TCG fallback
// and full soft-TLB flush on every single interrupt/syscall/fault in 32-bit XNU.
static bool try_compat_far_landing(u64 cd, u32 cs_sel, u64 off) {
    if (!(cd & DESC_D) || !desc_flat(cd))
        return false;
    u32 target = (u32)off;
    bool ss_ok = false;
    if (c->seg_sel[SEG_SS] & ~3u) {
        u64 sd;
        u32 cur_ss = c->seg_sel[SEG_SS];
        if (!desc_read(cur_ss, &sd) || (cur_ss & 3) != 0 || desc_dpl(sd) != 0 ||
            !(sd & DESC_S) || (sd & DESC_CODE) || !(sd & DESC_RW) || !(sd & DESC_P) ||
            !desc_flat(sd) || !(sd & DESC_D) || (sd & DESC_CONFORMING))
            return false;
        ss_ok = true;
    }
    Walk w = x86_walk(c->cr3, target, 16, false);
    if (!w.ok)
        return false;
    u32 avail = 4096 - (target & 0xfff);
    u32 nbytes = avail < 32 ? avail : 32;
    u8 code[32];
    if (!guest_read(target, code, nbytes, 0))
        return false;

    u32 gpr[8], commit_gpr[8];
    for (int i = 0; i < 8; i++)
        gpr[i] = (u32)c->x[i];
    u16 seg_sel[6], commit_sel[6];
    for (int i = 0; i < 6; i++)
        seg_sel[i] = c->seg_sel[i];
    seg_sel[1] = (u16)(cs_sel & ~3u);
    u32 seg_bad = c->seg_bad, commit_seg_bad = c->seg_bad;
    u64 fs_base = c->x[R_FS], gs_base = c->x[R_GS];
    u64 commit_fs = fs_base, commit_gs = gs_base;
    bool ss_shadow = false, commit_ss_shadow = false;
    bool has_commit = false;
    u32 pos = 0, commit_pos = 0;

    for (int step = 0; step < 12 && pos < nbytes; step++) {
        u8 b0 = code[pos];
        if (b0 >= 0xB8 && b0 <= 0xBF) { // mov r32, imm32
            if (pos + 5 > nbytes)
                break;
            u32 imm;
            memcpy(&imm, code + pos + 1, 4);
            gpr[b0 - 0xB8] = imm;
            pos += 5;
            ss_shadow = false;
        } else if (b0 == 0x66 && pos + 4 <= nbytes && code[pos + 1] >= 0xB8 && code[pos + 1] <= 0xBF) { // mov r16, imm16
            u16 imm;
            memcpy(&imm, code + pos + 2, 2);
            u32 r = code[pos + 1] - 0xB8;
            gpr[r] = (gpr[r] & 0xFFFF0000u) | imm;
            pos += 4;
            ss_shadow = false;
        } else if (b0 == 0x8E && pos + 2 <= nbytes && (code[pos + 1] >> 6) == 3) { // mov sreg, r16/r32
            u8 modrm = code[pos + 1];
            u32 sr = (modrm >> 3) & 7, rm = modrm & 7;
            if (sr == 1 || sr >= 6)
                break;
            u16 sel = (u16)gpr[rm];
            bool null = !(sel & ~3u);
            u64 d = 0;
            if (sr == SEG_SS) {
                if (null || (sel & 3) != 0 || !desc_read(sel, &d) || desc_dpl(d) != 0 ||
                    !(d & DESC_S) || (d & DESC_CODE) || !(d & DESC_RW) || !(d & DESC_P) ||
                    !desc_flat(d) || !(d & DESC_D) || (d & DESC_CONFORMING))
                    break;
                seg_sel[SEG_SS] = sel;
                ss_ok = true;
                ss_shadow = true;
            } else {
                if (!null) {
                    if (!desc_read(sel, &d))
                        break;
                    bool is_code = d & DESC_CODE, conforming = is_code && (d & DESC_CONFORMING);
                    if (!(d & DESC_S) || (is_code && !(d & DESC_RW)) || (!conforming && desc_dpl(d) < (sel & 3)) || !(d & DESC_P))
                        break;
                }
                u32 mask = (1u << sr) | (1u << (sr + 8));
                u32 new_bad = (seg_bad & ~mask) |
                    engine_compat_segment_bad(sr, sel, (u32)(d >> 32), desc_base(d), desc_limit(d));
                if (has_commit && (engine_compat_segments_bad(new_bad, 0) & (1u << sr)))
                    break;
                seg_bad = new_bad;
                seg_sel[sr] = sel;
                if (sr == SEG_FS)
                    fs_base = null ? 0 : desc_base(d);
                else if (sr == SEG_GS)
                    gs_base = null ? 0 : desc_base(d);
                ss_shadow = false;
            }
            pos += 2;
            if (ss_ok && !engine_compat_segments_bad(seg_bad, 0) && pos < avail) {
                has_commit = true;
                commit_pos = pos;
                for (int i = 0; i < 8; i++)
                    commit_gpr[i] = gpr[i];
                for (int i = 0; i < 6; i++)
                    commit_sel[i] = seg_sel[i];
                commit_seg_bad = seg_bad;
                commit_fs = fs_base;
                commit_gs = gs_base;
                commit_ss_shadow = ss_shadow;
            }
        } else {
            break;
        }
    }
    if (!has_commit)
        return false;

    for (int i = 0; i < 8; i++)
        c->x[i] = commit_gpr[i];
    for (int i = 0; i < 6; i++)
        c->seg_sel[i] = commit_sel[i];
    c->seg_bad = commit_seg_bad;
    c->x[R_FS] = commit_fs;
    c->x[R_GS] = commit_gs;
    u64 next_rip = (u32)(target + commit_pos);
    if (commit_ss_shadow)
        c->irq_shadow_rip = next_rip;
    set_mode(0, true);
    c->elr = translate_here(next_rip, 0, 0, false);
    return true;
}

// Same-privilege ring 3 transfers and flat ring 0 jumps into/out of compatibility
// mode. Ring 0 calls/returns, gates, other rings and 16-bit forms remain on TCG.
static void do_far(void) {
    u64 here = rip_here(c->elr - 4), off = c->x[R_S0], arg = c->x[R_S2], sp = c->x[4];
    u32 kind = arg & 3, opsz = (arg >> 8) & 15, imm = (u32)(arg >> 16) & 0xffff, sel = (u32)c->x[R_S1] & 0xffff, access = c->cpl == 3 ? 4 : 0;
    u64 cd;
    u8 mem[16];
    u32 privilege = c->cpl;
    if (opsz == 2 || (privilege != 3 && !(privilege == 0 && kind == 2)))
        stop(STOP_UNSUPPORTED, here, 18, sel, opsz);
    if (kind == 0) { // retf: selector and offset from the stack, which moves last
        if (!guest_read(sp, mem, opsz * 2, access)) {
            raise_range_fault(sp, opsz * 2, access, here);
            return;
        }
        off = 0;
        memcpy(&off, mem, opsz);
        sel = *(u16 *)(mem + opsz);
    }
    if (!(sel & ~3u)) {
        raise_gp(0, here);
        return;
    }
    if (!desc_read(sel, &cd)) {
        raise_gp(sel & ~3u, here);
        return;
    }
    if (!(cd & DESC_S))
        stop(STOP_UNSUPPORTED, here, 18, sel, cd); // a call gate
    u32 rpl = sel & 3, dpl = desc_dpl(cd);
    bool conforming = cd & DESC_CONFORMING;
    if (privilege == 0 && conforming)
        stop(STOP_UNSUPPORTED, here, 18, sel, cd);
    bool allowed = privilege == 0 ? rpl == 0 && dpl == 0 :
        kind == 0 ? rpl == 3 && (conforming ? dpl <= 3 : dpl == 3) : (conforming ? dpl <= 3 : dpl == 3);
    if (!(cd & DESC_CODE) || !allowed) {
        raise_gp(sel & ~3u, here);
        return;
    }
    if (!(cd & DESC_P)) {
        deliver(11, sel & ~3u, true, here, false);
        return;
    }
    bool to_compat = !(cd & DESC_L);
    if (to_compat && !(cd & DESC_D))
        stop(STOP_UNSUPPORTED, here, 18, sel, cd);
    if (to_compat) {
        // A long-mode kernel may jump with a null SS or temporary non-flat data
        // selector and immediately restore flat kernel selectors at the landing
        // pad. Handle that pure-register restore prefix inside EL1 when valid;
        // otherwise fall back to TCG rather than manufacturing #GP in compat_entry_ok.
        if (privilege == 0 && kind == 2 &&
            (!(c->seg_sel[SEG_SS] & ~3u) || engine_compat_segments_bad(c->seg_bad, 0))) {
            if (try_compat_far_landing(cd, sel, off))
                return;
        }
        if (privilege == 0 && !(c->seg_sel[SEG_SS] & ~3u))
            stop(STOP_UNSUPPORTED, here, 18, sel, cd);
        if (!compat_entry_ok(cd, c->seg_sel[SEG_SS], privilege, here))
            return;
        off = (u32)off;
    } else if (!canonical(off)) {
        raise_gp(0, here);
        return;
    }
    if (kind == 1) { // call: the old CS above the old rip, at the old width
        u64 at = sp - opsz * 2, ret = next_rip_lit(), old_cs = c->seg_sel[1];
        if (c->compat)
            at = (u32)at;
        memcpy(mem, &ret, opsz);
        memset(mem + opsz, 0, opsz);
        memcpy(mem + opsz, &old_cs, 2);
        if (!guest_write(at, mem, opsz * 2, access)) {
            raise_range_fault(at, opsz * 2, access | 2, here);
            return;
        }
        sp = at;
    } else if (kind == 0)
        sp += opsz * 2 + imm;
    c->x[4] = c->compat ? (u32)sp : sp;
    c->seg_sel[1] = (u16)((sel & ~3u) | privilege);
    set_mode(privilege, to_compat);
    c->elr = translate_here(off, 0, 0, false);
}

// 32-bit XNU (Mac OS X 10.4-10.6) copies across its 4GB/4GB user/kernel split
// by loading a non-zero-base window selector (USER_WINDOW_SEL / PHYS_WINDOW_SEL)
// into DS or ES, executing a short rep movsl/movsb sequence, and immediately
// restoring DS and ES to flat kernel data. Stepping that short bounded sequence
// atomically in EL1 avoids hundreds of thousands of TCG fallbacks and TLB flushes.
static bool read_guest_no_ad(u64 va, void *out, u32 n, u32 access) {
    u8 *o = out;
    while (n) {
        Walk w = x86_walk(c->cr3, va, access, false);
        if (!w.ok || !is_ram(w.gpa) || is_direct(w.gpa))
            return false;
        u32 chunk = 4096 - (u32)(va & 0xfff);
        if (chunk > n)
            chunk = n;
        memcpy(o, RAM(w.gpa), chunk);
        o += chunk;
        va += chunk;
        n -= chunk;
    }
    return true;
}

static bool try_compat_copy_window(u32 init_sr, u16 init_sel, u64 init_d, u32 old_seg_bad) {
    if (!(init_d & DESC_S) || (init_d & DESC_CODE) || (init_d & DESC_CONFORMING) || !(init_d & DESC_P))
        return false;
    // All other segments must already be valid flat compat segments (true while running in compat mode).
    if (engine_compat_segments_bad(old_seg_bad, 0))
        return false;

    u32 gpr[8];
    for (int i = 0; i < 8; i++)
        gpr[i] = (u32)c->x[i];
    u16 seg_sel[6];
    u64 seg_base[6];
    u32 seg_limit[6];
    bool seg_wr[6];
    for (int i = 0; i < 6; i++) {
        seg_sel[i] = c->seg_sel[i];
        seg_base[i] = 0;
        seg_limit[i] = 0xffffffffu;
        seg_wr[i] = true;
    }
    seg_sel[init_sr] = init_sel;
    seg_base[init_sr] = desc_base(init_d);
    seg_limit[init_sr] = (u32)desc_limit(init_d);
    seg_wr[init_sr] = (init_d & DESC_RW) != 0;
    u32 seg_bad = c->seg_bad; // already updated by seg_note(init_sr, init_d, init_sel)

    struct { u32 addr, val; } pushes[4];
    u32 npushes = 0;
    struct { u32 src, dst, len; } copies[4];
    u32 ncopies = 0;
    u32 total_copy = 0;
    u32 arg_reads[4];
    u32 narg_reads = 0;

    bool df = c->df < 0;
    bool flags_unknown = false;
    bool flags_xor_zero = false;
    u32 ip = (u32)next_rip_lit();
    bool done = false;

    for (int step = 0; step < 48; step++) {
        u8 ins[8];
        u32 avail = 4096 - (ip & 0xfff);
        u32 nfetch = avail < 8 ? avail : 8;
        if (!read_guest_no_ad(ip, ins, nfetch, 16))
            return false;
        u8 b0 = ins[0];
        if (b0 == 0x90) { // nop
            ip += 1;
        } else if (b0 == 0xEB) { // jmp rel8
            if (nfetch < 2) return false;
            ip = (u32)(ip + 2 + (int32_t)(int8_t)ins[1]);
        } else if (b0 == 0xE9) { // jmp rel32
            if (nfetch < 5) return false;
            int32_t rel;
            memcpy(&rel, ins + 1, 4);
            ip = (u32)(ip + 5 + rel);
        } else if (b0 >= 0x50 && b0 <= 0x57) { // push r32
            if (npushes >= 4 || gpr[4] < 4) return false;
            u32 val = gpr[b0 - 0x50];
            gpr[4] -= 4;
            pushes[npushes].addr = gpr[4];
            pushes[npushes].val = val;
            npushes++;
            ip += 1;
        } else if (b0 == 0x8B && nfetch >= 3 && (ins[1] & 7) == 4 && ins[2] == 0x24) {
            // mov r32, [esp] or mov r32, [esp + disp8]
            u32 mod = ins[1] >> 6, reg = (ins[1] >> 3) & 7;
            u32 ilen;
            int32_t disp = 0;
            if (mod == 0) {
                ilen = 3;
            } else if (mod == 1) {
                if (nfetch < 4) return false;
                disp = (int8_t)ins[3];
                ilen = 4;
            } else {
                return false;
            }
            u64 addr64 = (u64)gpr[4] + (int64_t)disp;
            if (addr64 > 0xfffffffcULL) return false;
            u32 addr = (u32)addr64;
            for (u32 i = 0; i < npushes; i++) {
                if (addr + 4 > pushes[i].addr && pushes[i].addr + 4 > addr)
                    return false;
            }
            u32 val;
            if (!read_guest_no_ad(addr, &val, 4, 0))
                return false;
            if (narg_reads < 4)
                arg_reads[narg_reads++] = addr;
            gpr[reg] = val;
            ip += ilen;
        } else if (b0 == 0xFC) { // cld
            df = false;
            ip += 1;
        } else if (b0 == 0x89 && nfetch >= 2 && (ins[1] >> 6) == 3) { // mov r32, r32
            u32 reg = (ins[1] >> 3) & 7, rm = ins[1] & 7;
            gpr[rm] = gpr[reg];
            ip += 2;
        } else if (b0 == 0xC1 && nfetch >= 3 && (ins[1] & 0xF8) == 0xE8) { // shr r32, imm8
            u32 rm = ins[1] & 7, sh = ins[2] & 31;
            if (sh) {
                gpr[rm] >>= sh;
                flags_unknown = true;
                flags_xor_zero = false;
            }
            ip += 3;
        } else if (b0 == 0x83 && nfetch >= 3 && (ins[1] & 0xF8) == 0xE0) { // and r32, imm8
            u32 rm = ins[1] & 7;
            gpr[rm] &= (u32)(int32_t)(int8_t)ins[2];
            flags_unknown = true;
            flags_xor_zero = false;
            ip += 3;
        } else if (b0 == 0x31 && nfetch >= 2 && (ins[1] >> 6) == 3 && ((ins[1] >> 3) & 7) == (ins[1] & 7)) {
            // xor r32, r32 (zeroing idiom)
            gpr[ins[1] & 7] = 0;
            flags_unknown = false;
            flags_xor_zero = true;
            ip += 2;
        } else if (b0 == 0xF3 && nfetch >= 2 && (ins[1] == 0xA4 || ins[1] == 0xA5)) {
            // rep movsb / rep movsl
            if (df) return false;
            u32 esz = ins[1] == 0xA5 ? 4 : 1;
            u32 cnt = gpr[1];
            if (cnt) {
                u64 bytes = (u64)cnt * esz;
                if (bytes > 65536 || total_copy + bytes > 65536)
                    return false;
                if (!seg_wr[SEG_ES])
                    return false;
                if ((u64)gpr[6] + bytes > 0x100000000ULL || (u64)gpr[6] + bytes - 1 > seg_limit[SEG_DS])
                    return false;
                if ((u64)gpr[7] + bytes > 0x100000000ULL || (u64)gpr[7] + bytes - 1 > seg_limit[SEG_ES])
                    return false;
                u64 src_lin = (u32)(seg_base[SEG_DS] + gpr[6]);
                u64 dst_lin = (u32)(seg_base[SEG_ES] + gpr[7]);
                if (src_lin + bytes > 0x100000000ULL || dst_lin + bytes > 0x100000000ULL)
                    return false;
                if (ncopies > 0 &&
                    copies[ncopies - 1].src + copies[ncopies - 1].len == (u32)src_lin &&
                    copies[ncopies - 1].dst + copies[ncopies - 1].len == (u32)dst_lin) {
                    copies[ncopies - 1].len += (u32)bytes;
                } else {
                    if (ncopies >= 4) return false;
                    copies[ncopies].src = (u32)src_lin;
                    copies[ncopies].dst = (u32)dst_lin;
                    copies[ncopies].len = (u32)bytes;
                    ncopies++;
                }
                total_copy += (u32)bytes;
                gpr[6] += (u32)bytes;
                gpr[7] += (u32)bytes;
                gpr[1] = 0;
            }
            ip += 2;
        } else if ((b0 == 0x66 && nfetch >= 3 && ins[1] == 0x8C && (ins[2] >> 6) == 3) ||
                   (b0 == 0x8C && nfetch >= 2 && (ins[1] >> 6) == 3)) {
            // mov r16/r32, sreg
            bool op16 = b0 == 0x66;
            u8 modrm = op16 ? ins[2] : ins[1];
            u32 sr = (modrm >> 3) & 7, rm = modrm & 7;
            if (sr >= 6) return false;
            gpr[rm] = op16 ? ((gpr[rm] & 0xFFFF0000u) | seg_sel[sr]) : seg_sel[sr];
            ip += op16 ? 3 : 2;
        } else if (b0 == 0x8E && nfetch >= 2 && (ins[1] >> 6) == 3) {
            // mov sreg, r16/r32
            u32 sr = (ins[1] >> 3) & 7, rm = ins[1] & 7;
            if (sr != SEG_DS && sr != SEG_ES)
                return false;
            u16 sel = (u16)gpr[rm];
            if (!(sel & ~3u))
                return false;
            u64 d = 0;
            if (!desc_read(sel, &d))
                return false;
            u32 rpl = sel & 3, dpl = desc_dpl(d);
            bool code = d & DESC_CODE, conforming = code && (d & DESC_CONFORMING);
            if (!(d & DESC_S) || (code && !(d & DESC_RW)) || (!conforming && dpl < rpl) || !(d & DESC_P))
                return false;
            if (code || (d & DESC_CONFORMING))
                return false;
            u32 mask = (1u << sr) | (1u << (sr + 8));
            seg_bad = (seg_bad & ~mask) |
                engine_compat_segment_bad(sr, sel, (u32)(d >> 32), desc_base(d), desc_limit(d));
            seg_sel[sr] = sel;
            seg_base[sr] = desc_base(d);
            seg_limit[sr] = (u32)desc_limit(d);
            seg_wr[sr] = (d & DESC_RW) != 0;
            ip += 2;
            if (!engine_compat_segments_bad(seg_bad, 0)) {
                done = true;
                break;
            }
        } else {
            return false;
        }
    }
    if (!done || flags_unknown)
        return false;

    // Verify no virtual overlap between copies and stack pushes, or between copy src and dst.
    for (u32 i = 0; i < ncopies; i++) {
        u64 s0 = copies[i].src, s1 = s0 + copies[i].len;
        u64 d0 = copies[i].dst, d1 = d0 + copies[i].len;
        if (s1 > d0 && d1 > s0)
            return false;
        for (u32 j = 0; j < ncopies; j++) {
            if (i != j) {
                u64 os0 = copies[j].src, os1 = os0 + copies[j].len;
                u64 od0 = copies[j].dst, od1 = od0 + copies[j].len;
                if ((d1 > os0 && os1 > d0) || (d1 > od0 && od1 > d0))
                    return false;
            }
        }
        for (u32 j = 0; j < npushes; j++) {
            u64 p0 = pushes[j].addr, p1 = p0 + 4;
            if ((s1 > p0 && p1 > s0) || (d1 > p0 && p1 > d0))
                return false;
        }
    }

    mon_lock();
    // Pass 1: read-only pre-flight (no A/D bits touched on failure).
    for (u32 i = 0; i < npushes; i++) {
        u32 a = pushes[i].addr, left = 4;
        while (left) {
            Walk w = x86_walk(c->cr3, a, 2, false);
            if (!w.ok || !is_ram(w.gpa) || is_direct(w.gpa) || (page_info[w.gpa >> 12] & (PI_CODE | PI_PT))) {
                mon_unlock();
                return false;
            }
            u32 chunk = 4096 - (a & 0xfff);
            if (chunk > left) chunk = left;
            a += chunk;
            left -= chunk;
        }
    }
    for (u32 i = 0; i < ncopies; i++) {
        u32 s = copies[i].src, d = copies[i].dst, left = copies[i].len;
        while (left) {
            Walk ws = x86_walk(c->cr3, s, 0, false);
            Walk wd = x86_walk(c->cr3, d, 2, false);
            if (!ws.ok || !is_ram(ws.gpa) || is_direct(ws.gpa) ||
                !wd.ok || !is_ram(wd.gpa) || is_direct(wd.gpa) ||
                (page_info[wd.gpa >> 12] & (PI_CODE | PI_PT)) ||
                (ws.gpa >> 12) == (wd.gpa >> 12)) {
                mon_unlock();
                return false;
            }
            u32 cs = 4096 - (s & 0xfff), cd = 4096 - (d & 0xfff);
            u32 chunk = cs < cd ? cs : cd;
            if (chunk > left) chunk = left;
            s += chunk;
            d += chunk;
            left -= chunk;
        }
    }
    // Verify the final landing IP is also executable before committing.
    Walk wip = x86_walk(c->cr3, ip, 16, false);
    if (!wip.ok || !is_ram(wip.gpa) || is_direct(wip.gpa)) {
        mon_unlock();
        return false;
    }

    // Pass 2: commit A/D bits, stack pushes, and copies.
    for (u32 i = 0; i < narg_reads; i++)
        (void)x86_walk(c->cr3, arg_reads[i], 0, true);
    for (u32 i = 0; i < npushes; i++) {
        u32 a = pushes[i].addr, left = 4;
        const u8 *srcp = (const u8 *)&pushes[i].val;
        while (left) {
            Walk w = x86_walk(c->cr3, a, 2, true);
            u32 chunk = 4096 - (a & 0xfff);
            if (chunk > left) chunk = left;
            memcpy(RAM(w.gpa), srcp, chunk);
            srcp += chunk;
            a += chunk;
            left -= chunk;
        }
    }
    for (u32 i = 0; i < ncopies; i++) {
        u32 s = copies[i].src, d = copies[i].dst, left = copies[i].len;
        while (left) {
            Walk ws = x86_walk(c->cr3, s, 0, true);
            Walk wd = x86_walk(c->cr3, d, 2, true);
            u32 cs = 4096 - (s & 0xfff), cd = 4096 - (d & 0xfff);
            u32 chunk = cs < cd ? cs : cd;
            if (chunk > left) chunk = left;
            memcpy(RAM(wd.gpa), RAM(ws.gpa), chunk);
            s += chunk;
            d += chunk;
            left -= chunk;
        }
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (int i = 0; i < 8; i++)
        c->x[i] = gpr[i];
    for (int i = 0; i < 6; i++)
        c->seg_sel[i] = seg_sel[i];
    c->seg_bad = seg_bad;
    u64 fl = rflags_get();
    if (df) fl |= RF_DF;
    else fl &= ~RF_DF;
    if (flags_xor_zero)
        fl = (fl & ~RF_ARITH) | RF_ZF | RF_PF;
    rflags_set(fl);
    mon_unlock();

    c->elr = translate_here(ip, 0, 0, false);
    return true;
}

// mov to a segment register, or pop. In 64-bit mode es, ds and ss do nothing but be noted; fs and gs take their base. In compatibility mode these are the
// checks of a real load, since nothing else will make them.
static void do_mov_seg(void) {
    u32 sr = (u32)c->x[R_S0] & 7, pop = (u32)(c->x[R_S0] >> 8) & 15, sel = (u32)c->x[R_S1] & 0xffff;
    u64 here = rip_here(c->elr - 4), d = 0;
    bool null = !(sel & ~3u);
    if (sr == 1) {
        x86_ud();
        return;
    }
    bool got = !null && desc_read(sel, &d);
    if (!null && !got && (c->compat || sr >= SEG_FS)) {
        raise_gp(sel & ~3u, here);
        return;
    }
    if (c->compat) {
        u32 rpl = sel & 3, dpl = desc_dpl(d), err = sel & ~3u;
        if (sr == SEG_SS) {
            if (null || rpl != c->cpl || dpl != c->cpl || !(d & DESC_S) || (d & DESC_CODE) || !(d & DESC_RW)) {
                raise_gp(err, here);
                return;
            }
            if (!(d & DESC_P)) {
                deliver(12, err, true, here, false);
                return;
            }
            if (!desc_flat(d) || !(d & DESC_D) || (d & DESC_CONFORMING))
                stop(STOP_UNSUPPORTED, here, 13, sel, d);
        } else if (!null) {
            bool code = d & DESC_CODE, conforming = code && (d & DESC_CONFORMING);
            if (!(d & DESC_S) || (code && !(d & DESC_RW)) || (!conforming && (dpl<c->cpl||dpl<rpl))) {
                raise_gp(err, here);
                return;
            }
            if (!(d & DESC_P)) {
                deliver(11, err, true, here, false);
                return;
            }
        }
        if (sr != SEG_SS) {
            u32 old_seg_bad = c->seg_bad;
            seg_note(sr, d, (u16)sel);
            if (engine_compat_segments_bad(c->seg_bad,c->cpl)&(1u<<sr)) {
                if (c->cpl == 0 && !pop && !null && (sr == SEG_DS || sr == SEG_ES) &&
                    try_compat_copy_window(sr, (u16)sel, d, old_seg_bad))
                    return;
                stop(STOP_UNSUPPORTED, here, 13, sel, d); // TCG makes the load, and keeps the vCPU until the register changes
            }
        }
    } else if (sr != SEG_SS) {
        seg_note(sr, got ? d : 0, (u16)sel);
    }
    c->seg_sel[sr] = (u16)sel;
    // The exposed CPU is Intel: a null FS/GS load clears the hidden base
    // even in 64-bit code. Tiger expects this in its return trampoline.
    if (sr >= SEG_FS)
        c->x[sr == SEG_FS ? R_FS : R_GS] = null ? 0 : desc_base(d);
    if (pop)
        c->x[4] = c->compat ? (u32)(c->x[4] + pop) : c->x[4] + pop;
    if (sr == SEG_SS && c->compat)
        c->irq_shadow_rip = next_rip_lit(); // interrupts wait for the instruction after a load of ss
}

static void do_popf(void) {
    u64 v = c->x[R_S0], next_rsp = c->x[R_S1];
    u64 sz = c->x[R_S2];
    u64 cur = rflags_get();
    u32 iopl = (u32)(cur >> 12) & 3;
    u64 mask = RF_ARITH | RF_DF | RF_TF | RF_NT | RF_AC | (1ULL << 21);
    if (c->cpl == 0)
        mask |= RF_IOPL | RF_IF;
    else if (c->cpl <= iopl)
        mask |= RF_IF;
    if (sz == 2)
        mask &= 0xffff;
    u64 fl = (cur & ~mask) | (v & mask) | RFLAGS_FIXED;
    if (fl & RF_TF)
        stop(STOP_UNSUPPORTED, rip_here(c->elr - 4), 9, fl, 0);
    rflags_set(fl);
    c->x[4] = next_rsp;
}

// Unsupported CR4 bits stop rather than half work. MCE, PCE, FSGSBASE and OSXSAVE ask nothing of this monitor: it raises no machine checks, and rdpmc,
// {rd,wr}{fs,gs}base and the xsave family stop anyway, where CR4 is checked by whoever runs them.
#define CR4_OK ((1ULL << 5) | (1ULL << 7) | (1ULL << 9) | (1ULL << 10) | (1ULL << 16) | (1ULL << 17) | (1ULL << 20) | (1ULL << 3) | (1ULL << 4) | (1ULL << 2) | (1ULL << 6) | (1ULL << 8) | (1ULL << 18))

static void do_mov_cr_write(void) {
    u64 cr = c->x[R_S0], v = c->x[R_S1];
    switch (cr) {
        case 0: {
            if ((v & 0x80000001ULL) != 0x80000001ULL)
                stop(STOP_UNSUPPORTED, rip_here(c->elr - 4), 10, v, 0); // paging or protection off
            pt_retain_release();
            u64 old = c->cr0;
            c->cr0 = v;
            fp_trap_sync();
            if ((old ^ v) & (1ULL << 16)) {
                view_switch(cr3_key(c->cr3), view_mode());
                u64 next = next_rip_lit();
                c->elr = translate_here(next, 0, 0, false);
            }
            break;
        }
        case 2:
            c->cr2 = v;
            break;
        case 3: {
            c->stat_cr3++;
            pt_retain_release();
            u64 next = next_rip_lit();
            note_event('C', next, v, 0);
            c->cr3 = v & ~(1ULL << 63);
            // The shadow stays in step with x86 tables through write protection, so a flush needs no work: the x86 TLB
            // may always be emptier than software assumed, and here it simply never holds a stale entry.
            view_switch(cr3_key(c->cr3), view_mode());
            c->elr = translate_here(next, 0, 0, false);
            break;
        }
        case 4:
            if (v & ~CR4_OK)
                stop(STOP_UNSUPPORTED, rip_here(c->elr - 4), 11, v, 0);
            pt_retain_release();
            c->cr4 = v;
            break;
        case 8:
            if (c->hybrid && !c->apic_enabled)
                stop(STOP_FALLBACK, rip_here(c->elr - 4), FB_CR8, 0, 0);
            c->apic_tpr = (u32)(v & 15) << 4;
            break;
    }
}

#define MSR_EFER 0xC0000080u
#define MSR_STAR 0xC0000081u
#define MSR_LSTAR 0xC0000082u
#define MSR_CSTAR 0xC0000083u
#define MSR_SFMASK 0xC0000084u
#define MSR_FS 0xC0000100u
#define MSR_GS 0xC0000101u
#define MSR_KGS 0xC0000102u
#define MSR_TSC_AUX 0xC0000103u
#define MSR_TSC 0x10u
#define MSR_APIC_BASE 0x1Bu
#define MSR_TSC_DEADLINE 0x6E0u
#define MSR_SYSENTER_CS 0x174u
#define MSR_SYSENTER_ESP 0x175u
#define MSR_SYSENTER_EIP 0x176u

// The 24 MHz counter in nanoseconds, then at the guest's TSC rate, in the same steps as QEMU's cpu_get_tsc so TCG and the engine agree.
static inline u64 tsc_now(void) {
    u64 ns = (RSR(cntvct_el0) + c->tsc_counter_offset) * 125 / 3 + c->tsc_ns_offset;
    return ns + ns * c->tsc_num / c->tsc_den + c->tsc_offset;
}

// The MSRs that live here in hybrid mode. Everything else, including the APIC's and the TSC's, is QEMU's.
static bool msr_is_monitors(u32 m) {
    return m == MSR_EFER || m == MSR_STAR || m == MSR_LSTAR || m == MSR_CSTAR || m == MSR_SFMASK || m == MSR_FS || m == MSR_GS || m == MSR_KGS || m == MSR_TSC_AUX || m == MSR_SYSENTER_CS || m == MSR_SYSENTER_ESP || m == MSR_SYSENTER_EIP;
}

static bool rdmsr(u32 m, u64 *v) {
    switch (m) {
        case MSR_EFER:
            *v = c->efer;
            return true;
        case MSR_STAR:
            *v = c->star;
            return true;
        case MSR_LSTAR:
            *v = c->lstar;
            return true;
        case MSR_CSTAR:
            *v = c->cstar;
            return true;
        case MSR_SFMASK:
            *v = c->sfmask;
            return true;
        case MSR_FS:
            *v = c->x[R_FS];
            return true;
        case MSR_GS:
            *v = c->x[R_GS];
            return true;
        case MSR_KGS:
            *v = c->kernel_gs_base;
            return true;
        case MSR_TSC_AUX:
            *v = c->tsc_aux;
            return true;
        case MSR_SYSENTER_CS:
            *v = c->sysenter_cs;
            return true;
        case MSR_SYSENTER_ESP:
            *v = c->sysenter_esp;
            return true;
        case MSR_SYSENTER_EIP:
            *v = c->sysenter_eip;
            return true;
        case MSR_TSC:
            *v = tsc_now();
            return true;
        case MSR_APIC_BASE:
            *v = c->apic_base | (c->apic_enabled ? 1ULL << 11 : 0) | 1ULL << 8;
            return true;
        case MSR_TSC_DEADLINE:
            *v = c->apic_tsc_deadline;
            return true;
    }
    c->req_a[0] = m;
    hostcall(HC_RDMSR);
    *v = c->req_r[0];
    return !c->req_r[1];
}

static bool wrmsr(u32 m, u64 v) {
    switch (m) {
        case MSR_EFER:
            c->efer = v;
            return true;
        case MSR_STAR:
            c->star = v;
            return true;
        case MSR_LSTAR:
            c->lstar = v;
            return true;
        case MSR_CSTAR:
            c->cstar = v;
            return true;
        case MSR_SFMASK:
            c->sfmask = v;
            return true;
        case MSR_FS:
            c->x[R_FS] = v;
            return true;
        case MSR_GS:
            c->x[R_GS] = v;
            return true;
        case MSR_KGS:
            c->kernel_gs_base = v;
            return true;
        case MSR_TSC_AUX:
            if (v >> 32)
                return false; // bits 63:32 are reserved: #GP(0), SDM volume 4 table 2-2. QEMU's TCG takes them, so one written there can still come back
            c->tsc_aux = v;
            return true;
        case MSR_SYSENTER_CS:
            c->sysenter_cs = v;
            return true;
        case MSR_SYSENTER_ESP:
            c->sysenter_esp = v;
            return true;
        case MSR_SYSENTER_EIP:
            c->sysenter_eip = v;
            return true;
        case MSR_APIC_BASE:
            c->apic_base = v & 0xFFFFF000ULL;
            c->apic_enabled = (v >> 11) & 1;
            return true;
        case MSR_TSC_DEADLINE: {
            c->apic_tsc_deadline = v;
            if (((c->apic_lvt_timer >> 17) & 3) == 2) {
                u64 now = tsc_now();
                c->apic_deadline_cnt = !v ? 0 : apic_cnt() + (v > now ? (v - now) * 3 / 125 : 0) + 1;
                apic_timer_arm();
            }
            return true;
        }
    }
    c->req_a[0] = m;
    c->req_a[1] = v;
    hostcall(HC_WRMSR);
    return !c->req_r[1];
}

// FPCR: RMode from MXCSR.RC, FZ, FIZ from DAZ, and always AH and NEP.
static void mxcsr_apply(u32 v) {
    static const u8 rc_map[4] = {0, 2, 1, 3};
    u64 fpcr = 2 | 4;
    if (v & 0x40)
        fpcr |= 1;
    if (v & 0x8000)
        fpcr |= 1ULL << 24;
    fpcr |= (u64)rc_map[(v >> 13) & 3] << 22;
    WSR(S3_3_C4_C4_0, fpcr);
    u64 fpsr = 0;
    if (v & 1)
        fpsr |= 1;
    if (v & 4)
        fpsr |= 2;
    if (v & 8)
        fpsr |= 4;
    if (v & 16)
        fpsr |= 8;
    if (v & 32)
        fpsr |= 16;
    if (v & 2)
        fpsr |= 128;
    WSR(S3_3_C4_C4_1, fpsr);
    c->mxcsr = v & 0xFFC0;
}

static u32 mxcsr_read(void) {
    u64 s = RSR(S3_3_C4_C4_1);
    u32 v = c->mxcsr;
    if (s & 1)
        v |= 1;
    if (s & 2)
        v |= 4;
    if (s & 4)
        v |= 8;
    if (s & 8)
        v |= 16;
    if (s & 16)
        v |= 32;
    if (s & 128)
        v |= 2;
    return v;
}

// CR0.TS: lazy FP switching in a real kernel relies on #NM. FPEN traps EL0's SIMD to EL1, whichever x86 instruction it belongs to.
static void fp_trap_sync(void) {
    WSR(cpacr_el1, (c->cr0 & 8) ? 1ULL << 20 : 3ULL << 20);
    __asm__ volatile("isb");
}

// Reads the flags as data for a helper; PF and AF stay in their lazy form.
static inline u64 cur_nzcv(void) { return c->spsr & (0xFULL << 28); }
#define NZCV_N (1ULL << 31)
#define NZCV_Z (1ULL << 30)
#define NZCV_C (1ULL << 29)
#define NZCV_V (1ULL << 28)

// Result flags from a value at a width: N, Z, PF. CF and OF supplied, AF as given.
static void helper_flags(u64 r, u32 size, bool cf, bool of) {
    u64 nz = 0;
    u32 bits = size * 8;
    u64 mask = bits == 64 ? ~0ULL : (1ULL << bits) - 1;
    r &= mask;
    if (r >> (bits - 1))
        nz |= NZCV_N;
    if (!r)
        nz |= NZCV_Z;
    if (!cf)
        nz |= NZCV_C;
    if (of)
        nz |= NZCV_V;
    c->x[R_S2] = nz;
    c->x[R_S3] = r;
    c->x[R_S4] = r; // AF is undefined for these operations; report 0
}

static void helper_keep_flags(void) {
    c->x[R_S2] = cur_nzcv();
    c->x[R_S3] = c->x[R_PF];
    c->x[R_S4] = c->x[R_AF];
}

// pcmpistri, for any imm8. Arguments as an element of a, of b, are bytes or words, signed or not; the strings end at their first zero.
static void h_pcmpistri(void) {
    u64 a[2] = {c->x[R_S0], c->x[R_S1]}, b[2] = {c->x[R_S2], c->x[R_S3]};
    u64 ctrl = c->x[R_S4];
    u32 imm = (u32)(ctrl & 0xffu);
    bool explicit_len = (ctrl & 0x100u) != 0;
    bool return_mask = (ctrl & 0x200u) != 0;
    bool len64 = (ctrl & 0x400u) != 0;
    u32 words = imm & 1, n = words ? 8 : 16, agg = (imm >> 2) & 3, la = n, lb = n, res = 0;
    u32 bits = words ? 16 : 8, sign = imm & 2;
    int ea[16], eb[16];
    for (u32 i = n; i-- > 0;) {
        u32 x = (u32)(a[i * bits / 64] >> (i * bits % 64)) & ((1u << bits) - 1), y = (u32)(b[i * bits / 64] >> (i * bits % 64)) & ((1u << bits) - 1);
        if (!explicit_len) {
            if (!x)
                la = i;
            if (!y)
                lb = i;
        }
        ea[i] = sign ? (int)(x << (32 - bits)) >> (32 - bits) : (int)x;
        eb[i] = sign ? (int)(y << (32 - bits)) >> (32 - bits) : (int)y;
    }
    if (explicit_len) {
        i64 ra = len64 ? (i64)c->x[0] : (i64)(int32_t)c->x[0];
        i64 rb = len64 ? (i64)c->x[2] : (i64)(int32_t)c->x[2];
        u64 ua = ra < 0 ? (u64)0 - (u64)ra : (u64)ra;
        u64 ub = rb < 0 ? (u64)0 - (u64)rb : (u64)rb;
        la = ua < n ? (u32)ua : n;
        lb = ub < n ? (u32)ub : n;
    }
    for (u32 j = 0; j < n; j++) {
        bool hit = false;
        if (agg == 0) {
            for (u32 i = 0; i < la && j < lb; i++)
                hit = hit || ea[i] == eb[j];
        } else if (agg == 1) {
            for (u32 i = 0; i + 1 < la && j < lb; i += 2)
                hit = hit || (ea[i] <= eb[j] && eb[j] <= ea[i + 1]);
        } else if (agg == 2) {
            hit = j >= la || j >= lb ? j >= la && j >= lb : ea[j] == eb[j];
        } else {
            hit = true;
            for (u32 i = 0, k = j; i < n - j && i < la && hit; i++, k++)
                hit = k < lb && ea[i] == eb[k];
        }
        if (hit)
            res |= 1u << j;
    }
    u32 all = (1u << n) - 1, valid = (1u << lb) - 1;
    u32 polarity = (imm >> 4) & 3;
    if (polarity == 1)
        res ^= all;
    else if (polarity == 3)
        res ^= valid;
    if (return_mask) {
        if (imm & 0x40) {
            u64 lo = 0, hi = 0;
            u64 fill = words ? 0xffffULL : 0xffULL;
            for (u32 j = 0; j < n; j++) {
                if ((res >> j) & 1u) {
                    u32 bitpos = j * bits;
                    if (bitpos < 64)
                        lo |= fill << bitpos;
                    else
                        hi |= fill << (bitpos - 64);
                }
            }
            c->x[R_S0] = lo;
            c->x[R_S1] = hi;
        } else {
            c->x[R_S0] = res;
            c->x[R_S1] = 0;
        }
    } else {
        c->x[R_S0] = res ? ((imm & 0x40) ? 31 - (u32)__builtin_clz(res) : (u32)__builtin_ctz(res)) : n;
    }
    c->x[R_S2] = (lb < n ? NZCV_Z : 0) | (la < n ? NZCV_N : 0) | (res ? 0 : NZCV_C) | ((res & 1) ? NZCV_V : 0); // C holds CF inverted
    c->x[R_S3] = 1; // PF and AF clear
    c->x[R_S4] = 1;
}

static void count_shift_helper(u64 descriptor, u64 count) {
    if (!c->profile_shift_helpers)
        return;
    u32 size = (u32)(descriptor >> 8) & 0xff, width;
    switch (size) {
        case 1: width = 0; break;
        case 2: width = 1; break;
        case 4: width = 2; break;
        case 8: width = 3; break;
        default: c->stat_shift_helpers_unclassified++; return;
    }
    u64 allowed = 7 | (0xffULL << 8) | SHIFT_HELPER_PROFILE_MARK | SHIFT_HELPER_PROFILE_MEM | SHIFT_HELPER_PROFILE_CL;
    if (!(descriptor & SHIFT_HELPER_PROFILE_MARK) || (descriptor & ~allowed)) {
        c->stat_shift_helpers_unclassified++;
        return;
    }
    u32 memory = (descriptor & SHIFT_HELPER_PROFILE_MEM) != 0;
    u32 by_cl = (descriptor & SHIFT_HELPER_PROFILE_CL) != 0;
    u32 zero = (count & (size == 8 ? 63 : 31)) == 0;
    u32 bucket = (((((u32)descriptor & 7) * 4 + width) * 2 + memory) * 2 + by_cl) * 2 + zero;
    c->stat_shift_helpers[bucket]++;
}

static void h_shift(void) {
    u64 v = c->x[R_S0], cnt = c->x[R_S1], desc_ = c->x[R_S2];
    u32 kind = desc_ & 7, size = (u32)(desc_ >> 8) & 0xff;
    count_shift_helper(desc_, cnt);
    u32 bits = size * 8;
    u64 mask = bits == 64 ? ~0ULL : (1ULL << bits) - 1;
    cnt &= size == 8 ? 63 : 31;
    v &= mask;
    if (!cnt) {
        helper_keep_flags();
        c->x[R_S0] = v;
        return;
    }
    u64 nz = cur_nzcv();
    bool cf = !(nz & NZCV_C), of = nz & NZCV_V;
    u64 r = v;
    bool msb, setall = true;
    switch (kind) {
        case 4: // shl
            r = cnt >= 64 ? 0 : (v << cnt) & mask;
            cf = cnt <= bits ? (v >> (bits - cnt)) & 1 : 0;
            of = ((r >> (bits - 1)) & 1) ^ cf;
            break;
        case 5: // shr
            r = cnt >= bits ? 0 : v >> cnt;
            cf = cnt <= bits ? (v >> (cnt - 1)) & 1 : 0;
            of = (v >> (bits - 1)) & 1;
            break;
        case 7: { // sar
            i64 s = (i64)(v << (64 - bits)) >> (64 - bits);
            r = (u64)(cnt >= 64 ? s >> 63 : s >> cnt) & mask;
            cf = cnt >= bits ? (u64)s >> 63 : (u64)(s >> (cnt - 1)) & 1;
            of = 0;
            break;
        }
        default: {
            setall = false;
            if (kind < 2) { // rol, ror
                u32 k = cnt % bits;
                r = k ? ((kind == 0 ? (v << k) | (v >> (bits - k)) : (v >> k) | (v << (bits - k))) & mask) : v;
                msb = (r >> (bits - 1)) & 1;
                cf = kind == 0 ? r & 1 : msb;
                of = kind == 0 ? msb ^ cf : msb ^ ((r >> (bits - 2)) & 1);
            } else { // rcl, rcr, modulo width + 1
                u32 k = cnt % (bits + 1);
                for (u32 i = 0; i < k; i++) {
                    if (kind == 2) {
                        bool out = (r >> (bits - 1)) & 1;
                        r = ((r << 1) | cf) & mask;
                        cf = out;
                    } else {
                        bool out = r & 1;
                        r = (r >> 1) | ((u64)cf << (bits - 1));
                        cf = out;
                    }
                }
                msb = (r >> (bits - 1)) & 1;
                of = kind == 2 ? msb ^ cf : msb ^ ((r >> (bits - 2)) & 1);
            }
        }
    }
    c->x[R_S0] = r;
    if (setall)
        helper_flags(r, size, cf, of);
    else {
        c->x[R_S2] = (nz & (NZCV_N | NZCV_Z)) | (cf ? 0 : NZCV_C) | (of ? NZCV_V : 0);
        c->x[R_S3] = c->x[R_PF];
        c->x[R_S4] = c->x[R_AF];
    }
}

static void h_shd(void) {
    u64 d = c->x[R_S0], s = c->x[R_S1], cnt = c->x[R_S2];
    u32 size = (u32)c->x[R_S3] & 0xff;
    bool right = c->x[R_S3] >> 8;
    u32 bits = size * 8;
    u64 mask = bits == 64 ? ~0ULL : (1ULL << bits) - 1;
    cnt &= size == 8 ? 63 : 31;
    d &= mask;
    s &= mask;
    if (!cnt) {
        helper_keep_flags();
        c->x[R_S0] = d;
        return;
    }
    u64 r = 0;
    bool cf = false;
    if (size == 2 && cnt > 16) {
        // Undefined in the manual. As hardware does: the rotation goes through a 48-bit composite.
        u64 w = right ? (d | s << 16 | d << 32) : (d << 32 | s << 16 | d);
        r = right ? (w >> cnt) & 0xffff : (w >> (32 - cnt)) & 0xffff;
        cf = right ? (w >> (cnt - 1)) & 1 : (w >> (48 - cnt)) & 1;
    } else if (right) {
        r = ((d >> cnt) | (s << (bits - cnt))) & mask;
        cf = (d >> (cnt - 1)) & 1;
    } else {
        r = ((d << cnt) | (s >> (bits - cnt))) & mask;
        cf = (d >> (bits - cnt)) & 1;
    }
    c->x[R_S0] = r;
    helper_flags(r, size, cf, ((r ^ d) >> (bits - 1)) & 1);
}

// 128 by 64 unsigned division via normalized 2-digit base-2^32 hardware udiv (Knuth Algorithm D).
// False on quotient overflow or zero divisor.
static bool udiv128(u64 hi, u64 lo, u64 d, u64 *q, u64 *r) {
    if (!d || hi >= d)
        return false;
    if (!hi) {
        *q = lo / d;
        *r = lo % d;
        return true;
    }
    u32 s = (u32)__builtin_clzll(d);
    u64 v = d << s;
    u64 vn1 = v >> 32, vn0 = (u32)v;
    u64 un64 = s ? ((hi << s) | (lo >> (64 - s))) : hi;
    u64 un10 = lo << s;
    u64 un1 = un10 >> 32, un0 = (u32)un10;

    u64 q1 = un64 / vn1, rhat = un64 - q1 * vn1;
    while (q1 >= (1ULL << 32) || q1 * vn0 > ((rhat << 32) | un1)) {
        q1--;
        rhat += vn1;
        if (rhat >= (1ULL << 32))
            break;
    }
    u64 un21 = (un64 << 32) + un1 - q1 * v;

    u64 q0 = un21 / vn1;
    rhat = un21 - q0 * vn1;
    while (q0 >= (1ULL << 32) || q0 * vn0 > ((rhat << 32) | un0)) {
        q0--;
        rhat += vn1;
        if (rhat >= (1ULL << 32))
            break;
    }
    *q = (q1 << 32) | q0;
    *r = ((un21 << 32) + un0 - q0 * v) >> s;
    return true;
}

static void h_div(void) {
    u64 lo = c->x[R_S0], hi = c->x[R_S1], d = c->x[R_S2];
    u32 size = (u32)c->x[R_S3] & 0xff;
    bool sign = c->x[R_S3] >> 8;
    u64 here = rip_here(c->elr - 4);
    u64 q = 0, r = 0;
    bool ok;
    if (size == 8) {
        if (!sign)
            ok = udiv128(hi, lo, d, &q, &r);
        else {
            bool nn = hi >> 63, nd = d >> 63;
            u64 alo = lo, ahi = hi;
            if (nn) {
                alo = -lo;
                ahi = ~hi + !lo;
            }
            u64 ad = nd ? -d : d;
            ok = udiv128(ahi, alo, ad, &q, &r);
            if (ok) {
                if (nn != nd) {
                    if (q > (1ULL << 63))
                        ok = false;
                    q = -q;
                } else if (q >> 63)
                    ok = false;
                if (nn)
                    r = -r;
            }
        }
    } else {
        // 8 and 16 bits: x16 holds ax or ax with x17 holding dx.
        u64 n = size == 2 ? ((hi & 0xffff) << 16 | (lo & 0xffff)) : (lo & 0xffff);
        u32 bits = size * 8;
        u64 mask = (1ULL << bits) - 1;
        d &= mask;
        if (!d)
            ok = false;
        else if (!sign) {
            q = n / d;
            r = n % d;
            ok = q <= mask;
        } else {
            i64 sn = size == 2 ? (i64)(int32_t)n : (i64)(int16_t)n;
            i64 sd = (i64)(d << (64 - bits)) >> (64 - bits);
            i64 sq = sn / sd, sr = sn % sd;
            i64 lim = 1LL << (bits - 1);
            ok = sq >= -lim && sq < lim;
            q = (u64)sq & mask;
            r = (u64)sr & mask;
        }
    }
    if (!ok) {
        deliver(0, 0, false, here, false);
        return;
    }
    c->x[R_S0] = q;
    c->x[R_S1] = r;
}

#include "x87.c"

static void do_cli_sti(bool sti) {
    u32 iopl = (u32)(c->rflags_sys >> 12) & 3;
    if (c->cpl > iopl) {
        x86_gp0();
        return;
    }
    if (sti) {
        if (!(c->rflags_sys & RF_IF)) {
            c->rflags_sys |= RF_IF;
            c->irq_shadow_rip = next_rip_lit();
        }
    } else
        c->rflags_sys &= ~RF_IF;
}

// ---- Experimental page REP service ----
// The final walks latch ordinary-RAM GPAs for one bounded prefix, like cached
// translations. They do not freeze page-table RAM: TCG/DMA may change it, and
// ordinary data writes may race. No hostcall, guest callback, IRQ or shootdown/
// HC_BOUNDARY acknowledgement occurs between that latch and the progress commit.
// Guest RAM backing is fixed while vCPUs run; direct/remappable/device mappings
// are excluded. mon_lock serializes PI_CODE/PT transitions and monitored writes.
// Rewalk the next prefix after exit_check has drained notes and handled stops.
// Physical aliases cannot become guest #PFs halfway through the committed copy.
_Static_assert(SVC_REP_PAGE == 71, "vectors.s embeds this internal SVC number");

static u64 rep_page_load(const void *p, u32 size) {
    u64 value;
    switch (size) {
        case 1: __asm__ volatile("ldarb %w0, [%1]" : "=r"(value) : "r"(p) : "memory"); break;
        case 2: __asm__ volatile("ldarh %w0, [%1]" : "=r"(value) : "r"(p) : "memory"); break;
        case 4: __asm__ volatile("ldar %w0, [%1]" : "=r"(value) : "r"(p) : "memory"); break;
        default: __asm__ volatile("ldar %0, [%1]" : "=r"(value) : "r"(p) : "memory"); break;
    }
    return value;
}

static void rep_page_store(void *p, u64 value, u32 size) {
    switch (size) {
        case 1: __asm__ volatile("stlrb %w0, [%1]" : : "r"(value), "r"(p) : "memory"); break;
        case 2: __asm__ volatile("stlrh %w0, [%1]" : : "r"(value), "r"(p) : "memory"); break;
        case 4: __asm__ volatile("stlr %w0, [%1]" : : "r"(value), "r"(p) : "memory"); break;
        default: __asm__ volatile("stlr %0, [%1]" : : "r"(value), "r"(p) : "memory"); break;
    }
}

static void rep_page_copy(u8 *dst, const u8 *src, u32 bytes, u32 size, bool movs, u64 pattern) {
    // Aligned integer units only: no pair-store abort/atomicity or EL1 TSO assumption.
    while (bytes >= 32 && !(((u64)dst | (movs ? (u64)src : 0)) & 7)) {
        for (u32 i = 0; i < 32; i += 8) {
            u64 value = movs ? rep_page_load(src + i, 8) : pattern;
            rep_page_store(dst + i, value, 8);
        }
        dst += 32;
        if (movs) src += 32;
        bytes -= 32;
    }
    while (bytes) {
        u64 value = movs ? rep_page_load(src, size) : pattern;
        rep_page_store(dst, value, size);
        dst += size;
        if (movs) src += size;
        bytes -= size;
    }
}

static bool rep_page_tracked(const Walk *w) {
    LOCK_REQUIRED();
    for (int level = 3; level >= w->leaf_level; level--) {
        u64 address = (u64)w->chain[level];
        if (address < RAM_ALIAS_VA)
            return false;
        u64 gpa = address - RAM_ALIAS_VA;
        if (!is_ram(gpa) || !(page_info[gpa >> 12] & PI_PT))
            return false;
        // Other walkers may set A/D without mon_lock; those changes preserve the mapping and permissions.
        if ((*w->chain[level] & ~(X_A | X_D)) != (w->read[level] & ~(X_A | X_D)))
            return false;
    }
    return true;
}

static void rep_page_fault(u64 va, u32 error, u64 rip) {
    // Every caller has released mon_lock, and no copied prefix remains uncommitted.
    if (error == ~0u)
        raise_gp(0, rip);
    else
        raise_pf(va, error, rip);
}

static void rep_page_service(bool movs) {
    bool site_movs;
    u64 head = c->elr - 4, elements = c->x[R_S1];
    if (!rep_page_site(head, &site_movs) || site_movs != movs ||
        (elements != 4 && elements != 8 && elements != 16 && elements != 32))
        stop(STOP_MONITOR_FAULT, 0, SVC_REP_PAGE, head, elements);
    u64 here = rip_here(head);
    c->elr = c->x[R_LR]; // Every zero-progress/completion/decline path runs the existing scalar fallthrough.
    u32 size = 32 / (u32)elements;
    u64 count = c->x[1], src = c->x[6], dst = c->x[7];
    if (!count || !c->model_kernel || (c->cpl != 0 && c->cpl != 3) || c->compat > 1 ||
        c->df != 1 || (c->rflags_sys & RF_TF) || me->smc_held || me->shadow_stepping ||
        c->irq_shadow_rip != ~0ULL || c->stepping || pt_step_slot || c->stop_requested)
        return;
    if (((dst | (movs ? src : 0)) & (size - 1)) ||
        (movs && ((dst - src) < 32 || (src - dst) < 32)))
        return;
    // Preserve the emitter's conservative whole-run compatibility-wrap exclusion.
    if (c->compat && (((count | dst | (movs ? src : 0)) >> 32) ||
        ((dst + count * size) >> 32) || (movs && ((src + count * size) >> 32))))
        return;

    mon_lock();
    Walk source = {0};
    u32 access = c->cpl == 3 ? 4 : 0;
    if (movs) {
        source = x86_walk(c->cr3, src, access, true); // source first, including its architectural A bit
        if (!source.ok) {
            mon_unlock();
            rep_page_fault(src, source.fault_err, here);
            return;
        }
        if (!is_ram(source.gpa) || is_direct(source.gpa) || !rep_page_tracked(&source)) {
            mon_unlock();
            return;
        }
    }
    Walk dest = x86_walk(c->cr3, dst, access | 2, true);
    if (!dest.ok) {
        mon_unlock();
        rep_page_fault(dst, dest.fault_err, here);
        return;
    }
    if (!is_ram(dest.gpa) || is_direct(dest.gpa) || !rep_page_tracked(&dest) ||
        (page_info[dest.gpa >> 12] & (PI_CODE | PI_PT)) ||
        (movs && (source.gpa >> 12) == (dest.gpa >> 12))) {
        mon_unlock();
        return;
    }
    // Complete any path preparation before the final walks/latch. No hostcall or
    // guest-visible acknowledgement is permitted after these and before commit.
    if (movs) {
        source = x86_walk(c->cr3, src, access, true);
        if (!source.ok) {
            mon_unlock();
            rep_page_fault(src, source.fault_err, here);
            return;
        }
        if (!is_ram(source.gpa) || is_direct(source.gpa) || !rep_page_tracked(&source)) {
            mon_unlock();
            return;
        }
    }
    dest = x86_walk(c->cr3, dst, access | 2, true);
    if (!dest.ok) {
        mon_unlock();
        rep_page_fault(dst, dest.fault_err, here);
        return;
    }
    if (!is_ram(dest.gpa) || is_direct(dest.gpa) || !rep_page_tracked(&dest) ||
        (page_info[dest.gpa >> 12] & (PI_CODE | PI_PT)) ||
        (movs && (source.gpa >> 12) == (dest.gpa >> 12))) {
        mon_unlock();
        return;
    }
    u64 prefix = (4096 - (dst & 0xfff)) / size;
    if (movs && prefix > (4096 - (src & 0xfff)) / size)
        prefix = (4096 - (src & 0xfff)) / size;
    if (prefix > count) prefix = count;
    if (!prefix || dest.gpa >= c->ram_size || prefix * size > c->ram_size - dest.gpa ||
        (movs && (source.gpa >= c->ram_size || prefix * size > c->ram_size - source.gpa))) {
        mon_unlock();
        return;
    }
    u32 bytes = (u32)(prefix * size);
    rep_page_copy(RAM(dest.gpa), movs ? RAM(source.gpa) : NULL, bytes, size, movs, c->x[R_S2]);
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // All copy stores precede architectural progress publication, including at one vCPU.
    c->x[7] = c->compat ? (u32)(dst + bytes) : dst + bytes;
    if (movs) c->x[6] = c->compat ? (u32)(src + bytes) : src + bytes;
    c->x[1] = c->compat ? (u32)(count - prefix) : count - prefix;
    c->stat_rep_page_prefixes++;
    c->stat_rep_page_bytes += bytes;
    mon_unlock();
    if (c->x[1])
        c->elr = head; // Positive progress only: exit_check can now stop/deliver IRQ before another bounded prefix.
}
// ---- End experimental page REP service ----

#define HLT_POLL_TICKS 2400 // 100 us of the 24 MHz counter
static bool retry_unknown_code_fetch(void) {
    // See engine_code_fetch_can_retry: a stale fetch of translated code that
    // another vCPU has just written. Re-synchronize this executing alias and
    // run the same ARM PC again; repeating at that PC is a real fault.
    u64 pc = c->elr;
    u64 word = capture_code_word(pc);
    if (!engine_code_fetch_can_retry(c->esr, word, pc, me->code_retry_pc))
        return false;
    me->code_retry_pc = pc;
    if (++me->code_retry_count <= ENGINE_CODE_FETCH_RETRY_LOGGED) {
        BlockEntry *block = find_block(pc);
        c->req_a[0] = pc;
        c->req_a[1] = block ? block->rip : 0;
        c->req_a[2] = me->code_retry_count;
        hostcall(HC_CODE_FETCH_RETRY);
    }
    code_changed((u32 *)pc);
    return true;
}

void mon_sync(void) {
    u32 ec = (u32)(c->esr >> 26);
    u32 n = (u32)c->esr & 0xffff;
    u64 prof_t0 = RSR(cntvct_el0), prof_pt = c->stat_pt_writes, prof_fill = c->stat_fills, prof_dev = c->stat_mmio + c->stat_mmio_vm;
    if (ec == 0 && retry_unknown_code_fetch())
        return;
    me->code_retry_pc = 0; // anything else between two faults at one PC means the first retry got past it
    bool page_movs = false;
    bool page_rep = ec == 0x15 && n == SVC_REP_PAGE;
    if (page_rep && !rep_page_site(c->elr - 4, &page_movs))
        stop(STOP_MONITOR_FAULT, 0, SVC_REP_PAGE, c->elr, 0);
    if (!page_rep && me->smc_held)
        __atomic_store_n(&me->smc_held, 0, __ATOMIC_RELEASE);
    if (ec == 0x24) {
        handle_data_abort(true);
    } else if (ec == 0x15) {
        c->stat_svc[n & 127]++;
        switch (n) {
            case SVC_REP_PAGE:
                rep_page_service(page_movs);
                break;
            case SVC_DIRECT:
            case SVC_JCC:
            case SVC_CALL:
            case SVC_SINGLE_DONE: {
                // The literal target sits right after the svc. The stub word (elr-4) is what gets patched.
                u64 stub = c->elr - 4;
                u64 target = *lit(c->elr);
                u64 site = stub;
                if (n == SVC_CALL)
                    site = c->x[R_LR] - 4;
                u64 arm = translate_here(target, site, n, false);
                c->elr = arm;
                break;
            }
            case SVC_LOOKUP_MISS: {
                u64 target = c->x[R_S0];
                event_delivered = false;
                code_cache_reset = false;
                u64 arm = translate_here(target, 0, SVC_LOOKUP_MISS, false);
                // The target did not fetch and a fault handler runs instead; or the cache was reset, and the code at x30 is gone.
                if (event_delivered || code_cache_reset) {
                    c->elr = arm;
                    break;
                }
                c->x[R_S2] = arm;
                c->elr = c->x[R_LR];
                break;
            }
            case SVC_DEAD: {
                // Entry of an invalidated block: find it and go to a fresh translation.
                u64 entry = c->elr - 4;
                u64 rip = rip_here(entry);
                u64 arm = translate_here(rip, entry, SVC_DIRECT, false);
                c->elr = arm;
                break;
            }
            case SVC_STOP:
                stop(STOP_UNTRANSLATED, rip_here(c->elr - 4), *(u32 *)c->elr, 0, 0);
            case SVC_SYSCALL:
                do_syscall();
                break;
            case SVC_SYSRET:
                do_sysret();
                break;
            case SVC_SYSENTER:
                do_sysenter();
                break;
            case SVC_SYSEXIT:
                do_sysexit();
                break;
            case SVC_FAR:
                do_far();
                break;
            case SVC_IRET:
                do_iret();
                break;
            case SVC_INT:
                deliver((u32)c->x[R_S1], 0, false, next_rip_lit(), true);
                break;
            case SVC_INT3:
                deliver(3, 0, false, next_rip_lit(), true);
                break;
            case SVC_UD:
                if (c->hybrid)
                    stop(STOP_FALLBACK, rip_here(c->elr - 4), FB_UD, 0, 0);
                x86_ud();
                break;
            case SVC_DE:
                deliver(0, 0, false, rip_here(c->elr - 4), false);
                break;
            case SVC_GP0:
                x86_gp0();
                break;
            case SVC_HLT: {
                if (!c->model_kernel) {
                    stop(STOP_GUEST_HALT, rip_here(c->elr - 4), c->x[0], 0, 0);
                }
                u64 next = next_rip_lit();
                if (c->hybrid) {
                    if (!(c->rflags_sys & RF_IF)) {
                        stop(STOP_FALLBACK, rip_here(c->elr - 4), FB_HLT, 0, 0);
                    }
                    if (c->apic_enabled) {
                        u64 here = rip_here(c->elr - 4);
                        apic_merge_host();
                        apic_timer_check();
                        if (!apic_ready_vector() && !c->irq_pending) {
                            u64 until = RSR(cntvct_el0) + HLT_POLL_TICKS;
                            while (!__atomic_load_n(&c->irq_line, __ATOMIC_ACQUIRE) &&
                                   !__atomic_load_n(&c->stop_requested, __ATOMIC_ACQUIRE) &&
                                   RSR(cntvct_el0) < until) {
                                apic_merge_host();
                                apic_timer_check();
                                if (apic_ready_vector()) {
                                    c->stat_hlt_polled++;
                                    break;
                                }
                                __asm__ volatile("yield");
                            }
                        }
                        for (;;) {
                            apic_merge_host();
                            apic_timer_check();
                            if (__atomic_load_n(&c->irq_line, __ATOMIC_ACQUIRE))
                                sync_host_irq(true);
                            if (apic_ready_vector() || c->irq_pending)
                                break;
                            if (__atomic_load_n(&c->stop_requested, __ATOMIC_ACQUIRE)) {
                                c->stop_requested = 0;
                                c->req_a[0] = here;
                                c->req_r[0] = here;
                                hostcall(HC_BOUNDARY);
                                host_resync();
                                goto hlt_done;
                            }
                            c->req_a[0] = next;
                            c->req_a[1] = (c->apic_lvt_timer & 0x10000) ? 0 : c->apic_deadline_cnt;
                            hostcall(HC_HLT);
                        }
                        if (c->tr_flushed) {
                            c->tr_flushed = 0;
                            code_cache_reset = true;
                            reset_all_return_stacks();
                        }
                        c->elr = translate_here(next, 0, 0, false);
                    hlt_done:
                        break;
                    }
                    // Legacy hybrid fallback when in-VM APIC is disabled.
                    if (!c->irq_pending) {
                        u64 until = RSR(cntvct_el0) + HLT_POLL_TICKS;
                        while (!__atomic_load_n(&c->irq_line, __ATOMIC_ACQUIRE) && !__atomic_load_n(&c->stop_requested, __ATOMIC_ACQUIRE) && RSR(cntvct_el0) < until)
                            __asm__ volatile("yield");
                        if (__atomic_load_n(&c->irq_line, __ATOMIC_ACQUIRE)) {
                            sync_host_irq(true); // HLT retires before accepting the wake interrupt
                            if (c->irq_pending)
                                c->stat_hlt_polled++;
                        }
                    }
                    if (c->irq_pending) { // sti; hlt with a vector already in hand: the hlt is over before it starts
                        c->elr = translate_here(next, 0, 0, false);
                        break;
                    }
                    stop(STOP_FALLBACK, rip_here(c->elr - 4), FB_HLT, 0, 0);
                }
                for (;;) {
                    apic_merge_host();
                    apic_timer_check();
                    bool ready = apic_ready_vector() || c->irq_pending;
                    if (ready && (c->rflags_sys & RF_IF))
                        break;
                    c->req_a[0] = next;
                    // How long the host may sleep: until the APIC timer, in counter ticks. 0 means no deadline.
                    c->req_a[1] = (c->apic_lvt_timer & 0x10000) ? 0 : c->apic_deadline_cnt;
                    hostcall(HC_HLT); // returns when an interrupt may be pending
                    if (c->req_r[0] != ~0ULL)
                        c->irq_pending = (u32)c->req_r[0] + 1;
                    else if (c->req_r[1])
                        stop(STOP_GUEST_HALT, next, c->x[0], 0, 0);
                }
                c->elr = translate_here(next, 0, 0, false);
                break;
            }
            case SVC_CPUID: {
                // The host answers from state of its own for this vCPU, which only a call into it can change, and hostcall drops what is kept
                // here at every call but this one. So a leaf asked again with no call between has the answer the host would give. Leaves
                // 4xxxxxxx are calls with effects, VIMV among them: never kept, and they drop the rest.
                u32 leaf = (u32)c->x[0], sub = (u32)c->x[1];
                if (c->cr4 != me->cpuid_cr4 || c->xcr0 != me->cpuid_xcr0) {
                    me->cpuid_stamp++;
                    me->cpuid_cr4 = c->cr4;
                    me->cpuid_xcr0 = c->xcr0;
                }
                __typeof__(me->cpuid_seen[0]) *seen = &me->cpuid_seen[(leaf ^ leaf >> 29 ^ sub) & 7];
                bool keep = leaf >> 28 != 4;
                if (!keep)
                    me->cpuid_stamp++;
                if (!keep || seen->stamp != me->cpuid_stamp + 1 || seen->leaf != leaf || seen->sub != sub) {
                    c->req_a[0] = leaf;
                    c->req_a[1] = sub;
                    c->req_a[2] = ((u64)(u32)c->x[2] << 32) | (u32)c->x[3];
                    hostcall(HC_CPUID);
                    seen->stamp = keep ? me->cpuid_stamp + 1 : 0;
                    seen->leaf = leaf;
                    seen->sub = sub;
                    for (int i = 0; i < 4; i++)
                        seen->r[i] = (u32)c->req_r[i];
                }
                c->x[0] = seen->r[0];
                c->x[3] = seen->r[1];
                c->x[1] = seen->r[2];
                c->x[2] = seen->r[3];
                break;
            }
            case SVC_RDTSC:
            case SVC_RDTSCP: {
                u64 t = tsc_now();
                c->x[0] = (u32)t;
                c->x[2] = t >> 32;
                if (n == SVC_RDTSCP)
                    c->x[1] = (u32)c->tsc_aux;
                break;
            }
            case SVC_RDMSR: {
                u64 v;
                u32 msr = (u32)c->x[1];
                if (c->hybrid && !msr_is_monitors(msr)) {
                    if (msr >= 0x800 && msr <= 0x83F && c->apic_enabled && c->apic_x2apic) {
                        if (vapic_read_reg((msr - 0x800) << 4, &v, true)) {
                            c->x[0] = (u32)v;
                            c->x[2] = v >> 32;
                            break;
                        }
                        x86_gp0();
                        break;
                    }
                    c->req_a[0] = msr;
                    hostcall(HC_RDMSR);
                    if (!c->req_r[1]) {
                        c->x[0] = (u32)c->req_r[0];
                        c->x[2] = c->req_r[0] >> 32;
                        break;
                    }
                    stop(STOP_FALLBACK, rip_here(c->elr - 4), FB_RDMSR, msr, 0);
                }
                if (!rdmsr(msr, &v)) {
                    x86_gp0();
                    break;
                }
                c->x[0] = (u32)v;
                c->x[2] = v >> 32;
                break;
            }
            case SVC_WRMSR: {
                u32 msr = (u32)c->x[1];
                if (c->hybrid && !msr_is_monitors(msr)) {
                    u64 val = (u64)(u32)c->x[2] << 32 | (u32)c->x[0];
                    if (msr >= 0x800 && msr <= 0x83F && c->apic_enabled && c->apic_x2apic) {
                        if (!vapic_write_reg((msr - 0x800) << 4, val, true))
                            x86_gp0();
                        break;
                    }
                    c->req_a[0] = msr;
                    c->req_a[1] = val;
                    hostcall(HC_WRMSR);
                    if (!c->req_r[1])
                        break;
                    stop(STOP_FALLBACK, rip_here(c->elr - 4), FB_WRMSR, msr, 0);
                }
                if (!wrmsr(msr, (u64)(u32)c->x[2] << 32 | (u32)c->x[0]))
                    x86_gp0();
                break;
            }
            case SVC_CLI:
                do_cli_sti(false);
                break;
            case SVC_STI:
                do_cli_sti(true);
                break;
            case SVC_POPF:
                do_popf();
                break;
            case SVC_MOV_CR_READ:
                switch (c->x[R_S0]) {
                    case 0:
                        c->x[R_S0] = c->cr0;
                        break;
                    case 2:
                        c->x[R_S0] = c->cr2;
                        break;
                    case 3:
                        c->x[R_S0] = c->cr3;
                        break;
                    case 4:
                        c->x[R_S0] = c->cr4;
                        break;
                    case 8:
                        if (c->hybrid && !c->apic_enabled)
                            stop(STOP_FALLBACK, rip_here(c->elr - 4), FB_CR8, 0, 0);
                        c->x[R_S0] = c->apic_tpr >> 4;
                        break;
                    default:
                        c->x[R_S0] = 0;
                }
                break;
            case SVC_MOV_CR_WRITE:
                do_mov_cr_write();
                break;
            case SVC_INVLPG:
            case SVC_INVPCID:
                pt_retain_release(); // ends what pt_retain_begin kept, as it would end a TLB entry
                break; // otherwise the shadow is always in step: see the CR3 note
            case SVC_WBINVD:
                break;
            case SVC_CLTS:
                if (c->clts_on_host)
                    stop(STOP_FALLBACK, rip_here(c->elr - 4), FB_CLTS, 0, 0);
                c->cr0 &= ~8ULL;
                fp_trap_sync();
                break;
            case SVC_LGDT:
                c->gdtr_base = c->x[R_S0];
                c->gdtr_limit = (u32)c->x[R_S1];
                break;
            case SVC_LIDT:
                c->idtr_base = c->x[R_S0];
                c->idtr_limit = (u32)c->x[R_S1];
                break;
            case SVC_SGDT:
                c->x[R_S0] = c->gdtr_base;
                c->x[R_S1] = c->gdtr_limit;
                break;
            case SVC_SIDT:
                c->x[R_S0] = c->idtr_base;
                c->x[R_S1] = c->idtr_limit;
                break;
            case SVC_LTR: {
                u64 d[2];
                u32 sel = (u32)c->x[R_S0] & 0xffff;
                u32 idx = sel & ~7u;
                if (idx + 15 > c->gdtr_limit || !guest_read(c->gdtr_base + idx, d, 16, 0)) {
                    raise_gp(sel & ~3u, rip_here(c->elr - 4));
                    break;
                }
                c->tr = (u16)sel;
                c->tss_base = ((d[0] >> 16) & 0xffffff) | ((d[0] >> 32) & 0xff000000ULL) | (d[1] << 32);
                c->tss_limit = (u32)((d[0] & 0xffff) | ((d[0] >> 32) & 0xf0000));
                break;
            }
            case SVC_STR:
                c->x[R_S0] = c->tr;
                break;
            case SVC_LLDT: {
                u64 d[2] = {0, 0};
                u32 sel = (u32)c->x[R_S0] & 0xffff, idx = sel & ~7u;
                if ((sel & ~3u) && ((sel & 4) || idx + 15 > c->gdtr_limit || !guest_read(c->gdtr_base + idx, d, 16, 0) || ((d[0] >> 40) & 0x1f) != 2)) {
                    raise_gp(sel & ~3u, rip_here(c->elr - 4));
                    break;
                }
                c->ldtr = (u16)sel;
                c->ldt_base = desc_base(d[0]) | d[1] << 32;
                c->ldt_limit = (u32)desc_limit(d[0]);
                break;
            }
            case SVC_SLDT:
                c->x[R_S0] = c->ldtr;
                break;
            case SVC_MOV_SEG_READ:
                c->x[R_S0] = c->seg_sel[c->x[R_S0] & 7];
                break;
            case SVC_MOV_SEG_WRITE:
                do_mov_seg();
                break;
            case SVC_IN:
            case SVC_OUT: {
                if (c->hybrid && (c->x[R_S0] & 0xffff) == 0x5658)
                    stop(STOP_FALLBACK, rip_here(c->elr - 4), FB_VMPORT, 0, 0);
                u32 iopl = (u32)(c->rflags_sys >> 12) & 3;
                if (c->cpl > iopl) {
                    x86_gp0();
                    break;
                }
                c->req_a[0] = c->x[R_S0];
                c->req_a[1] = c->x[R_S1];
                c->req_a[2] = n == SVC_OUT;
                c->req_a[3] = c->x[R_S2];
                if (c->hybrid) // who wrote a port, for the host to report
                    c->req_a[4] = rip_here(c->elr - 4);
                hostcall(HC_PORT);
                if (n == SVC_IN)
                    c->x[R_S0] = c->req_r[0];
                break;
            }
            case SVC_LDMXCSR: {
                u32 v = (u32)c->x[R_S0];
                if (c->cr0 & 8) {
                    c->stat_nm++;
                    deliver(7, 0, false, rip_here(c->elr - 4), false);
                    break;
                }
                if (v & 0xFFFF0000u) {
                    x86_gp0();
                    break;
                }
                if (!c->hybrid && (v & 0x1F80) != 0x1F80)
                    stop(STOP_UNSUPPORTED, rip_here(c->elr - 4), 14, v, 0); // unmasked FP exceptions cannot trap here
                mxcsr_apply(v);
                break;
            }
            case SVC_STMXCSR:
                if (c->cr0 & 8) {
                    c->stat_nm++;
                    deliver(7, 0, false, rip_here(c->elr - 4), false);
                    break;
                }
                c->x[R_S0] = mxcsr_read();
                break;
            case SVC_FXSAVE:
                do_fx(true);
                break;
            case SVC_FXRSTOR:
                do_fx(false);
                break;
            case SVC_XSAVE:
                do_xsave(true);
                break;
            case SVC_XRSTOR:
                do_xsave(false);
                break;
            case SVC_RDRAND:
                if (!c->rdrand_left)
                    hostcall(HC_RDRAND);
                c->x[R_S0] = c->rdrand_buf[--c->rdrand_left];
                break;
            case SVC_XSETBV: {
                u64 val = (u64)(u32)c->x[2] << 32 | (u32)c->x[0];
                if (!(c->cr4 & (1ULL << 18))) {
                    x86_ud();
                    break;
                }
                if (c->cpl != 0 || (u32)c->x[1] != 0 || !(val & 1ULL) || (val & ~7ULL) || ((val & 4ULL) && !(val & 2ULL))) {
                    x86_gp0();
                    break;
                }
                c->xcr0 = val;
                break;
            }
            case SVC_X87:
                x87_op();
                break;
            case SVC_H_SHIFT:
                h_shift();
                break;
            case SVC_H_PCMPISTRI:
                h_pcmpistri();
                break;
            case SVC_H_SHD:
                h_shd();
                break;
            case SVC_H_DIV:
                h_div();
                break;
            default:
                stop(STOP_UNSUPPORTED, 0, 15, n, c->elr);
        }
    } else if (ec == 0x07) { // SIMD with CR0.TS set
        if (in_rep_stub(c->elr)) { // no x86 FP here, only rep stos's stub, which hybrid mode does not use: on with the plain loop at the call site
            c->elr = c->x[R_LR];
        } else {
            c->stat_nm++;
            deliver(7, 0, false, rip_here(c->elr), false);
        }
    } else if (ec == 0x32) { // software step
        if (pt_step_slot)
            shadow_write_finish();
    } else if (ec == 0x20 || ec == 0x22 || ec == 0x26) {
        stop(STOP_MONITOR_FAULT, 0, c->esr, c->far, c->elr); // translated code cannot fetch or align wrong: an engine bug
    } else {
        stop(STOP_MONITOR_FAULT, 0, c->esr, c->far, c->elr);
    }
    // An invalidated block's entry trap relinks the same x86 instruction;
    // it has not executed even if the new ARM PC is an exact x86 boundary.
    // A retryable data abort or internal REP service can also make no progress.
    exit_check(ec == 0x32 || (ec == 0x15 && !page_rep && n != SVC_DEAD), false);
    u64 prof_dt = RSR(cntvct_el0) - prof_t0; // paths that leave through mon_restart go uncounted
    if (ec == 0x15) {
        c->prof_svc_ticks[n & 127] += prof_dt;
    } else if (ec == 0x24) {
        u32 k = c->stat_pt_writes != prof_pt ? 0 : c->stat_fills != prof_fill ? 1 : c->stat_mmio + c->stat_mmio_vm != prof_dev ? 2 : 3;
        c->prof_abort_ticks[k] += prof_dt;
        c->prof_abort_n[k]++;
    }
}

void mon_irq(void) {
    c->irq_ack_gen++;
    if (me->smc_held)
        __atomic_store_n(&me->smc_held, 0, __ATOMIC_RELEASE);
    // The host raised the virtual IRQ line: a timer expiry, new vectors in the host IRR, an ExtINT, or a request to stop.
    // The timer rearms first, because the host unmasks the virtual timer in this call and an expired compare would fire again.
    apic_timer_check();
    if (!c->hybrid)
        sync_host_irq(true);
    u64 prof_t0 = RSR(cntvct_el0);
    apic_merge_host();
    exit_check(false, c->hybrid);
    c->prof_irq_ticks += RSR(cntvct_el0) - prof_t0;
    c->prof_irq_n++;
}

void mon_fiq(void) { stop(STOP_MONITOR_FAULT, 0, 0, 0, c->elr); }

// Set by the host once: runs first, on the initial entry.
void mon_init(void) {
    zap_why = KILL_RECLAIM;
    c->irq_shadow_rip = ~0ULL;
    WSR(cntkctl_el1, 2); // EL0VCTEN: rdtsc in translated code reads the virtual counter
    u64 *desc_hole = (u64 *)PRIV(OFF_MON_DATA + (1ULL << 20));
    hole_entry_priv = desc_hole[0];
    hole_entry_ram = desc_hole[1];
    if (desc_hole[2])
        priv_ipa = desc_hole[2];
    if (!((RSR(id_aa64mmfr0_el1) >> 4) & 0xf)) // ASIDBits 0: 8-bit ASIDs (M1..M3)
        asid8 = true;
    // Shared kernel tables are for 8-bit-ASID hosts (M1..M3), where a guest with hundreds of processes otherwise refills the
    // kernel in every one (Sequoia's first boot on an 8 GB M3). On 16-bit-ASID hosts they cost GPU-heavy guests ~9% of
    // Geekbench 5 Metal (Catalina, Big Sur on an M6) and are not needed there. LC_HVDBT_NO_KSHARE / LC_HVDBT_KSHARE override.
    kshare_on = (c->share_user & SHARE_FORCE_KERNEL) || (asid8 && !(c->share_user & SHARE_NO_KERNEL));
    if (!views[KV].keeper) { // the shared kernel tables' owner: marks there are kernel-wide, and walks use the kernel's own tables
        views[KV].keeper = 1;
        views[KV].cr3 = cr3_key(c->cr3);
    }
    View *v = view_find(cr3_key(c->cr3), view_mode());
    c->view = (u32)(v - views);
    if (!me->rs_saved[c->view]) // built by another vCPU
        view_rs_prepare(c->view);
    c->x[R_RS] = me->rs_saved[c->view];
    c->rs_top = view_rs_top(c->view);
    c->x[R_HASH] = v->hash_va;
    c->x[R_CTX] = (u64)c;
    WSR(ttbr0_el1, view_ttbr0(v, asid_switch(v)));
    WSR(ttbr1_el1, v->ttbr1);
    __asm__ volatile("isb");
    mxcsr_apply(c->hybrid ? c->resume_mxcsr : 0x1F80);
    if (!cpu_index()) {
        // Measure the FPCR Hypervisor actually exposes, not the host model.
        // All vCPUs in this VM use that feature set and mxcsr_apply's policy.
        c->fpcr_merges_scalar = (RSR(S3_3_C4_C4_0) & 4) != 0;
    }
    if (!c->hybrid && !c->fcw)
        c->fcw = 0x37F;
    fp_trap_sync();
    u64 entry = c->req_a[0];
    c->elr = translate_here(entry, 0, 0, false);
    exit_check(false, false);
    mon_enter_guest();
}

