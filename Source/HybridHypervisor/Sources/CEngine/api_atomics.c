// Host-side atomics on state shared with the monitor. Swift has no atomics on imported C fields.
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "engine_abi.h"
#include "engine_api.h"

void engine_spin_hint(void) { __asm__ volatile("yield"); }

void engine_ctx_post_vector(void *ctx, uint8_t vector, bool level) {
    EngineCtx *c = ctx;
    uint32_t bit = 1u << (vector & 31);
    if (level)
        __atomic_fetch_or(&c->apic_host_level[vector / 32], bit, __ATOMIC_RELEASE);
    else
        __atomic_fetch_or(&c->apic_host_irr[vector / 32], bit, __ATOMIC_RELEASE);
    __atomic_store_n(&c->apic_irr_pending, 1, __ATOMIC_RELEASE);
}

void engine_ctx_apic_sync_from_host(void *ctx, const EngineApicState *s, uint64_t guest_cnt) {
    EngineCtx *c = ctx;
    c->apic_base = s->apic_base;
    c->apic_enabled = s->enabled;
    c->apic_x2apic = s->x2apic;
    c->apic_id = s->id;
    c->apic_id_x2 = s->id_x2;
    c->apic_tpr = s->tpr;
    c->apic_ldr = s->ldr;
    c->apic_dfr = s->dfr;
    c->apic_svr = s->svr;
    c->apic_icr_lo = s->icr_lo;
    c->apic_icr_hi = s->icr_hi;
    c->apic_lvt_timer = s->lvt_timer;
    c->apic_tmict = s->tmict;
    c->apic_tdcr = s->tdcr;
    uint32_t div = s->tdcr & 0xb;
    uint32_t shift = (div & 3) | ((div >> 1) & 4);
    c->apic_timer_shift = shift == 7 ? 0 : shift + 1;
    for (int i = 0; i < 5; i++)
        c->apic_lvt[i] = s->lvt[i];
    uint32_t any_irr = 0;
    for (int i = 0; i < 8; i++) {
        c->apic_isr[i] = s->isr[i];
        c->apic_tmr[i] = s->tmr[i];
        c->apic_irr[i] = s->irr[i];
        any_irr |= s->irr[i];
        __atomic_store_n(&c->apic_host_irr[i], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&c->apic_host_level[i], 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&c->apic_irr_pending, any_irr ? 1 : 0, __ATOMIC_RELEASE);
    if (s->enabled && s->remaining_ns && s->tmict) {
        uint64_t delta_cnt = (s->remaining_ns * 3) / 125;
        c->apic_timer_start_cnt = guest_cnt;
        __atomic_store_n(&c->apic_deadline_cnt, guest_cnt + (delta_cnt ? delta_cnt : 1), __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&c->apic_deadline_cnt, 0, __ATOMIC_RELEASE);
    }
}

void engine_ctx_apic_sync_to_host(void *ctx, EngineApicState *s, uint64_t guest_cnt) {
    EngineCtx *c = ctx;
    s->apic_base = c->apic_base;
    s->enabled = c->apic_enabled;
    s->x2apic = c->apic_x2apic;
    s->id = c->apic_id;
    s->id_x2 = c->apic_id_x2;
    s->tpr = c->apic_tpr;
    s->ldr = c->apic_ldr;
    s->dfr = c->apic_dfr;
    s->svr = c->apic_svr;
    s->icr_lo = c->apic_icr_lo;
    s->icr_hi = c->apic_icr_hi;
    s->lvt_timer = c->apic_lvt_timer;
    s->tmict = c->apic_tmict;
    s->tdcr = c->apic_tdcr;
    for (int i = 0; i < 5; i++)
        s->lvt[i] = c->apic_lvt[i];
    for (int i = 0; i < 8; i++) {
        uint32_t host_edge = __atomic_exchange_n(&c->apic_host_irr[i], 0, __ATOMIC_ACQ_REL);
        uint32_t host_lvl = __atomic_exchange_n(&c->apic_host_level[i], 0, __ATOMIC_ACQ_REL);
        if (host_edge | host_lvl) {
            c->apic_irr[i] |= (host_edge | host_lvl);
            c->apic_tmr[i] = (c->apic_tmr[i] & ~host_edge) | host_lvl;
        }
        s->isr[i] = c->apic_isr[i];
        s->tmr[i] = c->apic_tmr[i];
        s->irr[i] = c->apic_irr[i];
    }
    __atomic_store_n(&c->apic_irr_pending, 0, __ATOMIC_RELEASE);
    uint64_t dl = __atomic_load_n(&c->apic_deadline_cnt, __ATOMIC_ACQUIRE);
    if (dl)
        s->remaining_ns = dl > guest_cnt ? ((dl - guest_cnt) * 125) / 3 : 1;
    else
        s->remaining_ns = 0;
}

void engine_ctx_set_stop(void *ctx) { __atomic_store_n(&((EngineCtx *)ctx)->stop_requested, 1, __ATOMIC_RELEASE); }

void engine_ctx_set_irq_line(void *ctx, bool level) { __atomic_store_n(&((EngineCtx *)ctx)->irq_line, level, __ATOMIC_RELEASE); }

// Puts each frame of a written range that holds code or page tables on the monitor's list. True if there were any: the vCPU then needs a kick.
bool engine_ctx_note_write(void *ctx, const unsigned char *page_info, uint64_t gpa, uint64_t bytes) {
    EngineCtx *c = ctx;
    bool any = false;
    uint64_t top = gpa + bytes < c->ram_size ? gpa + bytes : c->ram_size;
    uint8_t *priv = (uint8_t *)ctx - OFF_CTX;
    uint64_t *note_l0 = (uint64_t *)(priv + OFF_NOTE_BITMAP);
    uint64_t *note_l1 = (uint64_t *)(priv + OFF_NOTE_L1);
    for (uint64_t at = gpa & ~0xFFFULL; at < top; at += 4096) {
        uint32_t fr = (uint32_t)(at >> 12);
        if (!(__atomic_load_n(&page_info[fr], __ATOMIC_ACQUIRE) & (PI_CODE | PI_PT)))
            continue;
        any = true;
        uint32_t slot = __atomic_fetch_add(&c->note_head, 1, __ATOMIC_ACQ_REL);
        uint32_t depth = slot - __atomic_load_n(&c->note_tail, __ATOMIC_ACQUIRE);
        if (depth >= NOTE_RING_EXT_LEN / 2) {
            __atomic_fetch_or(&note_l0[fr >> 6], 1ULL << (fr & 63), __ATOMIC_RELEASE);
            __atomic_fetch_or(&note_l1[fr >> 12], 1ULL << ((fr >> 6) & 63), __ATOMIC_RELEASE);
        }
        if (depth >= NOTE_RING_EXT_LEN)
            __atomic_store_n(&c->note_overflow, 1, __ATOMIC_RELEASE);
        else
            __atomic_store_n(&c->note_ring_ext[slot % NOTE_RING_EXT_LEN], fr + 1, __ATOMIC_RELEASE);
    }
    return any;
}

bool engine_ctx_irq_due(void *ctx, uint64_t guest_cnt) {
    EngineCtx *c = ctx;
    if (__atomic_load_n(&c->irq_line, __ATOMIC_ACQUIRE))
        return true;
    for (int i = 0; i < 8; i++)
        if (__atomic_load_n(&c->apic_host_irr[i], __ATOMIC_ACQUIRE) |
            __atomic_load_n(&c->apic_host_level[i], __ATOMIC_ACQUIRE))
            return true;
    if (c->apic_lvt_timer & 0x10000)
        return false;
    uint64_t deadline = __atomic_load_n(&c->apic_deadline_cnt, __ATOMIC_ACQUIRE);
    return deadline && guest_cnt >= deadline;
}

bool engine_ctx_has_host_kick(void *ctx) {
    EngineCtx *c = ctx;
    for (int i = 0; i < 8; i++)
        if (__atomic_load_n(&c->apic_host_irr[i], __ATOMIC_ACQUIRE) |
            __atomic_load_n(&c->apic_host_level[i], __ATOMIC_ACQUIRE))
            return true;
    return false;
}

void engine_ctx_set_host_kick(void *ctx) {
    __atomic_store_n(&((EngineCtx *)ctx)->host_kick_pending, 1, __ATOMIC_RELEASE);
}

bool engine_ctx_take_host_kick(void *ctx) {
    EngineCtx *c = ctx;
    if (__atomic_exchange_n(&c->host_kick_pending, 0, __ATOMIC_ACQ_REL))
        return true;
    for (int i = 0; i < 8; i++)
        if (__atomic_load_n(&c->apic_host_irr[i], __ATOMIC_ACQUIRE) |
            __atomic_load_n(&c->apic_host_level[i], __ATOMIC_ACQUIRE))
            return true;
    return false;
}

bool engine_ctx_wake_due(void *ctx, uint64_t guest_cnt) {
    EngineCtx *c = ctx;
    return __atomic_load_n(&c->host_kick_pending, __ATOMIC_ACQUIRE) || __atomic_load_n(&c->stop_requested, __ATOMIC_ACQUIRE) ||
        engine_ctx_irq_due(ctx, guest_cnt);
}

// RAM mapped as QEMU's memory-backend-shm does it, for the hybrid test. shm_open is variadic, so Swift can't call it.
void *engine_test_shared_ram(uint64_t bytes) {
    char name[] = "/lc-engine-test-ram";
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    shm_unlink(name);
    if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0)
        return NULL;
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}
