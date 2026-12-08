/* Direct ring-3 CPUID hypercall ABI for host-backed hardware video decoding
 * and encoding (VideoToolbox / Apple Silicon Media Engine).
 *
 * Works identically on 64-bit (x86_64) and 32-bit (i386) macOS 10.8–26 guests
 * under the strictest App Sandbox (WallpaperVideoExtension, VTDecoderXPCService,
 * Safari WebContent, QuickTime, Photos, etc.) with zero virtio-serial, zero
 * SLiRP TCP, zero guest-video-relay hop, and zero kernel kext.
 *
 * Memory safety: QEMU validates every guest virtual address against the calling
 * vCPU's live page tables (enforcing P, U/S for CPL=3, and R/W for writes) and
 * returns VIM_VIDEO_HC_EFAULT (-14) if any demand-paged buffer page is not yet
 * resident so the guest faults it in cleanly and retries.
 */
#ifndef VIM_PASSTHROUGH_VIDEO_HC_H
#define VIM_PASSTHROUGH_VIDEO_HC_H

#include <stdint.h>

#define VIM_VIDEO_HC_LEAF       0x40000560u
#define VIM_VIDEO_HC_SUB_PROBE  0u
#define VIM_VIDEO_HC_SUB_CALL   1u
#define VIM_VIDEO_HC_SUB_CLOSE  2u
#define VIM_VIDEO_HC_SUB_DRAIN  3u

#define VIM_VIDEO_HC_SIG        0x56494D56u /* "VIMV" */
#define VIM_VIDEO_HC_ABI_VER    1u
#define VIM_VIDEO_HC_ARGS_MAGIC UINT64_C(0x56494D4843303031) /* "VIMHC001" */

#define VIM_VIDEO_HC_OK         0
#define VIM_VIDEO_HC_EINVAL    -22
#define VIM_VIDEO_HC_EFAULT    -14
#define VIM_VIDEO_HC_ENOSPC    -28
#define VIM_VIDEO_HC_ENOMEM    -12
#define VIM_VIDEO_HC_ENODEV    -19

struct VIMVideoDirectTarget {
    uint64_t plane_va[2];
    uint32_t plane_bpr[2];
    uint32_t plane_height[2];
    uint32_t width;
    uint32_t height;
    uint32_t pixfmt;
    uint32_t plane_count;
};

struct VIMVideoHypercallArgs {
    uint64_t magic;        /* VIM_VIDEO_HC_ARGS_MAGIC */
    uint64_t client_token; /* IN/OUT: opaque host client handle (0 on HELLO, returned by HELLO) */
    uint64_t req_va;       /* IN: const struct VIMVideoReq * (or VIMVideoHelloHeader for OP_HELLO) */
    uint64_t in_va;        /* IN: const void * (req.payload_bytes, 0 if none) */
    uint64_t resp_va;      /* OUT: struct VIMVideoResp * */
    uint64_t out_va;       /* OUT: void * (caller-allocated output payload buffer) */
    uint64_t target_va;    /* IN: optional const struct VIMVideoDirectTarget * for zero-copy PB DMA */
    uint32_t out_cap;      /* IN: capacity of out_va in bytes */
    uint32_t out_needed;   /* OUT: required output bytes when hc_status == VIM_VIDEO_HC_ENOSPC */
    uint32_t req_bytes;    /* IN: sizeof(struct VIMVideoReq) or sizeof(struct VIMVideoHelloHeader) */
    int32_t  hc_status;    /* OUT: VIM_VIDEO_HC_* */
};

#endif /* VIM_PASSTHROUGH_VIDEO_HC_H */
