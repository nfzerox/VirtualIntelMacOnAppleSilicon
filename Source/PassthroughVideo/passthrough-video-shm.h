/* Shared-memory slot transport for sandboxed macOS 10.14–26 VideoToolbox services
 * (VTDecoderXPCService, VTEncoderXPCService, etc.) whose Seatbelt profiles deny
 * AF_UNIX connect() to /var/run/vim-video.sock but explicitly allow file-read* and
 * file-write* under /private/var/folders.
 */
#ifndef VIM_PASSTHROUGH_VIDEO_SHM_H
#define VIM_PASSTHROUGH_VIDEO_SHM_H

#include <stdint.h>

#define VIM_VIDEO_SHM_DIR       "/private/var/folders/zz/vim-video-shm"
#define VIM_VIDEO_SHM_CAPS_PATH "/private/var/folders/zz/vim-video-shm/caps.bin"
#define VIM_VIDEO_GPU_CAPS_PATH "/Library/GPUBundles/AppleParavirtGPUMetal.bundle/Contents/Resources/vim-video-caps.bin"
#define VIM_VIDEO_SHM_SLOTS     16u
#define VIM_VIDEO_SHM_MAGIC     UINT64_C(0x56494D53484D3031) /* "VIMSHM01" */
#define VIM_VIDEO_CAPS_MAGIC    UINT64_C(0x56494D4341503031) /* "VIMCAP01" */
#define VIM_VIDEO_SHM_HDR_SIZE  4096u
#define VIM_VIDEO_SHM_BUF_SIZE  (64u * 1024u * 1024u)
#define VIM_VIDEO_SHM_FILE_SIZE ((size_t)VIM_VIDEO_SHM_HDR_SIZE + (size_t)VIM_VIDEO_SHM_BUF_SIZE)

enum VIMVideoShmState {
    VIM_SHM_FREE       = 0u,
    VIM_SHM_OPENING    = 1u, /* Client claimed slot (CAS 0 -> 1); relay opens host channel -> IDLE */
    VIM_SHM_IDLE       = 2u, /* Open & ready for next client request */
    VIM_SHM_REQ_READY  = 3u, /* Client wrote req_len bytes into payload; relay forwards & waits */
    VIM_SHM_RESP_READY = 4u, /* Relay wrote resp_len bytes into payload; client reads -> IDLE */
    VIM_SHM_CLOSING    = 5u, /* Client closing slot; relay tears down host channel -> FREE */
    VIM_SHM_ERROR      = 6u, /* Host/relay transport error; client sees error -> CLOSING */
};

struct VIMVideoShmCaps {
    uint64_t magic;
    uint32_t version;
    uint32_t relay_pid;
    uint64_t host_caps;
};

struct VIMVideoShmHdr {
    uint64_t magic;
    uint32_t state;      /* accessed via __atomic_* */
    uint32_t client_pid; /* accessed via __atomic_* */
    uint32_t relay_pid;  /* accessed via __atomic_* */
    uint32_t generation; /* accessed via __atomic_* */
    uint32_t req_len;
    uint32_t resp_len;
    uint32_t resp_err;
    uint32_t reserved0;
};

#endif /* VIM_PASSTHROUGH_VIDEO_SHM_H */
