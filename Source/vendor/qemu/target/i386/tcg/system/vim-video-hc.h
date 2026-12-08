#ifndef VIM_VIDEO_HC_H
#define VIM_VIDEO_HC_H

#include <stdbool.h>
#include <stdint.h>

typedef struct CPUState CPUState;

/* Handles CPUID leaf 0x40000560 ("VIMV") direct hardware video hypercalls.
 * Runs on the calling vCPU thread without holding the BQL so Apple Silicon
 * Media Engine decode/encode never stalls other vCPUs.
 * Returns true if leaf == 0x40000560 was handled. */
bool vim_video_hc_cpuid(CPUState *cs, uint32_t leaf, uint32_t subleaf,
                        uint64_t args_va, uint64_t cr3, uint64_t cr0,
                        uint64_t cr4, uint64_t efer, uint32_t cpl,
                        uint32_t out[4]);

/* Close and release all open host video sessions (called on VM reset/snapshot load). */
void vim_video_hc_reset(void);

#endif /* VIM_VIDEO_HC_H */
