/* Host-side PassthroughVideo executor (Apple Silicon / Intel Hardware Media Engine).
 * Included by:
 *   1. passthrough-opengl-host.c (libVIMPassthroughOpenGLHost.dylib) for 10.6.3–10.13
 *   2. VIMVideoBridge.m (Virtual Intel Mac.app) with VIM_VIDEO_HOST_STANDALONE for 10.14–26
 *
 * Executes guest H.264, HEVC (8/10-bit), ProRes, VP9, and AV1 hardware decode & encode
 * sessions directly on the host Mac's VideoToolbox Media Engine. */

#include <VideoToolbox/VideoToolbox.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#ifndef VIM_VIDEO_HOST_STANDALONE
#include <IOSurface/IOSurface.h>
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "../PassthroughVideo/passthrough-video-wire.h"

#ifndef VIM_VIDEO_HOST_STANDALONE
_Static_assert(sizeof(struct VIMVideoHelloHeader) == sizeof(struct DGMessage),
               "VIMVideoHelloHeader must match DGMessage layout");

/* Thread-safe LRU registry of decoded host GPU IOSurfaces shared in-process
 * between PassthroughVideo and PassthroughOpenGL (zero-copy Video -> GL). */
#define VIM_VID_SURF_SLOTS 32
struct VIMVidSurfEntry {
    uint64_t token;
    IOSurfaceRef surface;
    uint64_t use_seq;
};
static pthread_mutex_t vim_vid_surf_lock = PTHREAD_MUTEX_INITIALIZER;
static struct VIMVidSurfEntry vim_vid_surfs[VIM_VID_SURF_SLOTS];
static uint64_t vim_vid_surf_next_token = 1;
static uint64_t vim_vid_surf_clock = 1;

static uint64_t VIMVideoHostRegisterIOSurface(IOSurfaceRef surf)
{
    if (!surf) return 0;
    pthread_mutex_lock(&vim_vid_surf_lock);
    uint64_t tok = vim_vid_surf_next_token++;
    if (tok == 0) tok = vim_vid_surf_next_token++;
    int slot = -1;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < VIM_VID_SURF_SLOTS; ++i) {
        if (!vim_vid_surfs[i].surface) { slot = i; break; }
        if (vim_vid_surfs[i].use_seq < oldest) { oldest = vim_vid_surfs[i].use_seq; slot = i; }
    }
    IOSurfaceRef prev = vim_vid_surfs[slot].surface;
    vim_vid_surfs[slot].token = tok;
    vim_vid_surfs[slot].surface = (IOSurfaceRef)CFRetain(surf);
    vim_vid_surfs[slot].use_seq = ++vim_vid_surf_clock;
    pthread_mutex_unlock(&vim_vid_surf_lock);
    if (prev) CFRelease(prev);
    return tok;
}

static IOSurfaceRef VIMVideoHostCopyIOSurface(uint64_t token)
{
    if (!token) return NULL;
    IOSurfaceRef out = NULL;
    pthread_mutex_lock(&vim_vid_surf_lock);
    for (int i = 0; i < VIM_VID_SURF_SLOTS; ++i) {
        if (vim_vid_surfs[i].token == token && vim_vid_surfs[i].surface) {
            vim_vid_surfs[i].use_seq = ++vim_vid_surf_clock;
            out = (IOSurfaceRef)CFRetain(vim_vid_surfs[i].surface);
            break;
        }
    }
    pthread_mutex_unlock(&vim_vid_surf_lock);
    return out;
}

static void VIMVideoHostReleaseIOSurface(uint64_t token)
{
    if (!token) return;
    IOSurfaceRef prev = NULL;
    pthread_mutex_lock(&vim_vid_surf_lock);
    for (int i = 0; i < VIM_VID_SURF_SLOTS; ++i) {
        if (vim_vid_surfs[i].token == token && vim_vid_surfs[i].surface) {
            prev = vim_vid_surfs[i].surface;
            vim_vid_surfs[i].surface = NULL;
            vim_vid_surfs[i].token = 0;
            vim_vid_surfs[i].use_seq = 0;
            break;
        }
    }
    pthread_mutex_unlock(&vim_vid_surf_lock);
    if (prev) CFRelease(prev);
}
#endif

struct VIMVidDecodedNode {
    struct VIMVidDecodedNode *next;
    OSStatus status;
    CVPixelBufferRef pb;
    CMTime pts;
    CMTime dur;
};

struct VIMVidEncodedNode {
    struct VIMVidEncodedNode *next;
    struct VIMVideoEncodedFrameHdr hdr;
    unsigned char *ext;
    unsigned char *bitstream;
};

struct VIMVidDecSession {
    uint64_t id;
    VTDecompressionSessionRef vt;
    CMVideoFormatDescriptionRef fmt;
    uint32_t codec_type;
    uint32_t width, height;
    uint32_t pixfmt;
    pthread_mutex_t out_lock;
    OSStatus last_error;
    struct VIMVidDecodedNode *head, *tail;
    uint32_t out_count;
};

struct VIMVidEncSession {
    uint64_t id;
    VTCompressionSessionRef vt;
    uint32_t codec_type;
    uint32_t width, height;
    uint32_t pixfmt;
    int sent_ext;
    int allow_reordering;
    pthread_mutex_t out_lock;
    struct VIMVidEncodedNode *head, *tail;
    uint32_t out_count;
};

struct VIMVideoHostState {
    uint64_t next_id;
    struct VIMVidDecSession *decs[16];
    struct VIMVidEncSession *encs[16];
    /* Optional zero-copy direct-to-guest-CVPixelBuffer callback (used by vim-video-hc.c). */
    int (*direct_copy_pb)(void *ctx, CVPixelBufferRef pb, const struct VIMVideoDecodedFrameHdr *hdr);
    void *direct_copy_ctx;
};

static uint64_t VIMVideoProbeHostCaps(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static uint64_t cached_caps = 0;
    (void)once;
    if (cached_caps) return cached_caps;

    uint64_t caps = VIM_VID_CAP_H264_DEC | VIM_VID_CAP_H264_ENC | VIM_VID_CAP_DEC_QUEUE;
#ifndef VIM_VIDEO_HOST_STANDALONE
    caps |= VIM_VID_CAP_GPU_SURFACE;
#endif

    void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_LOCAL);
    Boolean (*isHWDec)(CMVideoCodecType) = vt ? (Boolean (*)(CMVideoCodecType))dlsym(vt, "VTIsHardwareDecodeSupported") : NULL;
    void (*regSupp)(CMVideoCodecType) = vt ? (void (*)(CMVideoCodecType))dlsym(vt, "VTRegisterSupplementalVideoDecoderIfAvailable") : NULL;

    if (regSupp) {
        regSupp(0x76703039u /* 'vp09' */);
        regSupp(0x61763031u /* 'av01' */);
    }

    if (isHWDec) {
        if (isHWDec(kCMVideoCodecType_HEVC)) caps |= VIM_VID_CAP_HEVC_DEC | VIM_VID_CAP_HEVC_10BIT;
        if (isHWDec(kCMVideoCodecType_AppleProRes422)) caps |= VIM_VID_CAP_PRORES_DEC;
        if (isHWDec(0x76703039u /* 'vp09' */)) caps |= VIM_VID_CAP_VP9_DEC;
        if (isHWDec(0x61763031u /* 'av01' */)) caps |= VIM_VID_CAP_AV1_DEC;
    } else {
        caps |= VIM_VID_CAP_HEVC_DEC | VIM_VID_CAP_HEVC_10BIT;
    }

    CFArrayRef enc_list = NULL;
    if (VTCopyVideoEncoderList(NULL, &enc_list) == noErr && enc_list) {
        CFIndex n = CFArrayGetCount(enc_list);
        for (CFIndex i = 0; i < n; ++i) {
            CFDictionaryRef item = (CFDictionaryRef)CFArrayGetValueAtIndex(enc_list, i);
            if (!item || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
            CFNumberRef ct_num = (CFNumberRef)CFDictionaryGetValue(item, kVTVideoEncoderList_CodecType);
            int32_t ct = 0;
            if (!ct_num || !CFNumberGetValue(ct_num, kCFNumberSInt32Type, &ct)) continue;
            CFBooleanRef hw = (CFBooleanRef)CFDictionaryGetValue(item, CFSTR("IsHardwareAccelerated"));
            int is_hw = (hw && CFGetTypeID(hw) == CFBooleanGetTypeID() && CFBooleanGetValue(hw));
            if (ct == (int32_t)kCMVideoCodecType_HEVC && is_hw) {
                caps |= VIM_VID_CAP_HEVC_ENC | VIM_VID_CAP_HEVC_10BIT;
            } else if ((ct == (int32_t)kCMVideoCodecType_AppleProRes422 ||
                        ct == (int32_t)kCMVideoCodecType_AppleProRes422HQ ||
                        ct == (int32_t)kCMVideoCodecType_AppleProRes4444) && is_hw) {
                caps |= VIM_VID_CAP_PRORES_ENC;
            }
        }
        CFRelease(enc_list);
    } else {
        caps |= VIM_VID_CAP_HEVC_ENC;
    }

    cached_caps = caps;
    return caps;
}

static void VIMVidFreeDecodedList(struct VIMVidDecodedNode *n)
{
    while (n) {
        struct VIMVidDecodedNode *nx = n->next;
        if (n->pb) CVPixelBufferRelease(n->pb);
        free(n);
        n = nx;
    }
}

static void VIMVidFreeEncodedList(struct VIMVidEncodedNode *n)
{
    while (n) {
        struct VIMVidEncodedNode *nx = n->next;
        free(n->ext);
        free(n->bitstream);
        free(n);
        n = nx;
    }
}

static void VIMVidDestroyDec(struct VIMVidDecSession *d)
{
    if (!d) return;
    if (d->vt) {
        VTDecompressionSessionWaitForAsynchronousFrames(d->vt);
        VTDecompressionSessionInvalidate(d->vt);
        CFRelease(d->vt);
    }
    if (d->fmt) CFRelease(d->fmt);
    VIMVidFreeDecodedList(d->head);
    pthread_mutex_destroy(&d->out_lock);
    free(d);
}

static void VIMVidDestroyEnc(struct VIMVidEncSession *e)
{
    if (!e) return;
    if (e->vt) {
        VTCompressionSessionInvalidate(e->vt);
        CFRelease(e->vt);
    }
    VIMVidFreeEncodedList(e->head);
    pthread_mutex_destroy(&e->out_lock);
    free(e);
}

static void VIMVideoHostCleanup(struct VIMVideoHostState *st)
{
    if (!st) return;
    for (int i = 0; i < 16; ++i) {
        if (st->decs[i]) { VIMVidDestroyDec(st->decs[i]); st->decs[i] = NULL; }
        if (st->encs[i]) { VIMVidDestroyEnc(st->encs[i]); st->encs[i] = NULL; }
    }
}

static void VIMVidDecodeCallback(void *decompressionOutputRefCon,
                                 void *sourceFrameRefCon,
                                 OSStatus status,
                                 VTDecodeInfoFlags infoFlags,
                                 CVImageBufferRef imageBuffer,
                                 CMTime presentationTimeStamp,
                                 CMTime presentationDuration)
{
    (void)sourceFrameRefCon;
    (void)infoFlags;
    struct VIMVidDecSession *d = (struct VIMVidDecSession *)decompressionOutputRefCon;
    if (!d) return;
    pthread_mutex_lock(&d->out_lock);
    if (status != noErr) {
        d->last_error = status;
    } else if (imageBuffer) {
        struct VIMVidDecodedNode *node = (struct VIMVidDecodedNode *)calloc(1, sizeof(*node));
        if (node) {
            node->status = status;
            node->pb = CVPixelBufferRetain(imageBuffer);
            node->pts = presentationTimeStamp;
            node->dur = presentationDuration;
            if (d->tail) d->tail->next = node; else d->head = node;
            d->tail = node;
            d->out_count++;
        }
    }
    pthread_mutex_unlock(&d->out_lock);
}

static size_t VIMVidCalcPixelBufferBytes(CVPixelBufferRef pb, struct VIMVideoDecodedFrameHdr *hdr)
{
    hdr->width = (uint32_t)CVPixelBufferGetWidth(pb);
    hdr->height = (uint32_t)CVPixelBufferGetHeight(pb);
    hdr->pixel_format = (uint32_t)CVPixelBufferGetPixelFormatType(pb);
    size_t total = 0;
    if (CVPixelBufferIsPlanar(pb)) {
        size_t pc = CVPixelBufferGetPlaneCount(pb);
        if (pc > 2) pc = 2;
        hdr->plane_count = (uint32_t)pc;
        for (size_t p = 0; p < pc; ++p) {
            size_t pw = CVPixelBufferGetWidthOfPlane(pb, p);
            size_t ph = CVPixelBufferGetHeightOfPlane(pb, p);
            size_t tight_stride = VIMVideoTightPlaneStride(hdr->pixel_format, p, pw);
            size_t sbpr = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
            if (sbpr < tight_stride) tight_stride = sbpr;
            hdr->plane_stride[p] = (uint32_t)tight_stride;
            hdr->plane_height[p] = (uint32_t)ph;
            hdr->plane_bytes[p] = (uint32_t)(tight_stride * ph);
            total += hdr->plane_bytes[p];
        }
    } else {
        hdr->plane_count = 1;
        size_t bpp = VIMVideoPackedBytesPerPixel(hdr->pixel_format);
        size_t tight_stride = hdr->width * bpp;
        size_t sbpr = CVPixelBufferGetBytesPerRow(pb);
        if (sbpr < tight_stride) tight_stride = sbpr;
        hdr->plane_stride[0] = (uint32_t)tight_stride;
        hdr->plane_height[0] = hdr->height;
        hdr->plane_bytes[0] = (uint32_t)(tight_stride * hdr->height);
        total = hdr->plane_bytes[0];
    }
    return total;
}

static unsigned char *VIMVidDrainDecodedEx(struct VIMVidDecSession *d, int gpu_only,
                                           struct VIMVideoHostState *st, uint32_t *out_count,
                                           uint32_t *out_bytes, OSStatus *out_err)
{
    pthread_mutex_lock(&d->out_lock);
    struct VIMVidDecodedNode *list = d->head;
    uint32_t cnt = d->out_count;
    OSStatus err = d->last_error;
    d->head = d->tail = NULL;
    d->out_count = 0;
    d->last_error = noErr;
    pthread_mutex_unlock(&d->out_lock);

    *out_err = err;
    *out_count = 0;
    *out_bytes = 0;
    if (!list || cnt == 0) return NULL;

    /* Zero-copy direct-to-guest-CVPixelBuffer fast path: when exactly 1 decoded
     * frame is ready and the hypercall caller supplied a matching locked guest
     * CVPixelBuffer target, DMA planes straight from host CVPixelBuffer into
     * guest RAM and return only the 88-byte frame header (zero intermediate
     * 25 MB host/guest malloc + zero extra memcpy). */
    if (st && st->direct_copy_pb && !gpu_only && cnt == 1 && list->pb && !list->next) {
        struct VIMVideoDecodedFrameHdr hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.pts_value = list->pts.value; hdr.pts_timescale = list->pts.timescale; hdr.pts_flags = list->pts.flags;
        hdr.dur_value = list->dur.value; hdr.dur_timescale = list->dur.timescale; hdr.dur_flags = list->dur.flags;
        CVPixelBufferLockBaseAddress(list->pb, kCVPixelBufferLock_ReadOnly);
        VIMVidCalcPixelBufferBytes(list->pb, &hdr);
        int ok = st->direct_copy_pb(st->direct_copy_ctx, list->pb, &hdr);
        CVPixelBufferUnlockBaseAddress(list->pb, kCVPixelBufferLock_ReadOnly);
        if (ok) {
            hdr.frame_flags |= VIM_VID_FRAME_FLAG_DIRECT_PB;
            unsigned char *buf = (unsigned char *)malloc(sizeof(hdr));
            if (buf) {
                memcpy(buf, &hdr, sizeof(hdr));
                VIMVidFreeDecodedList(list);
                *out_count = 1;
                *out_bytes = (uint32_t)sizeof(hdr);
                return buf;
            }
        }
    }

    size_t total = 0;
    uint32_t packed_cnt = 0;
    for (struct VIMVidDecodedNode *n = list; n; n = n->next) {
        if (!n->pb) continue;
        int frame_gpu_only = 0;
#ifndef VIM_VIDEO_HOST_STANDALONE
        if (gpu_only && CVPixelBufferGetIOSurface(n->pb) != NULL) frame_gpu_only = 1;
#else
        (void)gpu_only;
#endif
        size_t px = 0;
        if (!frame_gpu_only) {
            struct VIMVideoDecodedFrameHdr tmp;
            memset(&tmp, 0, sizeof(tmp));
            CVPixelBufferLockBaseAddress(n->pb, kCVPixelBufferLock_ReadOnly);
            px = VIMVidCalcPixelBufferBytes(n->pb, &tmp);
            CVPixelBufferUnlockBaseAddress(n->pb, kCVPixelBufferLock_ReadOnly);
        }
        if (total + sizeof(struct VIMVideoDecodedFrameHdr) + px > VIM_VIDEO_MAX_PAYLOAD) break;
        total += sizeof(struct VIMVideoDecodedFrameHdr) + px;
        packed_cnt++;
    }
    if (packed_cnt == 0) {
        VIMVidFreeDecodedList(list);
        return NULL;
    }

    unsigned char *buf = (unsigned char *)malloc(total);
    if (!buf) {
        VIMVidFreeDecodedList(list);
        *out_err = memFullErr;
        return NULL;
    }

    size_t pos = 0;
    uint32_t emitted = 0;
    for (struct VIMVidDecodedNode *n = list; n && emitted < packed_cnt; n = n->next) {
        if (!n->pb) continue;
        struct VIMVideoDecodedFrameHdr hdr;
        memset(&hdr, 0, sizeof(hdr));
        uint64_t surf_token = 0;
        int frame_gpu_only = 0;
#ifndef VIM_VIDEO_HOST_STANDALONE
        IOSurfaceRef iosurf = CVPixelBufferGetIOSurface(n->pb);
        if (iosurf) {
            surf_token = VIMVideoHostRegisterIOSurface(iosurf);
            if (gpu_only && surf_token != 0) frame_gpu_only = 1;
        }
#endif
        hdr.pts_value = n->pts.value; hdr.pts_timescale = n->pts.timescale; hdr.pts_flags = n->pts.flags;
        hdr.dur_value = n->dur.value; hdr.dur_timescale = n->dur.timescale; hdr.dur_flags = n->dur.flags;
        hdr.host_surface_token = surf_token;

        if (frame_gpu_only) {
            hdr.width = (uint32_t)CVPixelBufferGetWidth(n->pb);
            hdr.height = (uint32_t)CVPixelBufferGetHeight(n->pb);
            hdr.pixel_format = (uint32_t)CVPixelBufferGetPixelFormatType(n->pb);
            hdr.plane_count = CVPixelBufferIsPlanar(n->pb) ? (uint32_t)CVPixelBufferGetPlaneCount(n->pb) : 1u;
            if (hdr.plane_count > 2) hdr.plane_count = 2;
            hdr.frame_flags = VIM_VID_FRAME_FLAG_GPU_ONLY;
            memcpy(buf + pos, &hdr, sizeof(hdr));
            pos += sizeof(hdr);
        } else {
            CVPixelBufferLockBaseAddress(n->pb, kCVPixelBufferLock_ReadOnly);
            VIMVidCalcPixelBufferBytes(n->pb, &hdr);
            memcpy(buf + pos, &hdr, sizeof(hdr));
            pos += sizeof(hdr);
            if (CVPixelBufferIsPlanar(n->pb)) {
                for (uint32_t p = 0; p < hdr.plane_count; ++p) {
                    const unsigned char *src = (const unsigned char *)CVPixelBufferGetBaseAddressOfPlane(n->pb, p);
                    size_t sbpr = CVPixelBufferGetBytesPerRowOfPlane(n->pb, p);
                    size_t dst_stride = hdr.plane_stride[p];
                    if (sbpr == dst_stride) {
                        memcpy(buf + pos, src, dst_stride * hdr.plane_height[p]);
                    } else {
                        for (uint32_t y = 0; y < hdr.plane_height[p]; ++y) {
                            memcpy(buf + pos + y * dst_stride, src + y * sbpr, dst_stride);
                        }
                    }
                    pos += hdr.plane_bytes[p];
                }
            } else {
                const unsigned char *src = (const unsigned char *)CVPixelBufferGetBaseAddress(n->pb);
                size_t sbpr = CVPixelBufferGetBytesPerRow(n->pb);
                size_t dst_stride = hdr.plane_stride[0];
                for (uint32_t y = 0; y < hdr.height; ++y) {
                    memcpy(buf + pos + y * dst_stride, src + y * sbpr, dst_stride);
                }
                pos += hdr.plane_bytes[0];
            }
            CVPixelBufferUnlockBaseAddress(n->pb, kCVPixelBufferLock_ReadOnly);
        }
        emitted++;
    }
    VIMVidFreeDecodedList(list);
    *out_count = emitted;
    *out_bytes = (uint32_t)pos;
    return buf;
}

static void VIMVidEncodeCallback(void *outputCallbackRefCon,
                                 void *sourceFrameRefCon,
                                 OSStatus status,
                                 VTEncodeInfoFlags infoFlags,
                                 CMSampleBufferRef sampleBuffer)
{
    (void)sourceFrameRefCon;
    (void)infoFlags;
    struct VIMVidEncSession *e = (struct VIMVidEncSession *)outputCallbackRefCon;
    if (!e || status != noErr || !sampleBuffer) return;
    if (!CMSampleBufferDataIsReady(sampleBuffer)) return;

    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sampleBuffer);
    if (!bb) return;
    size_t blen = CMBlockBufferGetDataLength(bb);
    if (blen == 0 || blen > VIM_VIDEO_MAX_PAYLOAD) return;

    struct VIMVidEncodedNode *node = (struct VIMVidEncodedNode *)calloc(1, sizeof(*node));
    if (!node) return;
    node->bitstream = (unsigned char *)malloc(blen);
    if (!node->bitstream) { free(node); return; }
    if (CMBlockBufferCopyDataBytes(bb, 0, blen, node->bitstream) != kCMBlockBufferNoErr) {
        free(node->bitstream); free(node); return;
    }
    node->hdr.bitstream_bytes = (uint32_t)blen;
    node->hdr.width = e->width;
    node->hdr.height = e->height;

    int is_key = 1;
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (atts && CFArrayGetCount(atts) > 0) {
        CFDictionaryRef d0 = (CFDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
        if (d0) {
            CFBooleanRef not_sync = (CFBooleanRef)CFDictionaryGetValue(d0, kCMSampleAttachmentKey_NotSync);
            if (not_sync && CFBooleanGetValue(not_sync)) is_key = 0;
        }
    }
    node->hdr.is_keyframe = (uint32_t)is_key;

    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
    CMTime dts = CMSampleBufferGetDecodeTimeStamp(sampleBuffer);
    CMTime dur = CMSampleBufferGetDuration(sampleBuffer);
    node->hdr.pts_value = pts.value; node->hdr.pts_timescale = pts.timescale; node->hdr.pts_flags = pts.flags;
    node->hdr.dts_value = dts.value; node->hdr.dts_timescale = dts.timescale; node->hdr.dts_flags = dts.flags;
    node->hdr.dur_value = dur.value; node->hdr.dur_timescale = dur.timescale; node->hdr.dur_flags = dur.flags;

    /* Extract avcC / hvcC parameter-set atom on first emitted frame or keyframe */
    if ((e->codec_type == kCMVideoCodecType_H264 || e->codec_type == kCMVideoCodecType_HEVC) &&
        (!e->sent_ext || is_key)) {
        CMFormatDescriptionRef fdesc = CMSampleBufferGetFormatDescription(sampleBuffer);
        if (fdesc) {
            CFDictionaryRef exts = (CFDictionaryRef)CMFormatDescriptionGetExtension(
                fdesc, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
            if (exts && CFGetTypeID(exts) == CFDictionaryGetTypeID()) {
                CFStringRef atom_key = (e->codec_type == kCMVideoCodecType_HEVC) ? CFSTR("hvcC") : CFSTR("avcC");
                CFDataRef atom = (CFDataRef)CFDictionaryGetValue(exts, atom_key);
                if (atom && CFGetTypeID(atom) == CFDataGetTypeID() && CFDataGetLength(atom) > 0) {
                    size_t elen = (size_t)CFDataGetLength(atom);
                    node->ext = (unsigned char *)malloc(elen);
                    if (node->ext) {
                        memcpy(node->ext, CFDataGetBytePtr(atom), elen);
                        node->hdr.ext_bytes = (uint32_t)elen;
                        node->hdr.ext_atom_tag = (e->codec_type == kCMVideoCodecType_HEVC) ? 'hvcC' : 'avcC';
                        e->sent_ext = 1;
                    }
                }
            }
        }
    }

    pthread_mutex_lock(&e->out_lock);
    if (e->tail) e->tail->next = node; else e->head = node;
    e->tail = node;
    e->out_count++;
    pthread_mutex_unlock(&e->out_lock);
}

static unsigned char *VIMVidDrainEncoded(struct VIMVidEncSession *e, uint32_t *out_count, uint32_t *out_bytes)
{
    pthread_mutex_lock(&e->out_lock);
    struct VIMVidEncodedNode *list = e->head;
    uint32_t cnt = e->out_count;
    e->head = e->tail = NULL;
    e->out_count = 0;
    pthread_mutex_unlock(&e->out_lock);

    *out_count = cnt;
    *out_bytes = 0;
    if (!list || cnt == 0) return NULL;

    size_t total = 0;
    for (struct VIMVidEncodedNode *n = list; n; n = n->next) {
        total += sizeof(struct VIMVideoEncodedFrameHdr) + n->hdr.ext_bytes + n->hdr.bitstream_bytes;
    }
    if (total > VIM_VIDEO_MAX_PAYLOAD) {
        VIMVidFreeEncodedList(list);
        *out_count = 0;
        return NULL;
    }
    unsigned char *buf = (unsigned char *)malloc(total);
    if (!buf) {
        VIMVidFreeEncodedList(list);
        *out_count = 0;
        return NULL;
    }
    size_t pos = 0;
    for (struct VIMVidEncodedNode *n = list; n; n = n->next) {
        memcpy(buf + pos, &n->hdr, sizeof(n->hdr)); pos += sizeof(n->hdr);
        if (n->hdr.ext_bytes && n->ext) { memcpy(buf + pos, n->ext, n->hdr.ext_bytes); pos += n->hdr.ext_bytes; }
        if (n->hdr.bitstream_bytes && n->bitstream) { memcpy(buf + pos, n->bitstream, n->hdr.bitstream_bytes); pos += n->hdr.bitstream_bytes; }
    }
    VIMVidFreeEncodedList(list);
    *out_bytes = (uint32_t)total;
    return buf;
}

static struct VIMVidDecSession *VIMVidFindDec(struct VIMVideoHostState *st, uint64_t id)
{
    if (!id) return NULL;
    for (int i = 0; i < 16; ++i) if (st->decs[i] && st->decs[i]->id == id) return st->decs[i];
    return NULL;
}

static struct VIMVidEncSession *VIMVidFindEnc(struct VIMVideoHostState *st, uint64_t id)
{
    if (!id) return NULL;
    for (int i = 0; i < 16; ++i) if (st->encs[i] && st->encs[i]->id == id) return st->encs[i];
    return NULL;
}

static void VIMVideoHostHandleInMemory(struct VIMVideoHostState *st, const struct VIMVideoReq *req,
                                       const unsigned char *in, struct VIMVideoResp *resp_out,
                                       unsigned char **out_buf_ptr)
{
    struct VIMVideoResp resp;
    memset(&resp, 0, sizeof(resp));
    unsigned char *out_buf = NULL;

    switch (req->op) {
    case VIM_VID_OP_DEC_CREATE: {
        uint32_t codec = (uint32_t)req->args[0];
        uint32_t w = (uint32_t)req->args[1];
        uint32_t h = (uint32_t)req->args[2];
        uint32_t ext_tag = (uint32_t)req->args[3];
        uint32_t pixfmt = (uint32_t)req->args[4];
        if (!pixfmt) pixfmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        if (!w || !h || w > 8192 || h > 8192) { resp.status = paramErr; break; }

        int slot = -1;
        for (int i = 0; i < 16; ++i) if (!st->decs[i]) { slot = i; break; }
        if (slot < 0) { resp.status = memFullErr; break; }

        CFMutableDictionaryRef exts = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (req->payload_bytes > 0 && in && ext_tag != 0) {
            CFMutableDictionaryRef atoms = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            char tag_str[5] = {
                (char)((ext_tag >> 24) & 0xff), (char)((ext_tag >> 16) & 0xff),
                (char)((ext_tag >> 8) & 0xff), (char)(ext_tag & 0xff), 0
            };
            CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, tag_str, kCFStringEncodingASCII);
            CFDataRef d = CFDataCreate(kCFAllocatorDefault, in, (CFIndex)req->payload_bytes);
            if (k && d) CFDictionarySetValue(atoms, k, d);
            if (k) CFRelease(k);
            if (d) CFRelease(d);
            CFDictionarySetValue(exts, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
            CFRelease(atoms);
        }

        CMVideoFormatDescriptionRef fmt = NULL;
        OSStatus os = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, (int32_t)w, (int32_t)h, exts, &fmt);
        CFRelease(exts);
        if (os != noErr || !fmt) { resp.status = os ? os : paramErr; break; }

        CFMutableDictionaryRef spec = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(spec, kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder, kCFBooleanTrue);

        CFMutableDictionaryRef dst_attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int32_t pf_val = (int32_t)pixfmt;
        CFNumberRef pf_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pf_val);
        CFDictionarySetValue(dst_attrs, kCVPixelBufferPixelFormatTypeKey, pf_num);
        CFRelease(pf_num);
#ifndef VIM_VIDEO_HOST_STANDALONE
        CFMutableDictionaryRef iosurf_props = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (iosurf_props) {
            CFDictionarySetValue(dst_attrs, kCVPixelBufferIOSurfacePropertiesKey, iosurf_props);
            CFRelease(iosurf_props);
        }
        CFDictionarySetValue(dst_attrs, kCVPixelBufferOpenGLCompatibilityKey, kCFBooleanTrue);
#endif

        struct VIMVidDecSession *dec = (struct VIMVidDecSession *)calloc(1, sizeof(*dec));
        if (!dec) { CFRelease(fmt); CFRelease(spec); CFRelease(dst_attrs); resp.status = memFullErr; break; }
        pthread_mutex_init(&dec->out_lock, NULL);
        dec->id = st->next_id++;
        dec->fmt = fmt;
        dec->codec_type = codec;
        dec->width = w;
        dec->height = h;
        dec->pixfmt = pixfmt;

        VTDecompressionOutputCallbackRecord cb = { VIMVidDecodeCallback, dec };
        os = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt, spec, dst_attrs, &cb, &dec->vt);
        CFRelease(spec);
        CFRelease(dst_attrs);
        if (os != noErr || !dec->vt) {
            VIMVidDestroyDec(dec);
            resp.status = os ? os : kVTVideoDecoderMalfunctionErr;
            break;
        }
        CFBooleanRef using_hw = kCFBooleanFalse;
        VTSessionCopyProperty(dec->vt, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                              kCFAllocatorDefault, &using_hw);
        int hw_flag = (using_hw && CFGetTypeID(using_hw) == CFBooleanGetTypeID() && CFBooleanGetValue(using_hw)) ? 1 : 0;
        if (using_hw) CFRelease(using_hw);

        st->decs[slot] = dec;
        resp.status = noErr;
        resp.results[0] = dec->id;
        resp.results[1] = (uint64_t)hw_flag;
        break;
    }

    case VIM_VID_OP_DEC_DECODE: {
        struct VIMVidDecSession *dec = VIMVidFindDec(st, req->args[0]);
        if (!dec || !dec->vt) { resp.status = kVTInvalidSessionErr; break; }
        if (req->payload_bytes == 0 || !in) { resp.status = paramErr; break; }

        CMBlockBufferRef bb = NULL;
        OSStatus os = CMBlockBufferCreateWithMemoryBlock(
            kCFAllocatorDefault, NULL, req->payload_bytes, kCFAllocatorDefault, NULL,
            0, req->payload_bytes, 0, &bb);
        if (os != noErr || !bb) { resp.status = os ? os : memFullErr; break; }
        os = CMBlockBufferReplaceDataBytes(in, bb, 0, req->payload_bytes);
        if (os != noErr) { CFRelease(bb); resp.status = os; break; }

        CMSampleTimingInfo timing;
        memset(&timing, 0, sizeof(timing));
        timing.presentationTimeStamp = CMTimeMake((int64_t)req->args[1], (int32_t)req->args[2]);
        timing.presentationTimeStamp.flags = (CMTimeFlags)req->args[3];
        timing.duration = CMTimeMake((int64_t)req->args[4], (int32_t)req->args[5]);
        timing.duration.flags = (CMTimeFlags)req->args[6];
        timing.decodeTimeStamp = kCMTimeInvalid;
        size_t sample_sz = req->payload_bytes;

        CMSampleBufferRef sbuf = NULL;
        os = CMSampleBufferCreate(kCFAllocatorDefault, bb, true, NULL, NULL, dec->fmt,
                                  1, 1, &timing, 1, &sample_sz, &sbuf);
        CFRelease(bb);
        if (os != noErr || !sbuf) { resp.status = os ? os : paramErr; break; }

        VTDecodeFrameFlags dflags = 0;
        if (req->flags & VIM_VID_DEC_FLAG_ASYNC) {
            dflags |= kVTDecodeFrame_EnableAsynchronousDecompression;
        }
        if (req->flags & VIM_VID_DEC_FLAG_DONT_EMIT) {
            dflags |= kVTDecodeFrame_DoNotOutputFrame;
        }
        VTDecodeInfoFlags info_out = 0;
        os = VTDecompressionSessionDecodeFrame(dec->vt, sbuf, dflags, NULL, &info_out);
        CFRelease(sbuf);
        if (os == noErr && !(req->flags & VIM_VID_DEC_FLAG_ASYNC)) {
            VTDecompressionSessionWaitForAsynchronousFrames(dec->vt);
        }

        uint32_t cnt = 0, bytes = 0;
        OSStatus cb_err = noErr;
        int gpu_only = (req->flags & VIM_VID_DEC_FLAG_GPU_SURFACE) ? 1 : 0;
        out_buf = VIMVidDrainDecodedEx(dec, gpu_only, st, &cnt, &bytes, &cb_err);
        if (os != noErr) { free(out_buf); out_buf = NULL; resp.status = os; break; }
        if (cb_err != noErr && cnt == 0) { free(out_buf); out_buf = NULL; resp.status = cb_err; break; }

        resp.status = noErr;
        resp.results[0] = cnt;
        resp.payload_bytes = bytes;
        break;
    }

    case VIM_VID_OP_DEC_FLUSH: {
        struct VIMVidDecSession *dec = VIMVidFindDec(st, req->args[0]);
        if (!dec || !dec->vt) { resp.status = kVTInvalidSessionErr; break; }
        OSStatus os = VTDecompressionSessionWaitForAsynchronousFrames(dec->vt);
        uint32_t cnt = 0, bytes = 0;
        OSStatus cb_err = noErr;
        int gpu_only = (req->flags & VIM_VID_DEC_FLAG_GPU_SURFACE) ? 1 : 0;
        out_buf = VIMVidDrainDecodedEx(dec, gpu_only, st, &cnt, &bytes, &cb_err);
        if (req->args[1] == 0) {
            /* Caller requested discard-only flush (e.g. VDA flush without EmitFrames) */
            free(out_buf); out_buf = NULL; cnt = 0; bytes = 0;
        }
        resp.status = (os != noErr) ? os : cb_err;
        resp.results[0] = cnt;
        resp.payload_bytes = bytes;
        break;
    }

    case VIM_VID_OP_DEC_DESTROY: {
        for (int i = 0; i < 16; ++i) {
            if (st->decs[i] && st->decs[i]->id == req->args[0]) {
                VIMVidDestroyDec(st->decs[i]);
                st->decs[i] = NULL;
                break;
            }
        }
        resp.status = noErr;
        break;
    }

    case VIM_VID_OP_SURFACE_RELEASE: {
#ifndef VIM_VIDEO_HOST_STANDALONE
        VIMVideoHostReleaseIOSurface(req->args[0]);
#endif
        resp.status = noErr;
        break;
    }

    case VIM_VID_OP_ENC_CREATE: {
        uint32_t codec = (uint32_t)req->args[0];
        uint32_t w = (uint32_t)req->args[1];
        uint32_t h = (uint32_t)req->args[2];
        uint32_t pixfmt = (uint32_t)req->args[3];
        if (!pixfmt) pixfmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        if (!w || !h || w > 8192 || h > 8192) { resp.status = paramErr; break; }

        int slot = -1;
        for (int i = 0; i < 16; ++i) if (!st->encs[i]) { slot = i; break; }
        if (slot < 0) { resp.status = memFullErr; break; }

        struct VIMVidEncSession *enc = (struct VIMVidEncSession *)calloc(1, sizeof(*enc));
        if (!enc) { resp.status = memFullErr; break; }
        pthread_mutex_init(&enc->out_lock, NULL);
        enc->id = st->next_id++;
        enc->codec_type = codec;
        enc->width = w;
        enc->height = h;
        enc->pixfmt = pixfmt;
        enc->allow_reordering = 0;

        CFMutableDictionaryRef spec = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(spec, kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder, kCFBooleanTrue);

        OSStatus os = VTCompressionSessionCreate(
            kCFAllocatorDefault, (int32_t)w, (int32_t)h, codec, spec, NULL, NULL,
            VIMVidEncodeCallback, enc, &enc->vt);
        CFRelease(spec);
        if (os != noErr || !enc->vt) {
            VIMVidDestroyEnc(enc);
            resp.status = os ? os : kVTCouldNotFindVideoEncoderErr;
            break;
        }
        VTSessionSetProperty(enc->vt, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
        VTSessionSetProperty(enc->vt, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);

        CFBooleanRef using_hw = kCFBooleanFalse;
        VTSessionCopyProperty(enc->vt, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                              kCFAllocatorDefault, &using_hw);
        int hw_flag = (using_hw && CFGetTypeID(using_hw) == CFBooleanGetTypeID() && CFBooleanGetValue(using_hw)) ? 1 : 0;
        if (using_hw) CFRelease(using_hw);

        st->encs[slot] = enc;
        resp.status = noErr;
        resp.results[0] = enc->id;
        resp.results[1] = (uint64_t)hw_flag;
        break;
    }

    case VIM_VID_OP_ENC_SET_PROP: {
        struct VIMVidEncSession *enc = VIMVidFindEnc(st, req->args[0]);
        if (!enc || !enc->vt) { resp.status = kVTInvalidSessionErr; break; }
        uint32_t prop = (uint32_t)req->args[1];
        uint64_t val = req->args[2];
        OSStatus os = noErr;
        switch (prop) {
        case VIM_VID_PROP_BITRATE: {
            int32_t br = (int32_t)val;
            CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &br);
            os = VTSessionSetProperty(enc->vt, kVTCompressionPropertyKey_AverageBitRate, n);
            CFRelease(n);
            break;
        }
        case VIM_VID_PROP_QUALITY: {
            float q = 0.5f;
            uint32_t bits = (uint32_t)val;
            memcpy(&q, &bits, 4);
            CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &q);
            os = VTSessionSetProperty(enc->vt, kVTCompressionPropertyKey_Quality, n);
            CFRelease(n);
            break;
        }
        case VIM_VID_PROP_REALTIME:
            os = VTSessionSetProperty(enc->vt, kVTCompressionPropertyKey_RealTime, val ? kCFBooleanTrue : kCFBooleanFalse);
            break;
        case VIM_VID_PROP_MAX_KEYFRAME: {
            int32_t ki = (int32_t)val;
            CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ki);
            os = VTSessionSetProperty(enc->vt, kVTCompressionPropertyKey_MaxKeyFrameInterval, n);
            CFRelease(n);
            break;
        }
        case VIM_VID_PROP_REORDERING:
            enc->allow_reordering = val ? 1 : 0;
            os = VTSessionSetProperty(enc->vt, kVTCompressionPropertyKey_AllowFrameReordering, val ? kCFBooleanTrue : kCFBooleanFalse);
            break;
        case VIM_VID_PROP_FPS: {
            float fps = 30.0f;
            uint32_t bits = (uint32_t)val;
            memcpy(&fps, &bits, 4);
            CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &fps);
            os = VTSessionSetProperty(enc->vt, kVTCompressionPropertyKey_ExpectedFrameRate, n);
            CFRelease(n);
            break;
        }
        case VIM_VID_PROP_PROFILE: {
            CFStringRef prof = NULL;
            if (val == 1) prof = kVTProfileLevel_H264_Baseline_AutoLevel;
            else if (val == 2) prof = kVTProfileLevel_H264_Main_AutoLevel;
            else if (val == 3) prof = kVTProfileLevel_H264_High_AutoLevel;
            else if (val == 10) prof = kVTProfileLevel_HEVC_Main_AutoLevel;
            else if (val == 11) prof = kVTProfileLevel_HEVC_Main10_AutoLevel;
            if (prof) os = VTSessionSetProperty(enc->vt, kVTCompressionPropertyKey_ProfileLevel, prof);
            break;
        }
        default:
            break;
        }
        resp.status = os;
        break;
    }

    case VIM_VID_OP_ENC_ENCODE: {
        struct VIMVidEncSession *enc = VIMVidFindEnc(st, req->args[0]);
        if (!enc || !enc->vt) { resp.status = kVTInvalidSessionErr; break; }
        if (req->payload_bytes < sizeof(struct VIMVideoDecodedFrameHdr) || !in) { resp.status = paramErr; break; }

        struct VIMVideoDecodedFrameHdr hdr;
        memcpy(&hdr, in, sizeof(hdr));
        size_t px_off = sizeof(hdr);
        uint32_t force_kf = (uint32_t)req->args[1];

        CVPixelBufferRef pb = NULL;
        OSStatus os = CVPixelBufferCreate(kCFAllocatorDefault, hdr.width, hdr.height, hdr.pixel_format, NULL, &pb);
        if (os != noErr || !pb) { resp.status = os ? os : memFullErr; break; }

        CVPixelBufferLockBaseAddress(pb, 0);
        if (CVPixelBufferIsPlanar(pb)) {
            size_t pc = CVPixelBufferGetPlaneCount(pb);
            if (pc > hdr.plane_count) pc = hdr.plane_count;
            for (size_t p = 0; p < pc; ++p) {
                unsigned char *dst = (unsigned char *)CVPixelBufferGetBaseAddressOfPlane(pb, p);
                size_t dbpr = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
                size_t sstride = hdr.plane_stride[p];
                size_t ph = hdr.plane_height[p];
                size_t copy_w = sstride < dbpr ? sstride : dbpr;
                if (px_off + sstride * ph <= req->payload_bytes) {
                    for (size_t y = 0; y < ph; ++y) {
                        memcpy(dst + y * dbpr, in + px_off + y * sstride, copy_w);
                    }
                }
                px_off += hdr.plane_bytes[p];
            }
        } else {
            unsigned char *dst = (unsigned char *)CVPixelBufferGetBaseAddress(pb);
            size_t dbpr = CVPixelBufferGetBytesPerRow(pb);
            size_t sstride = hdr.plane_stride[0];
            size_t copy_w = sstride < dbpr ? sstride : dbpr;
            if (px_off + sstride * hdr.height <= req->payload_bytes) {
                for (uint32_t y = 0; y < hdr.height; ++y) {
                    memcpy(dst + y * dbpr, in + px_off + y * sstride, copy_w);
                }
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);

        CMTime pts = CMTimeMake(hdr.pts_value, hdr.pts_timescale);
        pts.flags = hdr.pts_flags;
        CMTime dur = CMTimeMake(hdr.dur_value, hdr.dur_timescale);
        dur.flags = hdr.dur_flags;

        CFMutableDictionaryRef fprops = NULL;
        if (force_kf) {
            fprops = CFDictionaryCreateMutable(kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(fprops, kVTEncodeFrameOptionKey_ForceKeyFrame, kCFBooleanTrue);
        }

        VTEncodeInfoFlags info_out = 0;
        os = VTCompressionSessionEncodeFrame(enc->vt, pb, pts, dur, fprops, NULL, &info_out);
        if (fprops) CFRelease(fprops);
        CVPixelBufferRelease(pb);

        /* Flush immediately only when frame reordering is off so B-frame encoding pipelines cleanly */
        if (os == noErr && !enc->allow_reordering) {
            VTCompressionSessionCompleteFrames(enc->vt, pts);
        }

        uint32_t cnt = 0, bytes = 0;
        out_buf = VIMVidDrainEncoded(enc, &cnt, &bytes);
        resp.status = os;
        resp.results[0] = cnt;
        resp.payload_bytes = bytes;
        break;
    }

    case VIM_VID_OP_ENC_COMPLETE: {
        struct VIMVidEncSession *enc = VIMVidFindEnc(st, req->args[0]);
        if (!enc || !enc->vt) { resp.status = kVTInvalidSessionErr; break; }
        CMTime until = kCMTimeInvalid;
        if (req->args[1]) {
            until = CMTimeMake((int64_t)req->args[2], (int32_t)req->args[3]);
            until.flags = (CMTimeFlags)req->args[4];
        }
        OSStatus os = VTCompressionSessionCompleteFrames(enc->vt, until);
        uint32_t cnt = 0, bytes = 0;
        out_buf = VIMVidDrainEncoded(enc, &cnt, &bytes);
        resp.status = os;
        resp.results[0] = cnt;
        resp.payload_bytes = bytes;
        break;
    }

    case VIM_VID_OP_ENC_DESTROY: {
        for (int i = 0; i < 16; ++i) {
            if (st->encs[i] && st->encs[i]->id == req->args[0]) {
                VIMVidDestroyEnc(st->encs[i]);
                st->encs[i] = NULL;
                break;
            }
        }
        resp.status = noErr;
        break;
    }

    default:
        resp.status = paramErr;
        break;
    }

    *resp_out = resp;
    *out_buf_ptr = out_buf;
}

static void VIMVideoHostBuildHelloResp(const struct VIMVideoHelloHeader *hello, struct VIMVideoResp *hresp)
{
    memset(hresp, 0, sizeof(*hresp));
    uint64_t caps = VIMVideoProbeHostCaps();
    hresp->status = (hello->args[0] == VIM_VIDEO_WIRE_MAGIC && hello->args[1] == VIM_VIDEO_WIRE_VERSION)
                    ? noErr : paramErr;
    hresp->results[0] = VIM_VIDEO_WIRE_MAGIC;
    hresp->results[1] = VIM_VIDEO_WIRE_VERSION;
    hresp->results[2] = (caps & VIM_VID_CAP_H264_DEC) ? 1 : 0;
    hresp->results[3] = (caps & VIM_VID_CAP_HEVC_DEC) ? 1 : 0;
    hresp->results[4] = caps;
}

#ifndef VIM_VIDEO_HOST_STANDALONE
static int VIMVidSendResp(int fd, const struct VIMVideoResp *resp, const void *payload)
{
    if (DGTransfer(fd, (void *)resp, sizeof(*resp), 1)) return -1;
    if (resp->payload_bytes && payload) {
        if (DGTransfer(fd, (void *)payload, resp->payload_bytes, 1)) return -1;
    }
    return 0;
}

static int VIMVideoHostInit(struct VIMVideoHostState *st, int fd, const struct DGMessage *hello)
{
    memset(st, 0, sizeof(*st));
    st->next_id = 1;
    struct VIMVideoHelloHeader vh;
    memcpy(&vh, hello, sizeof(vh));
    struct VIMVideoResp hresp;
    VIMVideoHostBuildHelloResp(&vh, &hresp);
    if (VIMVidSendResp(fd, &hresp, NULL) || hresp.status != noErr) {
        VIMVideoHostCleanup(st);
        return -1;
    }
    return 0;
}

static void VIMVideoHostHandle(struct VIMVideoHostState *st, int fd, const struct VIMVideoReq *req,
                               const unsigned char *in)
{
    struct VIMVideoResp resp;
    unsigned char *out_buf = NULL;
    VIMVideoHostHandleInMemory(st, req, in, &resp, &out_buf);
    VIMVidSendResp(fd, &resp, out_buf);
    free(out_buf);
}

static void VIMVideoHostServe(int fd, const struct DGMessage *hello)
{
    struct VIMVideoHostState st;
    if (VIMVideoHostInit(&st, fd, hello) != 0) return;
    for (;;) {
        struct VIMVideoReq req;
        if (DGTransfer(fd, &req, sizeof(req), 0)) break;
        if (req.payload_bytes > VIM_VIDEO_MAX_PAYLOAD) break;
        unsigned char *in_buf = NULL;
        if (req.payload_bytes > 0) {
            in_buf = (unsigned char *)malloc(req.payload_bytes);
            if (!in_buf) break;
            if (DGTransfer(fd, in_buf, req.payload_bytes, 0)) { free(in_buf); break; }
        }
        VIMVideoHostHandle(&st, fd, &req, in_buf);
        free(in_buf);
    }
    VIMVideoHostCleanup(&st);
}
#endif
