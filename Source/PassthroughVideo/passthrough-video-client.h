/* Shared guest-side transport & pixel-buffer helpers for PassthroughVideo.
 * Supports two transports seamlessly:
 *   1. IOKit PassthroughOpenGLTransport / VMsvga2Accel type-2 stream (10.6.3–10.13)
 *   2. Local Unix domain socket /var/run/vim-video.sock -> virtio-serial org.vim.video (10.14–26)
 */
#ifndef VIM_PASSTHROUGH_VIDEO_CLIENT_H
#define VIM_PASSTHROUGH_VIDEO_CLIENT_H

#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "../vendor/source/VMsvga2/AC/UCMethods.h"
#include "../vendor/source/VMsvga2/vminclude/vim_passthrough_opengl.h"
#include "passthrough-video-wire.h"
#include "passthrough-video-shm.h"
#include "passthrough-video-hc.h"

#define VIM_VIDEO_GUEST_SOCK "/var/run/vim-video.sock"

struct VIMVidConn {
    io_connect_t device; /* != 0 when using IOKit VMsvga2Accel transport */
    int sock_fd;         /* >= 0 when using Unix socket / virtio-serial transport */
    int shm_fd;          /* >= 0 when using sandbox-safe SHM slot transport */
    void *shm_base;      /* mmap'd VIM_VIDEO_SHM_FILE_SIZE when shm_fd >= 0 */
    uint64_t hc_token;   /* != 0 when using direct CPUID hypercall transport */
    unsigned char *hc_buf;
    uint32_t hc_buf_cap;
    pthread_mutex_t lock;
    int open;
    uint64_t host_caps;
};

static inline void VIMVidCpuid(uint32_t leaf, uint32_t subleaf,
                               uint32_t ebx_in, uint32_t edx_in,
                               uint32_t *eax_out, uint32_t *ebx_out,
                               uint32_t *ecx_out, uint32_t *edx_out)
{
#if defined(__x86_64__)
    uint32_t a = leaf, b = ebx_in, c = subleaf, d = edx_in;
    __asm__ __volatile__(
        "cpuid"
        : "+a"(a), "+b"(b), "+c"(c), "+d"(d)
        :
        : "memory"
    );
    if (eax_out) *eax_out = a;
    if (ebx_out) *ebx_out = b;
    if (ecx_out) *ecx_out = c;
    if (edx_out) *edx_out = d;
#elif defined(__i386__)
    uint32_t a = leaf, b = ebx_in, c = subleaf, d = edx_in;
    __asm__ __volatile__(
        "xchgl %%ebx, %1\n\t"
        "cpuid\n\t"
        "xchgl %%ebx, %1\n\t"
        : "+a"(a), "+r"(b), "+c"(c), "+d"(d)
        :
        : "memory"
    );
    if (eax_out) *eax_out = a;
    if (ebx_out) *ebx_out = b;
    if (ecx_out) *ecx_out = c;
    if (edx_out) *edx_out = d;
#else
    (void)leaf; (void)subleaf; (void)ebx_in; (void)edx_in;
    if (eax_out) *eax_out = 0;
    if (ebx_out) *ebx_out = 0;
    if (ecx_out) *ecx_out = 0;
    if (edx_out) *edx_out = 0;
#endif
}

static int VIMVidProbeHypercall(uint64_t *caps_out)
{
    const char *explicit_sock = getenv("VIM_PASSTHROUGH_VIDEO_SOCK");
    if (explicit_sock && *explicit_sock) return -1;
    const char *no_hc = getenv("VIM_PASSTHROUGH_VIDEO_NO_HC");
    if (no_hc && strcmp(no_hc, "1") == 0) return -1;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    VIMVidCpuid(VIM_VIDEO_HC_LEAF, VIM_VIDEO_HC_SUB_PROBE, 0, 0, &a, &b, &c, &d);
    if (a != VIM_VIDEO_HC_SIG || b < VIM_VIDEO_HC_ABI_VER) return -1;
    uint64_t caps = ((uint64_t)d << 32) | (uint64_t)c;
    if (caps == 0) return -1;
    if (caps_out) *caps_out = caps;
    return 0;
}

static void VIMVidTouchPages(void *ptr, size_t len, int write_touch)
{
    if (!ptr || len == 0) return;
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    for (size_t off = 0; off < len; off += 4096u) {
        unsigned char v = p[off];
        if (write_touch) p[off] = v;
    }
    unsigned char last = p[len - 1];
    if (write_touch) p[len - 1] = last;
}

static int VIMVidHcEnsureBufLocked(struct VIMVidConn *c, uint32_t need)
{
    if (need == 0) return 0;
    if (need > VIM_VIDEO_MAX_PAYLOAD) return -1;
    if (c->hc_buf && c->hc_buf_cap >= need) return 0;
    uint32_t cap = (need + 0xfffffu) & ~0xfffffu;
    if (cap < 4u * 1024u * 1024u) cap = 4u * 1024u * 1024u;
    if (cap > VIM_VIDEO_MAX_PAYLOAD) cap = VIM_VIDEO_MAX_PAYLOAD;
    unsigned char *nb = (unsigned char *)realloc(c->hc_buf, cap);
    if (!nb) return -1;
    c->hc_buf = nb;
    c->hc_buf_cap = cap;
    VIMVidTouchPages(c->hc_buf, cap, 1);
    return 0;
}

static void VIMVidHcCloseLocked(struct VIMVidConn *c)
{
    if (c->hc_token) {
        struct VIMVideoHypercallArgs args;
        memset(&args, 0, sizeof(args));
        args.magic = VIM_VIDEO_HC_ARGS_MAGIC;
        args.client_token = c->hc_token;
        uintptr_t va = (uintptr_t)&args;
        VIMVidCpuid(VIM_VIDEO_HC_LEAF, VIM_VIDEO_HC_SUB_CLOSE,
                    (uint32_t)(va & 0xffffffffu),
                    (uint32_t)((uint64_t)va >> 32),
                    NULL, NULL, NULL, NULL);
        c->hc_token = 0;
    }
    if (c->hc_buf) {
        free(c->hc_buf);
        c->hc_buf = NULL;
        c->hc_buf_cap = 0;
    }
}

static int VIMVidHcCallLocked(struct VIMVidConn *c,
                              const void *req_hdr, uint32_t req_bytes,
                              const void *in_data, uint32_t in_bytes,
                              const struct VIMVideoDirectTarget *target,
                              struct VIMVideoResp *out_resp,
                              unsigned char **out_data,
                              int borrow_out)
{
    struct VIMVideoHypercallArgs args;
    memset(&args, 0, sizeof(args));
    args.magic = VIM_VIDEO_HC_ARGS_MAGIC;
    args.client_token = c->hc_token;
    args.req_va = (uint64_t)(uintptr_t)req_hdr;
    args.in_va = (uint64_t)(uintptr_t)in_data;
    args.resp_va = (uint64_t)(uintptr_t)out_resp;
    args.out_va = (uint64_t)(uintptr_t)c->hc_buf;
    args.target_va = (uint64_t)(uintptr_t)target;
    args.out_cap = c->hc_buf_cap;
    args.req_bytes = req_bytes;

    uintptr_t ava = (uintptr_t)&args;
    uint32_t lo = (uint32_t)(ava & 0xffffffffu);
    uint32_t hi = (uint32_t)((uint64_t)ava >> 32);
    uint32_t sub = VIM_VIDEO_HC_SUB_CALL;

    for (int attempt = 0; attempt < 4; ++attempt) {
        uint32_t eax = 0, ebx = 0;
        VIMVidCpuid(VIM_VIDEO_HC_LEAF, sub, lo, hi, &eax, &ebx, NULL, NULL);
        int32_t st = (int32_t)eax;
        if (st == VIM_VIDEO_HC_OK) {
            if (c->hc_token == 0) {
                c->hc_token = args.client_token;
            }
            if (out_resp->payload_bytes > 0 && out_data) {
                if (borrow_out) {
                    *out_data = c->hc_buf;
                } else {
                    unsigned char *copy = (unsigned char *)malloc(out_resp->payload_bytes);
                    if (!copy) return -1;
                    memcpy(copy, c->hc_buf, out_resp->payload_bytes);
                    *out_data = copy;
                }
            }
            return 0;
        }
        if (st == VIM_VIDEO_HC_ENOSPC && ebx > 0) {
            if (VIMVidHcEnsureBufLocked(c, ebx) != 0) return -1;
            args.out_va = (uint64_t)(uintptr_t)c->hc_buf;
            args.out_cap = c->hc_buf_cap;
            sub = VIM_VIDEO_HC_SUB_DRAIN;
            continue;
        }
        if (st == VIM_VIDEO_HC_EFAULT) {
            VIMVidTouchPages(&args, sizeof(args), 1);
            VIMVidTouchPages((void *)req_hdr, req_bytes, 0);
            if (in_data && in_bytes) VIMVidTouchPages((void *)in_data, in_bytes, 0);
            VIMVidTouchPages(out_resp, sizeof(*out_resp), 1);
            if (c->hc_buf && c->hc_buf_cap) VIMVidTouchPages(c->hc_buf, c->hc_buf_cap, 1);
            if (ebx > 0) sub = VIM_VIDEO_HC_SUB_DRAIN;
            continue;
        }
        return -1;
    }
    return -1;
}

static int VIMVidTransferLocked(struct VIMVidConn *c, void *buf, size_t bytes, int writing)
{
    unsigned char *p = (unsigned char *)buf;
    if (c->sock_fd >= 0) {
        while (bytes > 0) {
            ssize_t n = writing ? send(c->sock_fd, p, bytes, 0)
                                : recv(c->sock_fd, p, bytes, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return -1;
            p += (size_t)n;
            bytes -= (size_t)n;
        }
        return 0;
    }
    while (bytes > 0) {
        uint32_t chunk = bytes > VIM_GL_CHUNK ? VIM_GL_CHUNK : (uint32_t)bytes;
        struct VIMGLTransfer req = { writing ? 2u : 3u, chunk, (uintptr_t)p };
        struct VIMGLResult res = { 0, 0 };
        size_t res_sz = sizeof(res);
        IOReturn kr = IOConnectCallStructMethod(
            c->device, kIOVM2DDirectGLTransfer,
            &req, sizeof(req), &res, &res_sz);
        if (kr != kIOReturnSuccess || res_sz != sizeof(res) ||
            res.count <= 0 || (uint32_t)res.count > chunk) {
            return -1;
        }
        p += (size_t)res.count;
        bytes -= (size_t)res.count;
    }
    return 0;
}

static int VIMVidOpenIOKit(struct VIMVidConn *c)
{
    CFMutableDictionaryRef match = IOServiceMatching("PassthroughOpenGLTransport");
    io_service_t svc = match ? IOServiceGetMatchingService(kIOMasterPortDefault, match) : 0;
    if (!svc) {
        match = IOServiceMatching("VMsvga2Accel");
        svc = match ? IOServiceGetMatchingService(kIOMasterPortDefault, match) : 0;
    }
    if (!svc) return -1;

    io_connect_t dev = 0;
    IOReturn kr = IOServiceOpen(svc, mach_task_self(), 2, &dev);
    IOObjectRelease(svc);
    if (kr != kIOReturnSuccess || !dev) return -1;

    struct VIMGLTransfer open_req = { 1u, 0u, 0u };
    struct VIMGLResult open_res = { 0, 0 };
    size_t res_sz = sizeof(open_res);
    kr = IOConnectCallStructMethod(dev, kIOVM2DDirectGLTransfer, &open_req, sizeof(open_req), &open_res, &res_sz);
    if (kr != kIOReturnSuccess || res_sz != sizeof(open_res) || open_res.count != 0) {
        IOServiceClose(dev);
        return -1;
    }
    c->device = dev;
    return 0;
}

static int VIMVidOpenUnixSocket(struct VIMVidConn *c)
{
    const char *sock_path = getenv("VIM_PASSTHROUGH_VIDEO_SOCK");
    if (!sock_path || !*sock_path) sock_path = VIM_VIDEO_GUEST_SOCK;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) return -1;
    strlcpy(addr.sun_path, sock_path, sizeof(addr.sun_path));

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    c->sock_fd = fd;
    return 0;
}

static void VIMVidShmCloseLocked(struct VIMVidConn *c)
{
#if defined(__x86_64__)
    if (c->shm_base) {
        struct VIMVideoShmHdr *hdr = (struct VIMVideoShmHdr *)c->shm_base;
        __atomic_store_n(&hdr->state, VIM_SHM_CLOSING, __ATOMIC_RELEASE);
        munmap(c->shm_base, VIM_VIDEO_SHM_FILE_SIZE);
        c->shm_base = NULL;
    }
    if (c->shm_fd >= 0) {
        close(c->shm_fd);
        c->shm_fd = -1;
    }
#else
    (void)c;
#endif
}

static int VIMVidOpenShm(struct VIMVidConn *c)
{
#if defined(__x86_64__)
    const char *shm_dir = getenv("VIM_PASSTHROUGH_VIDEO_SHM_DIR");
    if (!shm_dir || !*shm_dir) shm_dir = VIM_VIDEO_SHM_DIR;

    for (uint32_t i = 0; i < VIM_VIDEO_SHM_SLOTS; ++i) {
        char path[256];
        snprintf(path, sizeof(path), "%s/slot-%02u.shm", shm_dir, i);
        int fd = open(path, O_RDWR);
        if (fd < 0) continue;
        void *base = mmap(NULL, VIM_VIDEO_SHM_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (base == MAP_FAILED) {
            close(fd);
            continue;
        }
        struct VIMVideoShmHdr *hdr = (struct VIMVideoShmHdr *)base;
        if (hdr->magic != VIM_VIDEO_SHM_MAGIC ||
            __atomic_load_n(&hdr->relay_pid, __ATOMIC_ACQUIRE) == 0) {
            munmap(base, VIM_VIDEO_SHM_FILE_SIZE);
            close(fd);
            continue;
        }
        uint32_t expected = VIM_SHM_FREE;
        if (!__atomic_compare_exchange_n(&hdr->state, &expected, VIM_SHM_OPENING,
                                         false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            munmap(base, VIM_VIDEO_SHM_FILE_SIZE);
            close(fd);
            continue;
        }
        __atomic_store_n(&hdr->client_pid, (uint32_t)getpid(), __ATOMIC_RELEASE);
        __atomic_fetch_add(&hdr->generation, 1u, __ATOMIC_ACQ_REL);

        int ready = 0;
        for (int wait = 0; wait < 6000; ++wait) {
            uint32_t st = __atomic_load_n(&hdr->state, __ATOMIC_ACQUIRE);
            if (st == VIM_SHM_IDLE) { ready = 1; break; }
            if (st == VIM_SHM_ERROR || st == VIM_SHM_FREE) break;
            if (wait < 200) sched_yield();
            else usleep(500);
        }
        if (ready) {
            c->shm_fd = fd;
            c->shm_base = base;
            return 0;
        }
        __atomic_store_n(&hdr->state, VIM_SHM_CLOSING, __ATOMIC_RELEASE);
        munmap(base, VIM_VIDEO_SHM_FILE_SIZE);
        close(fd);
        return -1;
    }
    return -1;
#else
    (void)c;
    return -1;
#endif
}

static int VIMVidShmRoundtripLocked(struct VIMVidConn *c,
                                    const void *hdr_in, size_t hdr_len,
                                    const void *pay_in, size_t pay_len,
                                    struct VIMVideoResp *out_resp,
                                    unsigned char **out_data)
{
#if defined(__x86_64__)
    if (!c->shm_base) return -1;
    if (hdr_len + pay_len == 0 || hdr_len + pay_len > VIM_VIDEO_SHM_BUF_SIZE) return -1;

    struct VIMVideoShmHdr *hdr = (struct VIMVideoShmHdr *)c->shm_base;
    unsigned char *data = (unsigned char *)c->shm_base + VIM_VIDEO_SHM_HDR_SIZE;
    if (__atomic_load_n(&hdr->state, __ATOMIC_ACQUIRE) != VIM_SHM_IDLE) return -1;

    memcpy(data, hdr_in, hdr_len);
    if (pay_len > 0 && pay_in) {
        memcpy(data + hdr_len, pay_in, pay_len);
    }
    hdr->req_len = (uint32_t)(hdr_len + pay_len);
    hdr->resp_len = 0;
    hdr->resp_err = 0;
    __atomic_store_n(&hdr->state, VIM_SHM_REQ_READY, __ATOMIC_RELEASE);

    uint32_t st = VIM_SHM_REQ_READY;
    for (int wait = 0; wait < 75000; ++wait) {
        st = __atomic_load_n(&hdr->state, __ATOMIC_ACQUIRE);
        if (st == VIM_SHM_RESP_READY || st == VIM_SHM_ERROR || st == VIM_SHM_FREE) break;
        if (wait < 200) sched_yield();
        else usleep(200);
    }
    if (st != VIM_SHM_RESP_READY || hdr->resp_err != 0 || hdr->resp_len < sizeof(*out_resp)) {
        return -1;
    }
    memcpy(out_resp, data, sizeof(*out_resp));
    if (out_resp->payload_bytes > 0) {
        if (out_resp->payload_bytes > VIM_VIDEO_MAX_PAYLOAD ||
            sizeof(*out_resp) + (size_t)out_resp->payload_bytes > (size_t)hdr->resp_len) {
            return -1;
        }
        if (out_data) {
            unsigned char *buf = (unsigned char *)malloc(out_resp->payload_bytes);
            if (!buf) return -1;
            memcpy(buf, data + sizeof(*out_resp), out_resp->payload_bytes);
            *out_data = buf;
        }
    }
    __atomic_store_n(&hdr->state, VIM_SHM_IDLE, __ATOMIC_RELEASE);
    return 0;
#else
    (void)c; (void)hdr_in; (void)hdr_len; (void)pay_in; (void)pay_len;
    (void)out_resp; (void)out_data;
    return -1;
#endif
}

static int VIMVidReadCachedCaps(uint64_t *out_caps)
{
    if (VIMVidProbeHypercall(out_caps) == 0) {
        return 0;
    }
#if defined(__x86_64__)
    /* Check /Library/GPUBundles first (readable in every (system-graphics) sandbox without logging denials). */
    static const char *paths[2] = { VIM_VIDEO_GPU_CAPS_PATH, VIM_VIDEO_SHM_CAPS_PATH };
    for (int i = 0; i < 2; ++i) {
        int fd = open(paths[i], O_RDONLY);
        if (fd < 0) continue;
        struct VIMVideoShmCaps caps;
        ssize_t n = read(fd, &caps, sizeof(caps));
        close(fd);
        if (n == (ssize_t)sizeof(caps) &&
            caps.magic == VIM_VIDEO_CAPS_MAGIC &&
            caps.version == VIM_VIDEO_WIRE_VERSION &&
            caps.host_caps != 0) {
            *out_caps = caps.host_caps;
            return 0;
        }
    }
#else
    (void)out_caps;
#endif
    return -1;
}

static int VIMVidConnOpen(struct VIMVidConn *c)
{
    memset(c, 0, sizeof(*c));
    c->sock_fd = -1;
    c->shm_fd = -1;
    pthread_mutex_init(&c->lock, NULL);

    const char *disable = getenv("VIM_PASSTHROUGH_VIDEO_DISABLE");
    if (disable && strcmp(disable, "1") == 0) return -1;

    struct VIMVideoHelloHeader hello;
    memset(&hello, 0, sizeof(hello));
    hello.op = VIM_VIDEO_HELLO;
    hello.args[0] = VIM_VIDEO_WIRE_MAGIC;
    hello.args[1] = VIM_VIDEO_WIRE_VERSION;

    struct VIMVideoResp hresp;
    memset(&hresp, 0, sizeof(hresp));

    /* Priority #1: Direct ring-3 CPUID hypercall -> QEMU host VideoToolbox Media Engine.
     * Works inside any App Sandbox (WallpaperVideoExtension, VTDecoderXPCService, Safari)
     * on both x86_64 and i386 (macOS 10.8–26) with direct RAM DMA (>10 GB/s, zero packets). */
    uint64_t hc_caps = 0;
    if (VIMVidProbeHypercall(&hc_caps) == 0 &&
        VIMVidHcCallLocked(c, &hello, (uint32_t)sizeof(hello), NULL, 0, NULL, &hresp, NULL, 0) == 0 &&
        c->hc_token != 0 &&
        hresp.status == 0 &&
        hresp.results[0] == VIM_VIDEO_WIRE_MAGIC) {
        c->host_caps = hresp.results[4] ? hresp.results[4] : hc_caps;
        c->open = 1;
        return 0;
    }
    VIMVidHcCloseLocked(c);
    memset(&hresp, 0, sizeof(hresp));

    int opened = 0;
#if defined(__x86_64__)
    /* Sandboxed VideoToolbox XPC services (VTDecoderXPCService, VTEncoderXPCService)
     * allow RW access to /private/var/folders but deny connect() on /var/run/vim-video.sock.
     * Prefer SHM first when running inside those services to avoid Seatbelt deny log spam. */
    const char *prog = getprogname();
    int prefer_shm = (prog && (strcmp(prog, "VTDecoderXPCService") == 0 ||
                               strcmp(prog, "VTEncoderXPCService") == 0));
    if (prefer_shm) {
        opened = (VIMVidOpenShm(c) == 0 ||
                  VIMVidOpenUnixSocket(c) == 0 ||
                  VIMVidOpenIOKit(c) == 0);
    } else
#endif
    {
        opened = (VIMVidOpenIOKit(c) == 0 ||
                  VIMVidOpenUnixSocket(c) == 0 ||
                  VIMVidOpenShm(c) == 0);
    }
    if (!opened) {
        pthread_mutex_destroy(&c->lock);
        return -1;
    }

    int herr;
    if (c->shm_base) {
        herr = VIMVidShmRoundtripLocked(c, &hello, sizeof(hello), NULL, 0, &hresp, NULL);
    } else {
        herr = VIMVidTransferLocked(c, &hello, sizeof(hello), 1) ||
               VIMVidTransferLocked(c, &hresp, sizeof(hresp), 0);
    }
    if (herr ||
        hresp.status != 0 ||
        hresp.results[0] != VIM_VIDEO_WIRE_MAGIC) {
        if (c->device) { IOServiceClose(c->device); c->device = 0; }
        if (c->sock_fd >= 0) { close(c->sock_fd); c->sock_fd = -1; }
        VIMVidShmCloseLocked(c);
        pthread_mutex_destroy(&c->lock);
        return -1;
    }
    c->host_caps = hresp.results[4];
    if (!c->host_caps) {
        /* Backwards compatibility with older host executors that didn't populate results[4] */
        if (hresp.results[2]) c->host_caps |= VIM_VID_CAP_H264_DEC | VIM_VID_CAP_H264_ENC;
        if (hresp.results[3]) c->host_caps |= VIM_VID_CAP_HEVC_DEC | VIM_VID_CAP_HEVC_ENC;
    }
    c->open = 1;
    return 0;
}

static void VIMVidConnClose(struct VIMVidConn *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    if (c->device) { IOServiceClose(c->device); c->device = 0; }
    if (c->sock_fd >= 0) { close(c->sock_fd); c->sock_fd = -1; }
    VIMVidShmCloseLocked(c);
    VIMVidHcCloseLocked(c);
    c->open = 0;
    pthread_mutex_unlock(&c->lock);
    pthread_mutex_destroy(&c->lock);
}

static int VIMVidCallEx(struct VIMVidConn *c, const struct VIMVideoReq *req, const void *in_data,
                        const struct VIMVideoDirectTarget *target,
                        struct VIMVideoResp *out_resp, unsigned char **out_data,
                        int borrow_out, int *out_is_borrowed)
{
    if (out_data) *out_data = NULL;
    if (out_is_borrowed) *out_is_borrowed = 0;
    memset(out_resp, 0, sizeof(*out_resp));
    pthread_mutex_lock(&c->lock);
    if (!c->open || (!c->device && c->sock_fd < 0 && !c->shm_base && !c->hc_token)) {
        pthread_mutex_unlock(&c->lock);
        out_resp->status = -12913; /* kVTVideoDecoderNotAvailableNowErr */
        return -1;
    }
    int err;
    if (c->hc_token) {
        err = VIMVidHcCallLocked(c, req, (uint32_t)sizeof(*req), in_data,
                                 in_data ? req->payload_bytes : 0,
                                 target, out_resp, out_data, borrow_out);
        if (!err && borrow_out && out_is_borrowed && out_data && *out_data) {
            *out_is_borrowed = 1;
        }
    } else if (c->shm_base) {
        err = VIMVidShmRoundtripLocked(c, req, sizeof(*req), in_data,
                                       in_data ? req->payload_bytes : 0,
                                       out_resp, out_data);
    } else {
        err = VIMVidTransferLocked(c, (void *)req, sizeof(*req), 1);
        if (!err && req->payload_bytes && in_data) {
            err = VIMVidTransferLocked(c, (void *)in_data, req->payload_bytes, 1);
        }
        if (!err) err = VIMVidTransferLocked(c, out_resp, sizeof(*out_resp), 0);
        if (!err && out_resp->payload_bytes > 0) {
            if (out_resp->payload_bytes > VIM_VIDEO_MAX_PAYLOAD) {
                err = -1;
            } else {
                unsigned char *buf = (unsigned char *)malloc(out_resp->payload_bytes);
                if (!buf) err = -1;
                else if (VIMVidTransferLocked(c, buf, out_resp->payload_bytes, 0)) { free(buf); err = -1; }
                else if (out_data) *out_data = buf;
                else free(buf);
            }
        }
    }
    if (err) {
        if (c->device) { IOServiceClose(c->device); c->device = 0; }
        if (c->sock_fd >= 0) { close(c->sock_fd); c->sock_fd = -1; }
        VIMVidShmCloseLocked(c);
        VIMVidHcCloseLocked(c);
        c->open = 0;
        out_resp->status = -12911; /* kVTVideoDecoderMalfunctionErr */
    }
    pthread_mutex_unlock(&c->lock);
    return err;
}

static int VIMVidCall(struct VIMVidConn *c, const struct VIMVideoReq *req, const void *in_data,
                      struct VIMVideoResp *out_resp, unsigned char **out_data)
{
    return VIMVidCallEx(c, req, in_data, NULL, out_resp, out_data, 0, NULL);
}

static int VIMVidZeroCopyGPUEnabled(uint64_t host_caps)
{
    if (!(host_caps & VIM_VID_CAP_GPU_SURFACE)) return 0;
    const char *env = getenv("VIM_VIDEO_ZERO_COPY_GPU");
    return (env && strcmp(env, "1") == 0) ? 1 : 0;
}

static CVPixelBufferRef VIMVidUnpackPixelBuffer(CVPixelBufferPoolRef pool,
                                                const struct VIMVideoDecodedFrameHdr *hdr,
                                                const unsigned char *px_data, size_t px_bytes)
{
    CVPixelBufferRef pb = NULL;
    if (pool) {
        CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
        if (pb && ((uint32_t)CVPixelBufferGetPixelFormatType(pb) != hdr->pixel_format ||
                   (uint32_t)CVPixelBufferGetWidth(pb) != hdr->width ||
                   (uint32_t)CVPixelBufferGetHeight(pb) != hdr->height)) {
            CVPixelBufferRelease(pb);
            pb = NULL;
        }
    }
    if (!pb) {
        CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFMutableDictionaryRef iosurf = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, iosurf);
        CVPixelBufferCreate(kCFAllocatorDefault, hdr->width, hdr->height, hdr->pixel_format, attrs, &pb);
        CFRelease(iosurf);
        CFRelease(attrs);
    }
    if (!pb) return NULL;

    if (!(hdr->frame_flags & VIM_VID_FRAME_FLAG_GPU_ONLY) && px_bytes > 0 && px_data) {
        CVPixelBufferLockBaseAddress(pb, 0);
        size_t pos = 0;
        if (CVPixelBufferIsPlanar(pb)) {
            size_t pc = CVPixelBufferGetPlaneCount(pb);
            if (pc > hdr->plane_count) pc = hdr->plane_count;
            for (size_t p = 0; p < pc; ++p) {
                unsigned char *dst = (unsigned char *)CVPixelBufferGetBaseAddressOfPlane(pb, p);
                size_t dbpr = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
                size_t sstride = hdr->plane_stride[p];
                size_t ph = hdr->plane_height[p];
                size_t copy_w = sstride < dbpr ? sstride : dbpr;
                if (pos + sstride * ph <= px_bytes) {
                    if (sstride == dbpr) {
                        memcpy(dst, px_data + pos, sstride * ph);
                    } else {
                        for (size_t y = 0; y < ph; ++y) {
                            memcpy(dst + y * dbpr, px_data + pos + y * sstride, copy_w);
                        }
                    }
                }
                pos += hdr->plane_bytes[p];
            }
        } else {
            unsigned char *dst = (unsigned char *)CVPixelBufferGetBaseAddress(pb);
            size_t dbpr = CVPixelBufferGetBytesPerRow(pb);
            size_t sstride = hdr->plane_stride[0];
            size_t copy_w = sstride < dbpr ? sstride : dbpr;
            if (pos + sstride * hdr->height <= px_bytes) {
                for (uint32_t y = 0; y < hdr->height; ++y) {
                    memcpy(dst + y * dbpr, px_data + pos + y * sstride, copy_w);
                }
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);
    }

    IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
    if (surf) {
        if (hdr->host_surface_token != 0) {
            int64_t tok = (int64_t)hdr->host_surface_token;
            int32_t seed = (int32_t)IOSurfaceGetSeed(surf);
            CFNumberRef n_tok = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &tok);
            CFNumberRef n_seed = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &seed);
            if (n_tok) {
                IOSurfaceSetValue(surf, CFSTR("VIMHostVideoSurfaceToken"), n_tok);
                CFRelease(n_tok);
            }
            if (n_seed) {
                IOSurfaceSetValue(surf, CFSTR("VIMHostVideoSurfaceSeed"), n_seed);
                CFRelease(n_seed);
            }
        } else {
            IOSurfaceRemoveValue(surf, CFSTR("VIMHostVideoSurfaceToken"));
            IOSurfaceRemoveValue(surf, CFSTR("VIMHostVideoSurfaceSeed"));
        }
    }
    return pb;
}

#endif /* VIM_PASSTHROUGH_VIDEO_CLIENT_H */
