/* Guest VideoToolbox Hardware Codec Plug-In (/Library/Video/Plug-Ins/VIMHardwareVideo.bundle).
 * Registers hardware-accelerated H.264 (avc1), HEVC (hvc1, 8-bit & 10-bit), ProRes
 * (apcn/apcs/apco/apch/ap4h), VP9 (vp09), and AV1 (av01) decoders and encoders
 * backed by the host Mac's VideoToolbox Media Engine over:
 *   - PassthroughOpenGLTransport / VMsvga2Accel type-2 streams (10.8–10.13)
 *   - /var/run/vim-video.sock -> virtio-serial org.vim.video (10.14–26)
 */

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#include "passthrough-video-client.h"

#define VIM_VID_EXPORT __attribute__((visibility("default")))
#ifndef kCMVideoCodecType_HEVC
#define kCMVideoCodecType_HEVC ((CMVideoCodecType)'hvc1')
#endif

/* =========================================================================
 * CoreMedia / VideoToolbox Plug-In SPI (resolved via dlsym from host frameworks)
 * ========================================================================= */
typedef CFTypeRef CMBaseObjectRef;
typedef CFTypeRef VTVideoDecoderRef;
typedef CFTypeRef VTVideoEncoderRef;
typedef CFTypeRef VTDecoderSessionRef;
typedef CFTypeRef VTEncoderSessionRef;
typedef CFTypeRef VTTileDecoderSessionRef;

#pragma pack(push, 4)
struct VIMCMBaseVTable {
    uint32_t version;
    size_t derivedStorageSize;
    void *reserved0;
    void (*invalidate)(CMBaseObjectRef obj);
    void (*finalize)(CMBaseObjectRef obj);
    CFStringRef (*copyDebugDescription)(CMBaseObjectRef obj);
    OSStatus (*copyProperty)(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef alloc, void *valOut);
    OSStatus (*setProperty)(CMBaseObjectRef obj, CFStringRef key, CFTypeRef val);
    void *reserved1[4];
};

struct VIMVTDecoderVTable {
    uint32_t version;
    OSStatus (*startSession)(VTVideoDecoderRef dec, VTDecoderSessionRef sess, CMFormatDescriptionRef fmt);
    OSStatus (*decodeFrame)(VTVideoDecoderRef dec, void *sourceFrame, CMSampleBufferRef sbuf,
                            VTDecodeFrameFlags flags, VTDecodeInfoFlags *infoFlagsOut);
    OSStatus (*copySupportedPropertyDictionary)(VTVideoDecoderRef dec, CFDictionaryRef *outDict);
    void *reserved0;
    void *reserved1;
    Boolean (*canAcceptFormatDescription)(VTVideoDecoderRef dec, CMFormatDescriptionRef fmt);
    void *reserved2;
    /* Version 3 (10.13 and later): the tile session HEIF images decode
     * through. VTTileDecompressionSessionCreate tries each decoder's
     * startTileSession and moves to the next decoder when it is missing. */
    OSStatus (*startTileSession)(VTVideoDecoderRef dec, VTTileDecoderSessionRef sess, CMFormatDescriptionRef fmt);
    OSStatus (*decodeTile)(VTVideoDecoderRef dec, uint64_t tileID, CMSampleBufferRef sbuf, uint64_t origin,
                           uint64_t extent, CVPixelBufferRef destination, uint64_t reserved,
                           VTDecodeFrameFlags flags, VTDecodeInfoFlags *infoFlagsOut);
    void *reserved3;
};

struct VIMVTEncoderVTable {
    uint32_t version;
    OSStatus (*startSession)(VTVideoEncoderRef enc, VTEncoderSessionRef sess,
                             uint64_t packedDims, CFDictionaryRef spec);
    OSStatus (*encodeFrame)(VTVideoEncoderRef enc, void *sourceFrame, CVPixelBufferRef pb,
                            CMTime pts, CMTime duration, CFDictionaryRef frameProps,
                            VTEncodeInfoFlags *infoFlagsOut);
    OSStatus (*completeFrames)(VTVideoEncoderRef enc, CMTime completeUntilPTS);
    OSStatus (*copySupportedPropertyDictionary)(VTVideoEncoderRef enc, CFDictionaryRef *outDict);
    void *reserved[12];
};
#pragma pack(pop)

struct VIMCMBaseClass {
    uintptr_t version;
    const struct VIMCMBaseVTable *baseVTable;
    const void *derivedVTable;
};

struct VIMVTSPI {
    OSStatus (*CMDerivedObjectCreate)(CFAllocatorRef, const struct VIMCMBaseClass *, uintptr_t, CFTypeRef *);
    void *(*CMBaseObjectGetDerivedStorage)(CMBaseObjectRef);
    uintptr_t (*VTVideoDecoderGetClassID)(void);
    CMBaseObjectRef (*VTVideoDecoderGetCMBaseObject)(VTVideoDecoderRef);
    OSStatus (*VTDecoderSessionSetPixelBufferAttributes)(VTDecoderSessionRef, CFDictionaryRef);
    CVPixelBufferPoolRef (*VTDecoderSessionGetPixelBufferPool)(VTDecoderSessionRef);
    OSStatus (*VTDecoderSessionEmitDecodedFrame)(VTDecoderSessionRef, void *, OSStatus, VTDecodeInfoFlags, CVImageBufferRef);
    OSStatus (*VTTileDecoderSessionEmitDecodedTile)(VTTileDecoderSessionRef, uint64_t, OSStatus, VTDecodeInfoFlags,
                                                    CVPixelBufferRef);

    uintptr_t (*VTVideoEncoderGetClassID)(void);
    CMBaseObjectRef (*VTVideoEncoderGetCMBaseObject)(VTVideoEncoderRef);
    OSStatus (*VTEncoderSessionSetPixelBufferAttributes)(VTEncoderSessionRef, CFDictionaryRef);
    OSStatus (*VTEncoderSessionCreateVideoFormatDescription)(VTEncoderSessionRef, CMVideoCodecType, int32_t, int32_t,
                                                             CFDictionaryRef, CMFormatDescriptionRef *);
    OSStatus (*VTEncoderSessionEnqueuePresentationTimeStamp)(VTEncoderSessionRef, CMTime);
    OSStatus (*VTEncoderSessionDequeueDecodeTimeStamp)(VTEncoderSessionRef, CMTime *);
    OSStatus (*VTEncoderSessionEmitEncodedFrame)(VTEncoderSessionRef, void *, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);
    int ready;
};

static pthread_once_t vim_vt_spi_once = PTHREAD_ONCE_INIT;
static struct VIMVTSPI vim_vt_spi;

static void VIMVTLoadSPI(void)
{
    void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY | RTLD_LOCAL);
    void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_LOCAL);
    if (!cm || !vt) return;
    vim_vt_spi.CMDerivedObjectCreate = dlsym(cm, "CMDerivedObjectCreate");
    vim_vt_spi.CMBaseObjectGetDerivedStorage = dlsym(cm, "CMBaseObjectGetDerivedStorage");
    vim_vt_spi.VTVideoDecoderGetClassID = dlsym(vt, "VTVideoDecoderGetClassID");
    vim_vt_spi.VTVideoDecoderGetCMBaseObject = dlsym(vt, "VTVideoDecoderGetCMBaseObject");
    vim_vt_spi.VTDecoderSessionSetPixelBufferAttributes = dlsym(vt, "VTDecoderSessionSetPixelBufferAttributes");
    vim_vt_spi.VTDecoderSessionGetPixelBufferPool = dlsym(vt, "VTDecoderSessionGetPixelBufferPool");
    vim_vt_spi.VTDecoderSessionEmitDecodedFrame = dlsym(vt, "VTDecoderSessionEmitDecodedFrame");
    vim_vt_spi.VTTileDecoderSessionEmitDecodedTile = dlsym(vt, "VTTileDecoderSessionEmitDecodedTile");
    vim_vt_spi.VTVideoEncoderGetClassID = dlsym(vt, "VTVideoEncoderGetClassID");
    vim_vt_spi.VTVideoEncoderGetCMBaseObject = dlsym(vt, "VTVideoEncoderGetCMBaseObject");
    vim_vt_spi.VTEncoderSessionSetPixelBufferAttributes = dlsym(vt, "VTEncoderSessionSetPixelBufferAttributes");
    vim_vt_spi.VTEncoderSessionCreateVideoFormatDescription = dlsym(vt, "VTEncoderSessionCreateVideoFormatDescription");
    vim_vt_spi.VTEncoderSessionEnqueuePresentationTimeStamp = dlsym(vt, "VTEncoderSessionEnqueuePresentationTimeStamp");
    vim_vt_spi.VTEncoderSessionDequeueDecodeTimeStamp = dlsym(vt, "VTEncoderSessionDequeueDecodeTimeStamp");
    vim_vt_spi.VTEncoderSessionEmitEncodedFrame = dlsym(vt, "VTEncoderSessionEmitEncodedFrame");

    vim_vt_spi.ready = (vim_vt_spi.CMDerivedObjectCreate && vim_vt_spi.CMBaseObjectGetDerivedStorage &&
                        vim_vt_spi.VTVideoDecoderGetClassID && vim_vt_spi.VTVideoDecoderGetCMBaseObject &&
                        vim_vt_spi.VTDecoderSessionEmitDecodedFrame &&
                        vim_vt_spi.VTVideoEncoderGetClassID && vim_vt_spi.VTVideoEncoderGetCMBaseObject &&
                        vim_vt_spi.VTEncoderSessionEmitEncodedFrame);
}

static int VIMIsProResCodec(CMVideoCodecType c)
{
    return (c == kCMVideoCodecType_AppleProRes422 ||
            c == kCMVideoCodecType_AppleProRes422LT ||
            c == kCMVideoCodecType_AppleProRes422Proxy ||
            c == kCMVideoCodecType_AppleProRes422HQ ||
            c == kCMVideoCodecType_AppleProRes4444);
}

/* =========================================================================
 * Hardware Video Decoder Implementation (H.264 / HEVC / ProRes / VP9 / AV1)
 * ========================================================================= */
#define VIM_DEC_PENDING_MAX 64
struct VIMDecPendingFrame {
    void *sourceFrame;
    int64_t pts_value;
    int32_t pts_timescale;
};

struct VIMDecStorage {
    VTDecoderSessionRef session;
    VTTileDecoderSessionRef tile_session;
    int tile_only; /* registered for HEIF tile sessions only: see VIMVTDecoderHEVCTileCreateInstance */
    CMFormatDescriptionRef fmt;
    CMVideoCodecType codec_type;
    struct VIMVidConn conn;
    uint64_t host_id;
    int32_t width, height;
    uint32_t pixfmt;
    int zero_copy_gpu;
    struct VIMDecPendingFrame pending[VIM_DEC_PENDING_MAX];
    uint32_t pending_count;
    uint32_t seen_surf_ids[16];
    uint32_t seen_surf_next;
};

static void VIMDecPushPending(struct VIMDecStorage *st, void *sourceFrame, CMTime pts)
{
    if (st->pending_count < VIM_DEC_PENDING_MAX) {
        st->pending[st->pending_count].sourceFrame = sourceFrame;
        st->pending[st->pending_count].pts_value = pts.value;
        st->pending[st->pending_count].pts_timescale = pts.timescale;
        st->pending_count++;
    }
}

static void *VIMDecPopPendingForPTS(struct VIMDecStorage *st, int64_t pts_val, int32_t pts_ts, void *fallback)
{
    for (uint32_t i = 0; i < st->pending_count; ++i) {
        if (st->pending[i].pts_value == pts_val && st->pending[i].pts_timescale == pts_ts) {
            void *sf = st->pending[i].sourceFrame;
            if (i + 1 < st->pending_count) {
                memmove(&st->pending[i], &st->pending[i + 1],
                        (st->pending_count - i - 1) * sizeof(st->pending[0]));
            }
            st->pending_count--;
            return sf;
        }
    }
    if (st->pending_count > 0) {
        void *sf = st->pending[0].sourceFrame;
        if (st->pending_count > 1) {
            memmove(&st->pending[0], &st->pending[1], (st->pending_count - 1) * sizeof(st->pending[0]));
        }
        st->pending_count--;
        return sf;
    }
    return fallback;
}

static void VIMDecEmitBatch(struct VIMDecStorage *st, uint32_t count,
                            const unsigned char *data, uint32_t bytes, void *fallbackSF)
{
    CVPixelBufferPoolRef pool = vim_vt_spi.VTDecoderSessionGetPixelBufferPool
        ? vim_vt_spi.VTDecoderSessionGetPixelBufferPool(st->session) : NULL;
    size_t pos = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (pos + sizeof(struct VIMVideoDecodedFrameHdr) > bytes) break;
        struct VIMVideoDecodedFrameHdr hdr;
        memcpy(&hdr, data + pos, sizeof(hdr));
        pos += sizeof(hdr);
        size_t px_bytes = 0;
        for (uint32_t p = 0; p < hdr.plane_count && p < 2; ++p) px_bytes += hdr.plane_bytes[p];
        if (pos + px_bytes > bytes) break;
        CVPixelBufferRef pb = VIMVidUnpackPixelBuffer(pool, &hdr, data + pos, px_bytes);
        pos += px_bytes;
        void *sf = VIMDecPopPendingForPTS(st, hdr.pts_value, hdr.pts_timescale, fallbackSF);
        if (pb) {
            vim_vt_spi.VTDecoderSessionEmitDecodedFrame(st->session, sf, noErr, 0, pb);
            CVPixelBufferRelease(pb);
        } else {
            vim_vt_spi.VTDecoderSessionEmitDecodedFrame(st->session, sf, memFullErr, 0, NULL);
        }
    }
}

static void VIMDecFinalize(CMBaseObjectRef obj)
{
    struct VIMDecStorage *st = (struct VIMDecStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(obj);
    if (!st) return;
    if (st->host_id && st->conn.open) {
        struct VIMVideoReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_VID_OP_DEC_DESTROY;
        req.args[0] = st->host_id;
        struct VIMVideoResp resp;
        VIMVidCall(&st->conn, &req, NULL, &resp, NULL);
        st->host_id = 0;
    }
    VIMVidConnClose(&st->conn);
    if (st->fmt) { CFRelease(st->fmt); st->fmt = NULL; }
}

static CFStringRef VIMDecCopyDebugDesc(CMBaseObjectRef obj)
{
    (void)obj;
    return CFStringCreateCopy(kCFAllocatorDefault, CFSTR("Virtual Intel Mac Hardware Video Decoder"));
}

static OSStatus VIMDecCopyProperty(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef alloc, void *valOut)
{
    (void)obj; (void)alloc;
    if (!key || !valOut) return paramErr;
    if (CFEqual(key, CFSTR("UsingHardwareAcceleratedVideoDecoder")) ||
        CFEqual(key, CFSTR("HardwareAccelerated")) ||
        CFEqual(key, CFSTR("IsHardwareAccelerated"))) {
        *(CFBooleanRef *)valOut = (CFBooleanRef)CFRetain(kCFBooleanTrue);
        return noErr;
    }
    return kVTPropertyNotSupportedErr;
}

static OSStatus VIMDecSetProperty(CMBaseObjectRef obj, CFStringRef key, CFTypeRef val)
{
    if (obj && key && CFEqual(key, CFSTR("VIMVideoZeroCopyOnly"))) {
        struct VIMDecStorage *st = (struct VIMDecStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(obj);
        if (st && val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
            st->zero_copy_gpu = CFBooleanGetValue((CFBooleanRef)val) ? 1 : 0;
        }
    }
    return noErr;
}

static int VIMFormatIs10Bit(CMFormatDescriptionRef fmt, CMVideoCodecType codec,
                            const unsigned char *ext, size_t ext_len)
{
    CFNumberRef bits = (CFNumberRef)CMFormatDescriptionGetExtension(fmt, CFSTR("BitsPerComponent"));
    if (bits && CFGetTypeID(bits) == CFNumberGetTypeID()) {
        int32_t bpc = 8;
        if (CFNumberGetValue(bits, kCFNumberSInt32Type, &bpc) && bpc >= 10) return 1;
    }
    /* HEVC hvcC box byte 17 bits [2:0] = bitDepthLumaMinus8 (value 2 => 10-bit) */
    if (codec == kCMVideoCodecType_HEVC && ext && ext_len >= 18) {
        if ((ext[17] & 0x07u) >= 2u) return 1;
    }
    return 0;
}

/* Create the host decoder for fmt. pixfmt 0 picks the output format from the
 * stream: 420v, or x420 for 10-bit HEVC where the host decodes it. */
static OSStatus VIMDecOpenHost(struct VIMDecStorage *st, CMFormatDescriptionRef fmt, uint32_t pixfmt)
{
    CFRetain(fmt);
    if (st->fmt) CFRelease(st->fmt);
    st->fmt = fmt;

    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt);
    st->width = dims.width;
    st->height = dims.height;

    const unsigned char *ext_ptr = NULL;
    size_t ext_len = 0;
    uint32_t ext_tag = 0;
    CFStringRef atom_key = NULL;
    if (st->codec_type == kCMVideoCodecType_HEVC) { ext_tag = 'hvcC'; atom_key = CFSTR("hvcC"); }
    else if (st->codec_type == kCMVideoCodecType_H264) { ext_tag = 'avcC'; atom_key = CFSTR("avcC"); }
    else if (st->codec_type == 0x76703039u /* 'vp09' */) { ext_tag = 'vpcC'; atom_key = CFSTR("vpcC"); }
    else if (st->codec_type == 0x61763031u /* 'av01' */) { ext_tag = 'av1C'; atom_key = CFSTR("av1C"); }

    if (atom_key) {
        CFDictionaryRef exts = (CFDictionaryRef)CMFormatDescriptionGetExtension(
            fmt, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
        if (exts && CFGetTypeID(exts) == CFDictionaryGetTypeID()) {
            CFDataRef atom = (CFDataRef)CFDictionaryGetValue(exts, atom_key);
            if (atom && CFGetTypeID(atom) == CFDataGetTypeID()) {
                ext_ptr = CFDataGetBytePtr(atom);
                ext_len = (size_t)CFDataGetLength(atom);
            }
        }
    }

    if (VIMIsProResCodec(st->codec_type)) {
        st->pixfmt = (st->codec_type == kCMVideoCodecType_AppleProRes4444)
                     ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_422YpCbCr8;
    } else if ((st->conn.host_caps & VIM_VID_CAP_HEVC_10BIT) &&
               VIMFormatIs10Bit(fmt, st->codec_type, ext_ptr, ext_len)) {
        st->pixfmt = 0x78343230u; /* kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ('x420') */
    } else {
        st->pixfmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    }
    if (pixfmt) st->pixfmt = pixfmt;

    if (st->host_id) {
        struct VIMVideoReq dreq; memset(&dreq, 0, sizeof(dreq));
        dreq.op = VIM_VID_OP_DEC_DESTROY; dreq.args[0] = st->host_id;
        struct VIMVideoResp dresp;
        VIMVidCall(&st->conn, &dreq, NULL, &dresp, NULL);
        st->host_id = 0;
    }

    struct VIMVideoReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_CREATE;
    req.args[0] = (uint64_t)st->codec_type;
    req.args[1] = (uint64_t)st->width;
    req.args[2] = (uint64_t)st->height;
    req.args[3] = (uint64_t)ext_tag;
    req.args[4] = (uint64_t)st->pixfmt;
    req.payload_bytes = (uint32_t)ext_len;

    struct VIMVideoResp resp;
    if (VIMVidCall(&st->conn, &req, ext_ptr, &resp, NULL) != 0 || resp.status != noErr || !resp.results[0]) {
        return resp.status ? resp.status : kVTVideoDecoderNotAvailableNowErr;
    }
    st->host_id = resp.results[0];
    return noErr;
}

static OSStatus VIMDecStartSession(VTVideoDecoderRef dec, VTDecoderSessionRef sess, CMFormatDescriptionRef fmt)
{
    CMBaseObjectRef base = vim_vt_spi.VTVideoDecoderGetCMBaseObject(dec);
    struct VIMDecStorage *st = (struct VIMDecStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(base);
    if (!st || !sess || !fmt) return paramErr;

    if (st->tile_only) return kVTVideoDecoderUnsupportedDataFormatErr;
    st->session = sess;
    st->pending_count = 0;
    OSStatus opened = VIMDecOpenHost(st, fmt, 0);
    if (opened != noErr) return opened;

    if (vim_vt_spi.VTDecoderSessionSetPixelBufferAttributes) {
        CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int32_t pf = (int32_t)st->pixfmt;
        int32_t w = st->width, h = st->height;
        CFNumberRef n_pf = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pf);
        CFNumberRef n_w = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &w);
        CFNumberRef n_h = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &h);
        CFMutableDictionaryRef iosurf = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, n_pf);
        CFDictionarySetValue(attrs, kCVPixelBufferWidthKey, n_w);
        CFDictionarySetValue(attrs, kCVPixelBufferHeightKey, n_h);
        CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, iosurf);
        vim_vt_spi.VTDecoderSessionSetPixelBufferAttributes(sess, attrs);
        CFRelease(n_pf); CFRelease(n_w); CFRelease(n_h); CFRelease(iosurf); CFRelease(attrs);
    }
    return noErr;
}

static OSStatus VIMDecDecodeFrame(VTVideoDecoderRef dec, void *sourceFrame, CMSampleBufferRef sbuf,
                                  VTDecodeFrameFlags flags, VTDecodeInfoFlags *infoFlagsOut)
{
    if (infoFlagsOut) *infoFlagsOut = 0;
    CMBaseObjectRef base = vim_vt_spi.VTVideoDecoderGetCMBaseObject(dec);
    struct VIMDecStorage *st = (struct VIMDecStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(base);
    if (!st || !st->host_id || !sbuf) return kVTInvalidSessionErr;

    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sbuf);
    if (!bb) return paramErr;
    size_t blen = CMBlockBufferGetDataLength(bb);
    if (blen == 0 || blen > VIM_VIDEO_MAX_PAYLOAD) return paramErr;

    char *contig_ptr = NULL;
    size_t contig_len = 0;
    unsigned char *raw_alloc = NULL;
    const unsigned char *raw = NULL;
    if (CMBlockBufferIsRangeContiguous(bb, 0, blen) &&
        CMBlockBufferGetDataPointer(bb, 0, &contig_len, NULL, &contig_ptr) == kCMBlockBufferNoErr &&
        contig_ptr && contig_len >= blen) {
        raw = (const unsigned char *)contig_ptr;
    } else {
        raw_alloc = (unsigned char *)malloc(blen);
        if (!raw_alloc) return memFullErr;
        OSStatus os = CMBlockBufferCopyDataBytes(bb, 0, blen, raw_alloc);
        if (os != kCMBlockBufferNoErr) { free(raw_alloc); return os; }
        raw = raw_alloc;
    }

    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sbuf);
    CMTime dur = CMSampleBufferGetDuration(sbuf);
    VIMDecPushPending(st, sourceFrame, pts);

    struct VIMVideoReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_DECODE;
    if (flags & kVTDecodeFrame_DoNotOutputFrame) req.flags |= VIM_VID_DEC_FLAG_DONT_EMIT;
    if ((st->conn.host_caps & VIM_VID_CAP_GPU_SURFACE) &&
        (st->zero_copy_gpu || VIMVidZeroCopyGPUEnabled(st->conn.host_caps))) {
        req.flags |= VIM_VID_DEC_FLAG_GPU_SURFACE;
    }
    req.args[0] = st->host_id;
    req.args[1] = (uint64_t)pts.value;
    req.args[2] = (uint64_t)(uint32_t)pts.timescale;
    req.args[3] = (uint64_t)pts.flags;
    req.args[4] = (uint64_t)dur.value;
    req.args[5] = (uint64_t)(uint32_t)dur.timescale;
    req.args[6] = (uint64_t)dur.flags;
    req.payload_bytes = (uint32_t)blen;

    struct VIMVideoResp resp;
    unsigned char *out_data = NULL;
    int out_borrowed = 0;

    /* Zero-copy direct-to-guest-CVPixelBuffer DMA target when using hypercall:
     * borrow a pooled CVPixelBuffer, lock its planes, and let QEMU DMA decoded
     * pixels straight from the Apple Silicon Media Engine into guest RAM. */
    CVPixelBufferRef direct_pb = NULL;
    struct VIMVideoDirectTarget dtarget;
    const struct VIMVideoDirectTarget *dtarget_ptr = NULL;
    if (st->conn.hc_token && !(flags & kVTDecodeFrame_DoNotOutputFrame) &&
        !(req.flags & VIM_VID_DEC_FLAG_GPU_SURFACE) &&
        vim_vt_spi.VTDecoderSessionGetPixelBufferPool) {
        CVPixelBufferPoolRef pool = vim_vt_spi.VTDecoderSessionGetPixelBufferPool(st->session);
        if (pool && CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &direct_pb) == kCVReturnSuccess && direct_pb) {
            if ((int32_t)CVPixelBufferGetWidth(direct_pb) == st->width &&
                (int32_t)CVPixelBufferGetHeight(direct_pb) == st->height &&
                (uint32_t)CVPixelBufferGetPixelFormatType(direct_pb) == st->pixfmt) {
                CVPixelBufferLockBaseAddress(direct_pb, 0);
                memset(&dtarget, 0, sizeof(dtarget));
                dtarget.width = (uint32_t)st->width;
                dtarget.height = (uint32_t)st->height;
                dtarget.pixfmt = st->pixfmt;
                IOSurfaceRef surf = CVPixelBufferGetIOSurface(direct_pb);
                uint32_t sid = surf ? IOSurfaceGetID(surf) : 0;
                int seen = 0;
                if (sid) {
                    for (int si = 0; si < 16; ++si) {
                        if (st->seen_surf_ids[si] == sid) { seen = 1; break; }
                    }
                }
                if (CVPixelBufferIsPlanar(direct_pb)) {
                    size_t pc = CVPixelBufferGetPlaneCount(direct_pb);
                    if (pc > 0 && pc <= 2) {
                        dtarget.plane_count = (uint32_t)pc;
                        int ok = 1;
                        for (size_t p = 0; p < pc; ++p) {
                            void *base_p = CVPixelBufferGetBaseAddressOfPlane(direct_pb, p);
                            size_t bpr = CVPixelBufferGetBytesPerRowOfPlane(direct_pb, p);
                            size_t ph = CVPixelBufferGetHeightOfPlane(direct_pb, p);
                            if (!base_p || !bpr || !ph) { ok = 0; break; }
                            dtarget.plane_va[p] = (uint64_t)(uintptr_t)base_p;
                            dtarget.plane_bpr[p] = (uint32_t)bpr;
                            dtarget.plane_height[p] = (uint32_t)ph;
                            if (!seen) VIMVidTouchPages(base_p, bpr * ph, 1);
                        }
                        if (ok) dtarget_ptr = &dtarget;
                    }
                } else {
                    void *base_p = CVPixelBufferGetBaseAddress(direct_pb);
                    size_t bpr = CVPixelBufferGetBytesPerRow(direct_pb);
                    if (base_p && bpr) {
                        dtarget.plane_count = 1;
                        dtarget.plane_va[0] = (uint64_t)(uintptr_t)base_p;
                        dtarget.plane_bpr[0] = (uint32_t)bpr;
                        dtarget.plane_height[0] = (uint32_t)st->height;
                        if (!seen) VIMVidTouchPages(base_p, bpr * (size_t)st->height, 1);
                        dtarget_ptr = &dtarget;
                    }
                }
                if (dtarget_ptr && sid && !seen) {
                    st->seen_surf_ids[st->seen_surf_next++ & 15u] = sid;
                }
                if (!dtarget_ptr) {
                    CVPixelBufferUnlockBaseAddress(direct_pb, 0);
                    CVPixelBufferRelease(direct_pb);
                    direct_pb = NULL;
                }
            } else {
                CVPixelBufferRelease(direct_pb);
                direct_pb = NULL;
            }
        }
    }

    VIMVidCallEx(&st->conn, &req, raw, dtarget_ptr, &resp, &out_data, 1, &out_borrowed);
    free(raw_alloc);
    if (direct_pb) {
        CVPixelBufferUnlockBaseAddress(direct_pb, 0);
    }

    if (resp.status != noErr) {
        if (direct_pb) CVPixelBufferRelease(direct_pb);
        if (!out_borrowed) free(out_data);
        void *sf = VIMDecPopPendingForPTS(st, pts.value, pts.timescale, sourceFrame);
        vim_vt_spi.VTDecoderSessionEmitDecodedFrame(st->session, sf, resp.status, 0, NULL);
        return resp.status;
    }
    if (resp.results[0] == 1 && direct_pb && out_data &&
        resp.payload_bytes == sizeof(struct VIMVideoDecodedFrameHdr)) {
        struct VIMVideoDecodedFrameHdr dhdr;
        memcpy(&dhdr, out_data, sizeof(dhdr));
        if (dhdr.frame_flags & VIM_VID_FRAME_FLAG_DIRECT_PB) {
            void *sf = VIMDecPopPendingForPTS(st, dhdr.pts_value, dhdr.pts_timescale, sourceFrame);
            vim_vt_spi.VTDecoderSessionEmitDecodedFrame(st->session, sf, noErr, 0, direct_pb);
            CVPixelBufferRelease(direct_pb);
            if (!out_borrowed) free(out_data);
            return noErr;
        }
    }
    if (direct_pb) {
        CVPixelBufferRelease(direct_pb);
        direct_pb = NULL;
    }
    if (resp.results[0] > 0 && out_data && resp.payload_bytes >= sizeof(struct VIMVideoDecodedFrameHdr)) {
        VIMDecEmitBatch(st, (uint32_t)resp.results[0], out_data, resp.payload_bytes, sourceFrame);
    } else if (flags & kVTDecodeFrame_DoNotOutputFrame) {
        void *sf = VIMDecPopPendingForPTS(st, pts.value, pts.timescale, sourceFrame);
        vim_vt_spi.VTDecoderSessionEmitDecodedFrame(st->session, sf, noErr, kVTDecodeInfo_FrameDropped, NULL);
    }
    if (!out_borrowed) free(out_data);
    return noErr;
}

static OSStatus VIMDecCopySupportedProps(VTVideoDecoderRef dec, CFDictionaryRef *outDict)
{
    (void)dec;
    if (!outDict) return paramErr;
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef ro = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(ro, CFSTR("ReadWriteStatus"), CFSTR("ReadOnly"));
    CFDictionarySetValue(d, CFSTR("UsingHardwareAcceleratedVideoDecoder"), ro);
    CFDictionarySetValue(d, CFSTR("HardwareAccelerated"), ro);
    CFRelease(ro);
    *outDict = d;
    return noErr;
}

static Boolean VIMDecCanAcceptFmt(VTVideoDecoderRef dec, CMFormatDescriptionRef fmt)
{
    CMBaseObjectRef base = vim_vt_spi.VTVideoDecoderGetCMBaseObject(dec);
    struct VIMDecStorage *st = (struct VIMDecStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(base);
    if (!st || !fmt) return false;
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt);
    return (dims.width == st->width && dims.height == st->height);
}

/* =========================================================================
 * HEIF tile decoding
 *
 * HEIF stills are grids of independent HEVC images, usually 512x512. ImageIO
 * decodes them through VTTileDecompressionSession: one decodeTile per tile,
 * into its own destination buffer ('420f' on Mojave), answered with
 * VTTileDecoderSessionEmitDecodedTile. Recovered from 10.14.6:
 * - origin: the tile's position in the destination, two int32 (x low).
 * - extent: all ones for the whole tile; otherwise width/height to keep.
 * Each tile is decoded on the host and written into the destination,
 * directly by DMA when it is the whole buffer.
 * ========================================================================= */
static int VIMTileFormatSupported(uint32_t pf)
{
    return pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
           pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
           pf == 0x78343230u /* x420 */ || pf == 0x78663230u /* xf20 */;
}

static OSStatus VIMDecStartTileSession(VTVideoDecoderRef dec, VTTileDecoderSessionRef sess, CMFormatDescriptionRef fmt)
{
    CMBaseObjectRef base = vim_vt_spi.VTVideoDecoderGetCMBaseObject(dec);
    struct VIMDecStorage *st = (struct VIMDecStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(base);
    if (!st || !sess || !fmt) return paramErr;
    if (!vim_vt_spi.VTTileDecoderSessionEmitDecodedTile || st->codec_type != kCMVideoCodecType_HEVC)
        return kVTVideoDecoderUnsupportedDataFormatErr;
    st->tile_session = sess;
    /* HEIF tiles are normally full range: decode to 420f unless told otherwise. */
    CFBooleanRef full = (CFBooleanRef)CMFormatDescriptionGetExtension(fmt, CFSTR("FullRangeVideo"));
    uint32_t pixfmt = (full && CFGetTypeID(full) == CFBooleanGetTypeID() && CFBooleanGetValue(full))
        ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : 0;
    return VIMDecOpenHost(st, fmt, pixfmt);
}

/* Copy decoded planes into the destination at (ox, oy), clipped to both. */
static int VIMTileCopy(const struct VIMVideoDecodedFrameHdr *hdr, const unsigned char *px, size_t px_bytes,
                       CVPixelBufferRef dest, int32_t ox, int32_t oy, int32_t keep_w, int32_t keep_h)
{
    if (hdr->frame_flags & VIM_VID_FRAME_FLAG_GPU_ONLY) return -1;
    if ((uint32_t)CVPixelBufferGetPixelFormatType(dest) != hdr->pixel_format) return -1;
    if (!CVPixelBufferIsPlanar(dest) || hdr->plane_count != 2 || CVPixelBufferGetPlaneCount(dest) != 2) return -1;
    if (ox < 0 || oy < 0) return -1;
    int bytes = (hdr->pixel_format == 0x78343230u || hdr->pixel_format == 0x78663230u) ? 2 : 1;
    int32_t w = (int32_t)hdr->width, h = (int32_t)hdr->height;
    if (keep_w > 0 && keep_w < w) w = keep_w;
    if (keep_h > 0 && keep_h < h) h = keep_h;
    if (ox + w > (int32_t)CVPixelBufferGetWidth(dest)) w = (int32_t)CVPixelBufferGetWidth(dest) - ox;
    if (oy + h > (int32_t)CVPixelBufferGetHeight(dest)) h = (int32_t)CVPixelBufferGetHeight(dest) - oy;
    if (w <= 0 || h <= 0) return -1;
    size_t pos = 0;
    if (CVPixelBufferLockBaseAddress(dest, 0) != kCVReturnSuccess) return -1;
    int ok = 1;
    for (int p = 0; p < 2 && ok; ++p) {
        size_t sstride = hdr->plane_stride[p], sh = hdr->plane_height[p];
        if (pos + sstride * sh > px_bytes) { ok = 0; break; }
        unsigned char *dst = (unsigned char *)CVPixelBufferGetBaseAddressOfPlane(dest, (size_t)p);
        size_t dbpr = CVPixelBufferGetBytesPerRowOfPlane(dest, (size_t)p);
        /* Luma: one sample a pixel; chroma: one CbCr pair per 2x2 pixels. */
        size_t rows = p ? (size_t)(h + 1) / 2 : (size_t)h;
        size_t row_bytes = (size_t)(p ? ((w + 1) / 2) * 2 : w) * (size_t)bytes;
        size_t dx = (size_t)(p ? (ox / 2) * 2 : ox) * (size_t)bytes, dy = (size_t)(p ? oy / 2 : oy);
        if (rows > sh) rows = sh;
        if (row_bytes > sstride) row_bytes = sstride;
        if (!dst || dx + row_bytes > dbpr || dy + rows > CVPixelBufferGetHeightOfPlane(dest, (size_t)p)) { ok = 0; break; }
        for (size_t y = 0; y < rows; ++y)
            memcpy(dst + (dy + y) * dbpr + dx, px + pos + y * sstride, row_bytes);
        pos += sstride * sh;
    }
    CVPixelBufferUnlockBaseAddress(dest, 0);
    return ok ? 0 : -1;
}

static OSStatus VIMDecTileDecode(struct VIMDecStorage *st, CMSampleBufferRef sbuf, CVPixelBufferRef dest,
                                 int32_t ox, int32_t oy, int32_t keep_w, int32_t keep_h)
{
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sbuf);
    if (!bb) return paramErr;
    size_t blen = CMBlockBufferGetDataLength(bb);
    if (blen == 0 || blen > VIM_VIDEO_MAX_PAYLOAD) return paramErr;
    unsigned char *raw = (unsigned char *)malloc(blen);
    if (!raw) return memFullErr;
    if (CMBlockBufferCopyDataBytes(bb, 0, blen, raw) != kCMBlockBufferNoErr) { free(raw); return paramErr; }

    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sbuf);
    struct VIMVideoReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_DECODE;
    req.args[0] = st->host_id;
    req.args[1] = (uint64_t)pts.value;
    req.args[2] = (uint64_t)(uint32_t)pts.timescale;
    req.args[3] = (uint64_t)pts.flags;
    req.payload_bytes = (uint32_t)blen;

    /* The whole destination is this tile: let the host write it directly. */
    struct VIMVideoDirectTarget target;
    const struct VIMVideoDirectTarget *target_ptr = NULL;
    int locked = 0;
    if (st->conn.hc_token && ox == 0 && oy == 0 && keep_w <= 0 && keep_h <= 0 &&
        (int32_t)CVPixelBufferGetWidth(dest) == st->width && (int32_t)CVPixelBufferGetHeight(dest) == st->height &&
        (uint32_t)CVPixelBufferGetPixelFormatType(dest) == st->pixfmt && CVPixelBufferGetPlaneCount(dest) == 2 &&
        CVPixelBufferLockBaseAddress(dest, 0) == kCVReturnSuccess) {
        locked = 1;
        memset(&target, 0, sizeof(target));
        target.width = (uint32_t)st->width;
        target.height = (uint32_t)st->height;
        target.pixfmt = st->pixfmt;
        target.plane_count = 2;
        int ok = 1;
        for (size_t p = 0; p < 2; ++p) {
            void *base_p = CVPixelBufferGetBaseAddressOfPlane(dest, p);
            size_t bpr = CVPixelBufferGetBytesPerRowOfPlane(dest, p), ph = CVPixelBufferGetHeightOfPlane(dest, p);
            if (!base_p || !bpr || !ph) { ok = 0; break; }
            target.plane_va[p] = (uint64_t)(uintptr_t)base_p;
            target.plane_bpr[p] = (uint32_t)bpr;
            target.plane_height[p] = (uint32_t)ph;
            VIMVidTouchPages(base_p, bpr * ph, 1);
        }
        if (ok) target_ptr = &target;
    }

    struct VIMVideoResp resp;
    unsigned char *out = NULL;
    int borrowed = 0;
    VIMVidCallEx(&st->conn, &req, raw, target_ptr, &resp, &out, 1, &borrowed);
    free(raw);
    if (locked) CVPixelBufferUnlockBaseAddress(dest, 0);
    OSStatus status = resp.status;
    if (status == noErr && resp.results[0] == 0) {
        /* Still images decode at once on the host; drain in case it held one. */
        if (!borrowed) free(out);
        out = NULL; borrowed = 0;
        memset(&req, 0, sizeof(req));
        req.op = VIM_VID_OP_DEC_FLUSH;
        req.args[0] = st->host_id;
        req.args[1] = 1;
        VIMVidCall(&st->conn, &req, NULL, &resp, &out);
        status = resp.status;
    }
    if (status == noErr) {
        struct VIMVideoDecodedFrameHdr hdr;
        if (resp.results[0] < 1 || !out || resp.payload_bytes < sizeof(hdr)) status = kVTVideoDecoderBadDataErr;
        else {
            memcpy(&hdr, out, sizeof(hdr));
            if (!(target_ptr && (hdr.frame_flags & VIM_VID_FRAME_FLAG_DIRECT_PB)) &&
                VIMTileCopy(&hdr, out + sizeof(hdr), resp.payload_bytes - sizeof(hdr), dest, ox, oy, keep_w, keep_h) != 0)
                status = kVTVideoDecoderBadDataErr;
        }
    }
    if (!borrowed) free(out);
    return status;
}

static OSStatus VIMDecDecodeTile(VTVideoDecoderRef dec, uint64_t tileID, CMSampleBufferRef sbuf, uint64_t origin,
                                 uint64_t extent, CVPixelBufferRef dest, uint64_t reserved,
                                 VTDecodeFrameFlags flags, VTDecodeInfoFlags *infoFlagsOut)
{
    (void)reserved; (void)flags;
    if (infoFlagsOut) *infoFlagsOut = 0;
    CMBaseObjectRef base = vim_vt_spi.VTVideoDecoderGetCMBaseObject(dec);
    struct VIMDecStorage *st = (struct VIMDecStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(base);
    if (!st || !st->tile_session || !st->host_id || !sbuf || !dest) return kVTInvalidSessionErr;
    int32_t ox = (int32_t)(uint32_t)origin, oy = (int32_t)(uint32_t)(origin >> 32);
    int32_t kw = extent == UINT64_MAX ? 0 : (int32_t)(uint32_t)extent;
    int32_t kh = extent == UINT64_MAX ? 0 : (int32_t)(uint32_t)(extent >> 32);
    uint32_t pf = (uint32_t)CVPixelBufferGetPixelFormatType(dest);
    OSStatus status = noErr;
    if (pf != st->pixfmt) {
        /* Decode straight into the destination's format, once per session. */
        status = VIMTileFormatSupported(pf) ? VIMDecOpenHost(st, st->fmt, pf) : kVTVideoDecoderUnsupportedDataFormatErr;
    }
    if (status == noErr) status = VIMDecTileDecode(st, sbuf, dest, ox, oy, kw, kh);
    vim_vt_spi.VTTileDecoderSessionEmitDecodedTile(st->tile_session, tileID, status, 0, dest);
    return noErr;
}

static const struct VIMCMBaseVTable vim_dec_base_vt = {
    .version = 1,
    .derivedStorageSize = sizeof(struct VIMDecStorage),
    .finalize = VIMDecFinalize,
    .copyDebugDescription = VIMDecCopyDebugDesc,
    .copyProperty = VIMDecCopyProperty,
    .setProperty = VIMDecSetProperty,
};

static const struct VIMVTDecoderVTable vim_dec_vt = {
#if __LP64__
    /* Tile decoding was recovered from the 64-bit VideoToolbox only. */
    .version = 3,
    .startTileSession = VIMDecStartTileSession,
    .decodeTile = VIMDecDecodeTile,
#else
    .version = 2,
#endif
    .startSession = VIMDecStartSession,
    .decodeFrame = VIMDecDecodeFrame,
    .copySupportedPropertyDictionary = VIMDecCopySupportedProps,
    .canAcceptFormatDescription = VIMDecCanAcceptFmt,
};

static const struct VIMCMBaseClass vim_dec_class = {
    .version = 0,
    .baseVTable = &vim_dec_base_vt,
    .derivedVTable = &vim_dec_vt,
};

static OSStatus VIMDecCreateCommon(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoDecoderRef *outDec)
{
    pthread_once(&vim_vt_spi_once, VIMVTLoadSPI);
    if (!vim_vt_spi.ready || !outDec) return kVTVideoDecoderNotAvailableNowErr;

    struct VIMVidConn conn;
    if (VIMVidConnOpen(&conn) != 0) return kVTVideoDecoderNotAvailableNowErr;

    CFTypeRef obj = NULL;
    OSStatus os = vim_vt_spi.CMDerivedObjectCreate(alloc, &vim_dec_class, vim_vt_spi.VTVideoDecoderGetClassID(), &obj);
    if (os != noErr || !obj) {
        VIMVidConnClose(&conn);
        return os ? os : memFullErr;
    }
    struct VIMDecStorage *st = (struct VIMDecStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(obj);
    memset(st, 0, sizeof(*st));
    st->codec_type = codec;
    st->conn = conn;
    pthread_mutex_init(&st->conn.lock, NULL);
    *outDec = obj;
    return noErr;
}

VIM_VID_EXPORT OSStatus VIMVTDecoderH264CreateInstance(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoDecoderRef *outDec)
{ return VIMDecCreateCommon(codec ? codec : kCMVideoCodecType_H264, alloc, outDec); }

VIM_VID_EXPORT OSStatus VIMVTDecoderHEVCCreateInstance(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoDecoderRef *outDec)
{ return VIMDecCreateCommon(codec ? codec : kCMVideoCodecType_HEVC, alloc, outDec); }

/* macOS 12 and later. CMPhoto asks VTIsHardwareDecodeSupported(HEVC) once per process, and that first decoder
 * selection snapshots VideoToolbox's decoder list before it enumerates Metal devices, which is what loads this
 * plugin. So in any process that had not touched Metal yet, the answer is no for good, and CMPhoto then opens
 * its HEIF tile sessions with EnableHardwareAcceleratedVideoDecoder = false, which our hardware entries never
 * see. This entry carries no hardware flag, so those sessions find it; it takes tile sessions only and refuses
 * ordinary video sessions, which go on to the next decoder exactly as before. */
VIM_VID_EXPORT OSStatus VIMVTDecoderHEVCTileCreateInstance(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoDecoderRef *outDec)
{
    OSStatus os = VIMDecCreateCommon(codec ? codec : kCMVideoCodecType_HEVC, alloc, outDec);
    if (os == noErr) {
        struct VIMDecStorage *st = (struct VIMDecStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(*outDec);
        if (st) st->tile_only = 1;
    }
    return os;
}

VIM_VID_EXPORT OSStatus VIMVTDecoderProResCreateInstance(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoDecoderRef *outDec)
{ return VIMDecCreateCommon(codec ? codec : kCMVideoCodecType_AppleProRes422, alloc, outDec); }

VIM_VID_EXPORT OSStatus VIMVTDecoderVP9CreateInstance(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoDecoderRef *outDec)
{ return VIMDecCreateCommon(codec ? codec : 0x76703039u /* 'vp09' */, alloc, outDec); }

VIM_VID_EXPORT OSStatus VIMVTDecoderAV1CreateInstance(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoDecoderRef *outDec)
{ return VIMDecCreateCommon(codec ? codec : 0x61763031u /* 'av01' */, alloc, outDec); }

/* =========================================================================
 * Hardware Video Encoder Implementation (H.264 / HEVC / ProRes)
 * ========================================================================= */
struct VIMEncStorage {
    VTEncoderSessionRef session;
    CMVideoCodecType codec_type;
    struct VIMVidConn conn;
    uint64_t host_id;
    int32_t width, height;
    CMFormatDescriptionRef out_fmt;
    int32_t bitrate;
    float quality;
    float fps;
    int realtime;
    int max_keyframe;
    int reordering;
    uint32_t profile_id;
};

static void VIMEncFinalize(CMBaseObjectRef obj)
{
    struct VIMEncStorage *st = (struct VIMEncStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(obj);
    if (!st) return;
    if (st->host_id && st->conn.open) {
        struct VIMVideoReq req; memset(&req, 0, sizeof(req));
        req.op = VIM_VID_OP_ENC_DESTROY; req.args[0] = st->host_id;
        struct VIMVideoResp resp;
        VIMVidCall(&st->conn, &req, NULL, &resp, NULL);
        st->host_id = 0;
    }
    VIMVidConnClose(&st->conn);
    if (st->out_fmt) { CFRelease(st->out_fmt); st->out_fmt = NULL; }
}

static CFStringRef VIMEncCopyDebugDesc(CMBaseObjectRef obj)
{
    (void)obj;
    return CFStringCreateCopy(kCFAllocatorDefault, CFSTR("Virtual Intel Mac Hardware Video Encoder"));
}

static OSStatus VIMEncCopyProperty(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef alloc, void *valOut)
{
    (void)obj; (void)alloc;
    if (!key || !valOut) return paramErr;
    if (CFEqual(key, CFSTR("UsingHardwareAcceleratedVideoEncoder")) ||
        CFEqual(key, CFSTR("HardwareAccelerated")) ||
        CFEqual(key, CFSTR("IsHardwareAccelerated"))) {
        *(CFBooleanRef *)valOut = (CFBooleanRef)CFRetain(kCFBooleanTrue);
        return noErr;
    }
    return kVTPropertyNotSupportedErr;
}

static void VIMEncSendProp(struct VIMEncStorage *st, uint32_t prop, uint64_t val)
{
    if (!st->host_id) return;
    struct VIMVideoReq req; memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_ENC_SET_PROP;
    req.args[0] = st->host_id;
    req.args[1] = prop;
    req.args[2] = val;
    struct VIMVideoResp resp;
    VIMVidCall(&st->conn, &req, NULL, &resp, NULL);
}

static OSStatus VIMEncSetProperty(CMBaseObjectRef obj, CFStringRef key, CFTypeRef val)
{
    struct VIMEncStorage *st = (struct VIMEncStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(obj);
    if (!st || !key) return paramErr;
    if (CFEqual(key, CFSTR("AverageBitRate")) && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        int32_t br = 0; CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &br);
        st->bitrate = br;
        VIMEncSendProp(st, VIM_VID_PROP_BITRATE, (uint64_t)(uint32_t)br);
        return noErr;
    }
    if (CFEqual(key, CFSTR("Quality")) && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        float q = 0.5f; CFNumberGetValue((CFNumberRef)val, kCFNumberFloat32Type, &q);
        st->quality = q;
        uint32_t bits = 0; memcpy(&bits, &q, 4);
        VIMEncSendProp(st, VIM_VID_PROP_QUALITY, bits);
        return noErr;
    }
    if (CFEqual(key, CFSTR("RealTime")) && val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
        st->realtime = CFBooleanGetValue((CFBooleanRef)val) ? 1 : 0;
        VIMEncSendProp(st, VIM_VID_PROP_REALTIME, (uint64_t)st->realtime);
        return noErr;
    }
    if (CFEqual(key, CFSTR("MaxKeyFrameInterval")) && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        int32_t ki = 0; CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &ki);
        st->max_keyframe = ki;
        VIMEncSendProp(st, VIM_VID_PROP_MAX_KEYFRAME, (uint64_t)(uint32_t)ki);
        return noErr;
    }
    if (CFEqual(key, CFSTR("AllowFrameReordering")) && val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
        st->reordering = CFBooleanGetValue((CFBooleanRef)val) ? 1 : 0;
        VIMEncSendProp(st, VIM_VID_PROP_REORDERING, (uint64_t)st->reordering);
        return noErr;
    }
    if (CFEqual(key, CFSTR("ExpectedFrameRate")) && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        float fps = 30.0f; CFNumberGetValue((CFNumberRef)val, kCFNumberFloat32Type, &fps);
        st->fps = fps;
        uint32_t bits = 0; memcpy(&bits, &fps, 4);
        VIMEncSendProp(st, VIM_VID_PROP_FPS, bits);
        return noErr;
    }
    if (CFEqual(key, CFSTR("ProfileLevel")) && val && CFGetTypeID(val) == CFStringGetTypeID()) {
        CFStringRef s = (CFStringRef)val;
        uint32_t pid = 0;
        if (CFStringFind(s, CFSTR("HEVC_Main10"), 0).location != kCFNotFound) pid = 11;
        else if (CFStringFind(s, CFSTR("HEVC_Main"), 0).location != kCFNotFound) pid = 10;
        else if (CFStringFind(s, CFSTR("H264_High"), 0).location != kCFNotFound) pid = 3;
        else if (CFStringFind(s, CFSTR("H264_Main"), 0).location != kCFNotFound) pid = 2;
        else if (CFStringFind(s, CFSTR("H264_Baseline"), 0).location != kCFNotFound) pid = 1;
        if (pid) {
            st->profile_id = pid;
            VIMEncSendProp(st, VIM_VID_PROP_PROFILE, pid);
        }
        return noErr;
    }
    return noErr;
}

static OSStatus VIMEncEmitPayload(struct VIMEncStorage *st, void *sourceFrame,
                                  uint32_t count, const unsigned char *data, uint32_t bytes)
{
    size_t pos = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (pos + sizeof(struct VIMVideoEncodedFrameHdr) > bytes) break;
        struct VIMVideoEncodedFrameHdr hdr;
        memcpy(&hdr, data + pos, sizeof(hdr));
        pos += sizeof(hdr);
        if (pos + hdr.ext_bytes + hdr.bitstream_bytes > bytes) break;
        const unsigned char *ext = data + pos; pos += hdr.ext_bytes;
        const unsigned char *bs = data + pos; pos += hdr.bitstream_bytes;

        if (hdr.ext_bytes > 0) {
            CFMutableDictionaryRef atoms = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFStringRef k = (hdr.ext_atom_tag == 'hvcC') ? CFSTR("hvcC") : CFSTR("avcC");
            CFDataRef d = CFDataCreate(kCFAllocatorDefault, ext, (CFIndex)hdr.ext_bytes);
            CFDictionarySetValue(atoms, k, d);
            CFRelease(d);
            CFMutableDictionaryRef exts = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(exts, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
            int32_t field_count = 1;
            CFNumberRef n_field = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &field_count);
            if (n_field) {
                CFDictionarySetValue(exts, kCVImageBufferFieldCountKey, n_field);
                CFRelease(n_field);
            }
            CFRelease(atoms);
            CMFormatDescriptionRef new_fmt = NULL;
            if (vim_vt_spi.VTEncoderSessionCreateVideoFormatDescription) {
                vim_vt_spi.VTEncoderSessionCreateVideoFormatDescription(
                    st->session, st->codec_type, (int32_t)hdr.width, (int32_t)hdr.height, exts, &new_fmt);
            } else {
                CMVideoFormatDescriptionCreate(
                    kCFAllocatorDefault, st->codec_type, (int32_t)hdr.width, (int32_t)hdr.height, exts, &new_fmt);
            }
            CFRelease(exts);
            if (new_fmt) {
                if (st->out_fmt) CFRelease(st->out_fmt);
                st->out_fmt = new_fmt;
            }
        } else if (!st->out_fmt) {
            /* Self-contained codecs such as ProRes carry no avcC/hvcC extension atom */
            CFMutableDictionaryRef exts = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            int32_t field_count = 1;
            CFNumberRef n_field = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &field_count);
            if (n_field) {
                CFDictionarySetValue(exts, kCVImageBufferFieldCountKey, n_field);
                CFRelease(n_field);
            }
            CMFormatDescriptionRef new_fmt = NULL;
            if (vim_vt_spi.VTEncoderSessionCreateVideoFormatDescription) {
                vim_vt_spi.VTEncoderSessionCreateVideoFormatDescription(
                    st->session, st->codec_type, (int32_t)hdr.width, (int32_t)hdr.height, exts, &new_fmt);
            } else {
                CMVideoFormatDescriptionCreate(
                    kCFAllocatorDefault, st->codec_type, (int32_t)hdr.width, (int32_t)hdr.height, exts, &new_fmt);
            }
            CFRelease(exts);
            if (new_fmt) st->out_fmt = new_fmt;
        }

        if (!st->out_fmt || hdr.bitstream_bytes == 0) continue;

        CMBlockBufferRef bb = NULL;
        OSStatus os = CMBlockBufferCreateWithMemoryBlock(
            kCFAllocatorDefault, NULL, hdr.bitstream_bytes, kCFAllocatorDefault, NULL,
            0, hdr.bitstream_bytes, 0, &bb);
        if (os != noErr || !bb) continue;
        CMBlockBufferReplaceDataBytes(bs, bb, 0, hdr.bitstream_bytes);

        CMSampleTimingInfo timing;
        memset(&timing, 0, sizeof(timing));
        timing.presentationTimeStamp = CMTimeMake(hdr.pts_value, hdr.pts_timescale);
        timing.presentationTimeStamp.flags = hdr.pts_flags;
        timing.decodeTimeStamp = CMTimeMake(hdr.dts_value, hdr.dts_timescale);
        timing.decodeTimeStamp.flags = hdr.dts_flags;
        timing.duration = CMTimeMake(hdr.dur_value, hdr.dur_timescale);
        timing.duration.flags = hdr.dur_flags;
        if (vim_vt_spi.VTEncoderSessionDequeueDecodeTimeStamp) {
            CMTime dq_dts = kCMTimeInvalid;
            if (vim_vt_spi.VTEncoderSessionDequeueDecodeTimeStamp(st->session, &dq_dts) == noErr &&
                CMTIME_IS_VALID(dq_dts)) {
                timing.decodeTimeStamp = dq_dts;
            }
        }
        size_t ssz = hdr.bitstream_bytes;
        CMSampleBufferRef sbuf = NULL;
        os = CMSampleBufferCreate(kCFAllocatorDefault, bb, true, NULL, NULL, st->out_fmt,
                                  1, 1, &timing, 1, &ssz, &sbuf);
        CFRelease(bb);
        if (os != noErr || !sbuf) continue;

        CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sbuf, true);
        if (atts && CFArrayGetCount(atts) > 0) {
            CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
            if (dict) {
                CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync,
                                     hdr.is_keyframe ? kCFBooleanFalse : kCFBooleanTrue);
            }
        }
        vim_vt_spi.VTEncoderSessionEmitEncodedFrame(st->session, sourceFrame, noErr, 0, sbuf);
        CFRelease(sbuf);
    }
    return noErr;
}

static OSStatus VIMEncStartSession(VTVideoEncoderRef enc, VTEncoderSessionRef sess,
                                   uint64_t packedDims, CFDictionaryRef spec)
{
    (void)spec;
    CMBaseObjectRef base = vim_vt_spi.VTVideoEncoderGetCMBaseObject(enc);
    struct VIMEncStorage *st = (struct VIMEncStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(base);
    if (!st || !sess) return paramErr;

    st->session = sess;
    st->width = (int32_t)(packedDims & 0xffffffffu);
    st->height = (int32_t)(packedDims >> 32);

    uint32_t def_pf = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    if (VIMIsProResCodec(st->codec_type)) {
        def_pf = (st->codec_type == kCMVideoCodecType_AppleProRes4444)
                 ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_422YpCbCr8;
    } else if (st->profile_id == 11) {
        def_pf = 0x78343230u; /* 'x420' 10-bit */
    }

    struct VIMVideoReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_ENC_CREATE;
    req.args[0] = (uint64_t)st->codec_type;
    req.args[1] = (uint64_t)st->width;
    req.args[2] = (uint64_t)st->height;
    req.args[3] = (uint64_t)def_pf;

    struct VIMVideoResp resp;
    if (VIMVidCall(&st->conn, &req, NULL, &resp, NULL) != 0 || resp.status != noErr || !resp.results[0]) {
        return resp.status ? resp.status : kVTCouldNotFindVideoEncoderErr;
    }
    st->host_id = resp.results[0];

    if (st->bitrate > 0) VIMEncSendProp(st, VIM_VID_PROP_BITRATE, (uint64_t)(uint32_t)st->bitrate);
    if (st->realtime) VIMEncSendProp(st, VIM_VID_PROP_REALTIME, 1);
    if (st->max_keyframe > 0) VIMEncSendProp(st, VIM_VID_PROP_MAX_KEYFRAME, (uint64_t)(uint32_t)st->max_keyframe);
    if (st->reordering) VIMEncSendProp(st, VIM_VID_PROP_REORDERING, 1);
    if (st->profile_id) VIMEncSendProp(st, VIM_VID_PROP_PROFILE, st->profile_id);

    if (vim_vt_spi.VTEncoderSessionSetPixelBufferAttributes) {
        int32_t pfs[4] = {
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
            (int32_t)0x78343230u, /* 10-bit NV12 ('x420') */
            kCVPixelFormatType_422YpCbCr8,
            kCVPixelFormatType_32BGRA,
        };
        CFNumberRef nums[4];
        for (int i = 0; i < 4; ++i) nums[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pfs[i]);
        CFArrayRef arr = CFArrayCreate(kCFAllocatorDefault, (const void **)nums, 4, &kCFTypeArrayCallBacks);
        CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, arr);
        vim_vt_spi.VTEncoderSessionSetPixelBufferAttributes(sess, attrs);
        for (int i = 0; i < 4; ++i) CFRelease(nums[i]);
        CFRelease(arr); CFRelease(attrs);
    }
    return noErr;
}

static OSStatus VIMEncEncodeFrame(VTVideoEncoderRef enc, void *sourceFrame, CVPixelBufferRef pb,
                                  CMTime pts, CMTime duration, CFDictionaryRef frameProps,
                                  VTEncodeInfoFlags *infoFlagsOut)
{
    if (infoFlagsOut) *infoFlagsOut = 0;
    CMBaseObjectRef base = vim_vt_spi.VTVideoEncoderGetCMBaseObject(enc);
    struct VIMEncStorage *st = (struct VIMEncStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(base);
    if (!st || !st->host_id || !pb) return kVTInvalidSessionErr;

    if (vim_vt_spi.VTEncoderSessionEnqueuePresentationTimeStamp) {
        vim_vt_spi.VTEncoderSessionEnqueuePresentationTimeStamp(st->session, pts);
    }

    int force_kf = 0;
    if (frameProps) {
        CFBooleanRef b = (CFBooleanRef)CFDictionaryGetValue(frameProps, CFSTR("EncoderForceKeyframe"));
        if (b && CFGetTypeID(b) == CFBooleanGetTypeID() && CFBooleanGetValue(b)) force_kf = 1;
    }

    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    struct VIMVideoDecodedFrameHdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.width = (uint32_t)CVPixelBufferGetWidth(pb);
    hdr.height = (uint32_t)CVPixelBufferGetHeight(pb);
    hdr.pixel_format = (uint32_t)CVPixelBufferGetPixelFormatType(pb);
    hdr.pts_value = pts.value; hdr.pts_timescale = pts.timescale; hdr.pts_flags = pts.flags;
    hdr.dur_value = duration.value; hdr.dur_timescale = duration.timescale; hdr.dur_flags = duration.flags;

    size_t total_px = 0;
    unsigned char *in_buf = NULL;
    if (CVPixelBufferIsPlanar(pb)) {
        size_t pc = CVPixelBufferGetPlaneCount(pb);
        if (pc > 2) pc = 2;
        hdr.plane_count = (uint32_t)pc;
        for (size_t p = 0; p < pc; ++p) {
            size_t pw = CVPixelBufferGetWidthOfPlane(pb, p);
            size_t ph = CVPixelBufferGetHeightOfPlane(pb, p);
            size_t tight = VIMVideoTightPlaneStride(hdr.pixel_format, p, pw);
            size_t sbpr = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
            if (sbpr < tight) tight = sbpr;
            hdr.plane_stride[p] = (uint32_t)tight;
            hdr.plane_height[p] = (uint32_t)ph;
            hdr.plane_bytes[p] = (uint32_t)(tight * ph);
            total_px += hdr.plane_bytes[p];
        }
        in_buf = (unsigned char *)malloc(sizeof(hdr) + total_px);
        if (in_buf) {
            memcpy(in_buf, &hdr, sizeof(hdr));
            size_t pos = sizeof(hdr);
            for (size_t p = 0; p < pc; ++p) {
                const unsigned char *src = (const unsigned char *)CVPixelBufferGetBaseAddressOfPlane(pb, p);
                size_t sbpr = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
                for (uint32_t y = 0; y < hdr.plane_height[p]; ++y) {
                    memcpy(in_buf + pos + y * hdr.plane_stride[p], src + y * sbpr, hdr.plane_stride[p]);
                }
                pos += hdr.plane_bytes[p];
            }
        }
    } else {
        hdr.plane_count = 1;
        size_t bpp = VIMVideoPackedBytesPerPixel(hdr.pixel_format);
        size_t tight = hdr.width * bpp;
        size_t sbpr = CVPixelBufferGetBytesPerRow(pb);
        if (sbpr < tight) tight = sbpr;
        hdr.plane_stride[0] = (uint32_t)tight;
        hdr.plane_height[0] = hdr.height;
        hdr.plane_bytes[0] = (uint32_t)(tight * hdr.height);
        total_px = hdr.plane_bytes[0];
        in_buf = (unsigned char *)malloc(sizeof(hdr) + total_px);
        if (in_buf) {
            memcpy(in_buf, &hdr, sizeof(hdr));
            const unsigned char *src = (const unsigned char *)CVPixelBufferGetBaseAddress(pb);
            for (uint32_t y = 0; y < hdr.height; ++y) {
                memcpy(in_buf + sizeof(hdr) + y * tight, src + y * sbpr, tight);
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

    if (!in_buf) return memFullErr;

    struct VIMVideoReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_ENC_ENCODE;
    req.args[0] = st->host_id;
    req.args[1] = (uint64_t)force_kf;
    req.payload_bytes = (uint32_t)(sizeof(hdr) + total_px);

    struct VIMVideoResp resp;
    unsigned char *out_data = NULL;
    VIMVidCall(&st->conn, &req, in_buf, &resp, &out_data);
    free(in_buf);

    if (resp.status == noErr && resp.results[0] > 0 && out_data) {
        VIMEncEmitPayload(st, sourceFrame, (uint32_t)resp.results[0], out_data, resp.payload_bytes);
    } else if (resp.status != noErr) {
        vim_vt_spi.VTEncoderSessionEmitEncodedFrame(st->session, sourceFrame, resp.status, 0, NULL);
    }
    free(out_data);
    return resp.status;
}

static OSStatus VIMEncCompleteFrames(VTVideoEncoderRef enc, CMTime completeUntilPTS)
{
    CMBaseObjectRef base = vim_vt_spi.VTVideoEncoderGetCMBaseObject(enc);
    struct VIMEncStorage *st = (struct VIMEncStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(base);
    if (!st || !st->host_id) return noErr;

    struct VIMVideoReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_ENC_COMPLETE;
    req.args[0] = st->host_id;
    req.args[1] = CMTIME_IS_VALID(completeUntilPTS) ? 1 : 0;
    req.args[2] = (uint64_t)completeUntilPTS.value;
    req.args[3] = (uint64_t)(uint32_t)completeUntilPTS.timescale;
    req.args[4] = (uint64_t)completeUntilPTS.flags;

    struct VIMVideoResp resp;
    unsigned char *out_data = NULL;
    VIMVidCall(&st->conn, &req, NULL, &resp, &out_data);
    if (resp.status == noErr && resp.results[0] > 0 && out_data) {
        VIMEncEmitPayload(st, NULL, (uint32_t)resp.results[0], out_data, resp.payload_bytes);
    }
    free(out_data);
    return resp.status;
}

static OSStatus VIMEncCopySupportedProps(VTVideoEncoderRef enc, CFDictionaryRef *outDict)
{
    (void)enc;
    if (!outDict) return paramErr;
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 8, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef rw = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(rw, CFSTR("ReadWriteStatus"), CFSTR("ReadWrite"));
    CFDictionarySetValue(d, CFSTR("AverageBitRate"), rw);
    CFDictionarySetValue(d, CFSTR("Quality"), rw);
    CFDictionarySetValue(d, CFSTR("RealTime"), rw);
    CFDictionarySetValue(d, CFSTR("MaxKeyFrameInterval"), rw);
    CFDictionarySetValue(d, CFSTR("AllowFrameReordering"), rw);
    CFDictionarySetValue(d, CFSTR("ExpectedFrameRate"), rw);
    CFDictionarySetValue(d, CFSTR("ProfileLevel"), rw);
    CFRelease(rw);
    CFMutableDictionaryRef ro = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(ro, CFSTR("ReadWriteStatus"), CFSTR("ReadOnly"));
    CFDictionarySetValue(d, CFSTR("UsingHardwareAcceleratedVideoEncoder"), ro);
    CFDictionarySetValue(d, CFSTR("HardwareAccelerated"), ro);
    CFRelease(ro);
    *outDict = d;
    return noErr;
}

static const struct VIMCMBaseVTable vim_enc_base_vt = {
    .version = 1,
    .derivedStorageSize = sizeof(struct VIMEncStorage),
    .finalize = VIMEncFinalize,
    .copyDebugDescription = VIMEncCopyDebugDesc,
    .copyProperty = VIMEncCopyProperty,
    .setProperty = VIMEncSetProperty,
};

static const struct VIMVTEncoderVTable vim_enc_vt = {
    .version = 1,
    .startSession = VIMEncStartSession,
    .encodeFrame = VIMEncEncodeFrame,
    .completeFrames = VIMEncCompleteFrames,
    .copySupportedPropertyDictionary = VIMEncCopySupportedProps,
};

static const struct VIMCMBaseClass vim_enc_class = {
    .version = 0,
    .baseVTable = &vim_enc_base_vt,
    .derivedVTable = &vim_enc_vt,
};

static OSStatus VIMEncCreateCommon(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoEncoderRef *outEnc)
{
    pthread_once(&vim_vt_spi_once, VIMVTLoadSPI);
    if (!vim_vt_spi.ready || !outEnc) return kVTCouldNotFindVideoEncoderErr;

    struct VIMVidConn conn;
    if (VIMVidConnOpen(&conn) != 0) return kVTCouldNotFindVideoEncoderErr;

    CFTypeRef obj = NULL;
    OSStatus os = vim_vt_spi.CMDerivedObjectCreate(alloc, &vim_enc_class, vim_vt_spi.VTVideoEncoderGetClassID(), &obj);
    if (os != noErr || !obj) {
        VIMVidConnClose(&conn);
        return os ? os : memFullErr;
    }
    struct VIMEncStorage *st = (struct VIMEncStorage *)vim_vt_spi.CMBaseObjectGetDerivedStorage(obj);
    memset(st, 0, sizeof(*st));
    st->codec_type = codec;
    st->conn = conn;
    pthread_mutex_init(&st->conn.lock, NULL);
    *outEnc = obj;
    return noErr;
}

VIM_VID_EXPORT OSStatus VIMVTEncoderH264CreateInstance(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoEncoderRef *outEnc)
{ return VIMEncCreateCommon(codec ? codec : kCMVideoCodecType_H264, alloc, outEnc); }

VIM_VID_EXPORT OSStatus VIMVTEncoderHEVCCreateInstance(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoEncoderRef *outEnc)
{ return VIMEncCreateCommon(codec ? codec : kCMVideoCodecType_HEVC, alloc, outEnc); }

VIM_VID_EXPORT OSStatus VIMVTEncoderProResCreateInstance(CMVideoCodecType codec, CFAllocatorRef alloc, VTVideoEncoderRef *outEnc)
{ return VIMEncCreateCommon(codec ? codec : kCMVideoCodecType_AppleProRes422, alloc, outEnc); }

/* VTRegisterVideoDecoderWithInfo creates a mutable copy of our info dictionary
 * and calls CFDictionarySetValue(copy, kVTVideoDecoder_AllowSandboxedDecode,
 * kCFBooleanFalse), which prevents sandboxed apps and App Extensions
 * (WallpaperVideoExtension, Safari WebContent, QuickTime, Photos, etc.) from
 * delegating our hardware decoder over XPC to VTDecoderXPCService.
 * CFDictionaryCreateMutableCopy preserves custom CFDictionaryValueCallBacks, so
 * a retain callback that promotes kCFBooleanFalse -> kCFBooleanTrue allows
 * VTSelectAndCreateVideoDecoderInstanceInternal to route sandboxed clients to
 * VTDecoderXPCService (where our SHM transport has full RW access) using only
 * public CoreFoundation + VideoToolbox APIs. */
static const void *VIMAllowSandboxRetain(CFAllocatorRef alloc, const void *val)
{
    (void)alloc;
    if (val == kCFBooleanFalse) return CFRetain(kCFBooleanTrue);
    return val ? CFRetain(val) : NULL;
}

static int VIMDarwinMajorVersion(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    char rel[64];
    size_t len = sizeof(rel);
    if (sysctlbyname("kern.osrelease", rel, &len, NULL, 0) == 0) {
        cached = atoi(rel);
    } else {
        cached = 0;
    }
    return cached;
}

static uint64_t VIMQueryMetalGPURegistryID(void)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMasterPortDefault,
                                                   IOServiceMatching("AppleParavirtAccelerator"));
    if (!svc) {
        svc = IOServiceGetMatchingService(kIOMasterPortDefault,
                                          IOServiceMatching("IOAccelerator"));
    }
    if (!svc) return 0;
    uint64_t reg_id = 0;
    IORegistryEntryGetRegistryEntryID(svc, &reg_id);
    IOObjectRelease(svc);
    return reg_id;
}

VIM_VID_EXPORT void VIMRegisterHardwareVideoCodecs(void)
{
    static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;
    static int registered = 0;
    pthread_mutex_lock(&reg_lock);
    if (registered) {
        pthread_mutex_unlock(&reg_lock);
        return;
    }

    const char *disable = getenv("VIM_PASSTHROUGH_VIDEO_DISABLE");
    if (disable && strcmp(disable, "1") == 0) {
        pthread_mutex_unlock(&reg_lock);
        return;
    }

    uint64_t caps = 0;
    if (VIMVidReadCachedCaps(&caps) != 0) {
        struct VIMVidConn probe;
        if (VIMVidConnOpen(&probe) != 0) {
            pthread_mutex_unlock(&reg_lock);
            return;
        }
        caps = probe.host_caps;
        VIMVidConnClose(&probe);
    }

    void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_LOCAL);
    if (!vt) {
        pthread_mutex_unlock(&reg_lock);
        return;
    }

    OSStatus (*regDec)(CMVideoCodecType, CFDictionaryRef, void *) = dlsym(vt, "VTRegisterVideoDecoderWithInfo");
    OSStatus (*regEnc)(CMVideoCodecType, CFDictionaryRef, void *) = dlsym(vt, "VTRegisterVideoEncoderWithInfo");

    CFStringRef *kDecHW = (CFStringRef *)dlsym(vt, "kVTVideoDecoder_IsHardwareAccelerated");
    CFStringRef *kDecPref = (CFStringRef *)dlsym(vt, "kVTVideoDecoder_IsPreferredInternalPlugin");
    CFStringRef *kEncHW = (CFStringRef *)dlsym(vt, "kVTVideoEncoder_IsHardwareAccelerated");

    int32_t rating = 1000;
    CFNumberRef n_rating = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rating);

    if (regDec) {
        /* Inside VTDecoderXPCService / VTEncoderXPCService, our decoder runs
         * in-process over SHM. Inside all client apps/extensions (both sandboxed
         * like WallpaperVideoExtension / Safari WebContent and unsandboxed like
         * QuickTime / AVPlayer), use VIMAllowSandboxRetain so VideoToolbox stores
         * VTAllowSandboxedDecode = true and delegates sandboxed XPC requests
         * (VMC2 / AVSampleBufferVideoRenderer) to VTDecoderXPCService with our
         * deterministic DecoderID.
         *
         * On a brand-new cold VTDecoderXPCService, vtCopyCodecList copies the
         * built-in 34-codec list BEFORE calling MTLCopyAllDevicesWithObserver
         * (which loads AppleParavirtGPUMetal.bundle -> VIMHardwareVideo.dylib).
         * Registering two distinct CMClassImplementationIDs (rating 1001 and 1000)
         * ensures that Candidate #1 warms up VTDecoderXPCService and Candidate #2
         * immediately succeeds in hardware on the very same VTDecompressionSessionCreate
         * call, with zero warmup thread and zero software fallback. */
        int darwin_major = VIMDarwinMajorVersion();
        int is_vt_xpc = 0;
#if defined(__x86_64__)
        const char *prog = getprogname();
        is_vt_xpc = (prog && (strcmp(prog, "VTDecoderXPCService") == 0 ||
                              strcmp(prog, "VTEncoderXPCService") == 0));
#endif
        /* macOS 12+ (Darwin >= 21) uses VTDecoderXPCService for VMC2 / sandboxed
         * clients (WallpaperVideoExtension, Safari WebContent), so register two
         * XPC-routable passes (1002, 1001) for cold-XPC warmup plus a direct
         * in-process Hypercall v3 safety net (1000).
         * macOS <= 11 (Big Sur / Darwin 20 and older) rejects dynamically
         * registered XPC codecs with kVTInvalidSessionErr (-12903), whereas
         * direct in-process Hypercall v3 succeeds in both unsandboxed and strict
         * App Sandbox processes with zero XPC overhead. */
        int pass_start = (darwin_major >= 21) ? 0 : 2;
        int pass_end = (darwin_major >= 21 && is_vt_xpc) ? 2 : 3;
        static const int32_t kDecRatings[3] = { 1002, 1001, 1000 };
        uint64_t gpu_reg_id = VIMQueryMetalGPURegistryID();
        CFNumberRef n_gpu = NULL;
        if (gpu_reg_id != 0) {
            int64_t rid_s64 = (int64_t)gpu_reg_id;
            n_gpu = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &rid_s64);
        }
        for (int pass = pass_start; pass < pass_end; ++pass) {
            int use_xpc_pass = (pass < 2);
            CFDictionaryValueCallBacks dec_val_cbs = kCFTypeDictionaryValueCallBacks;
            if (use_xpc_pass && !is_vt_xpc) {
                dec_val_cbs.retain = VIMAllowSandboxRetain;
            }
            int32_t pass_rating = kDecRatings[pass];
            CFNumberRef n_pass_rating = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pass_rating);
            CFMutableDictionaryRef dinfo = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 16, &kCFTypeDictionaryKeyCallBacks, &dec_val_cbs);
            CFDictionarySetValue(dinfo, kDecHW ? *kDecHW : CFSTR("VTIsHardwareAccelerated"), kCFBooleanTrue);
            CFDictionarySetValue(dinfo, CFSTR("HardwareAccelerated"), kCFBooleanTrue);
            CFDictionarySetValue(dinfo, CFSTR("IsHardwareAccelerated"), kCFBooleanTrue);
            CFDictionarySetValue(dinfo, CFSTR("VTIsHardwareAccelerated"), kCFBooleanTrue);
            if (use_xpc_pass) {
                CFDictionarySetValue(dinfo, CFSTR("VTIsParavirtualized"), kCFBooleanTrue);
                CFDictionarySetValue(dinfo, kDecPref ? *kDecPref : CFSTR("IsPreferredInternalPlugin"), kCFBooleanTrue);
            }
            CFDictionarySetValue(dinfo, CFSTR("VTRating"), n_pass_rating);
            CFDictionarySetValue(dinfo, CFSTR("PerformanceRating"), n_pass_rating);
            if (n_gpu && use_xpc_pass) {
                CFDictionarySetValue(dinfo, CFSTR("VTDecoderMetalRegistryID"), n_gpu);
            }
            if (caps & VIM_VID_CAP_H264_DEC) {
                static const CFStringRef h264_ids[3] = {
                    CFSTR("com.virtualintelmac.videodecoder.h264"),
                    CFSTR("com.virtualintelmac.videodecoder.h264.hw"),
                    CFSTR("com.virtualintelmac.videodecoder.h264.direct"),
                };
                CFDictionarySetValue(dinfo, CFSTR("CMClassImplementationID"), h264_ids[pass]);
                CFDictionarySetValue(dinfo, CFSTR("DecoderID"), h264_ids[pass]);
                regDec(kCMVideoCodecType_H264, dinfo, (void *)VIMVTDecoderH264CreateInstance);
            }
            if (caps & VIM_VID_CAP_HEVC_DEC) {
                /* Advertise HEVC Main (1), Main 10 (2), Main Still (3), and RExt (4) up to Level 6.2 (186),
                 * matching Apple Silicon's IOAVDHEVCDecodeCapabilities so VideoToolbox selects our HW decoder
                 * for 10-bit 4K HEVC streams (including macOS animated wallpapers, Safari HDR, QuickTime)
                 * instead of falling back to software VCPHEVC. */
                static const CFStringRef hevc_ids[3] = {
                    CFSTR("com.virtualintelmac.videodecoder.hevc"),
                    CFSTR("com.virtualintelmac.videodecoder.hevc.hw"),
                    CFSTR("com.virtualintelmac.videodecoder.hevc.direct"),
                };
                CFMutableDictionaryRef hevc_info = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 16, dinfo);
                CFDictionarySetValue(hevc_info, CFSTR("CMClassImplementationID"), hevc_ids[pass]);
                CFDictionarySetValue(hevc_info, CFSTR("DecoderID"), hevc_ids[pass]);
                int32_t profiles[4] = { 1, 2, 3, 4 };
                int32_t max_level = 186;
                CFNumberRef n_level = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &max_level);
                CFMutableArrayRef parray = CFArrayCreateMutable(kCFAllocatorDefault, 4, &kCFTypeArrayCallBacks);
                CFMutableDictionaryRef pdetails = CFDictionaryCreateMutable(
                    kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFMutableDictionaryRef pentry = CFDictionaryCreateMutable(
                    kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFDictionarySetValue(pentry, CFSTR("VTMaxDecodeLevel"), n_level);
                CFDictionarySetValue(pentry, CFSTR("VTMaxPlaybackLevel"), n_level);
                static const CFStringRef pkeys[4] = { CFSTR("1"), CFSTR("2"), CFSTR("3"), CFSTR("4") };
                int nprof = (caps & VIM_VID_CAP_HEVC_10BIT) ? 4 : 1;
                for (int pi = 0; pi < nprof; ++pi) {
                    CFNumberRef np = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &profiles[pi]);
                    CFArrayAppendValue(parray, np);
                    CFRelease(np);
                    CFDictionarySetValue(pdetails, pkeys[pi], pentry);
                }
                CFDictionarySetValue(hevc_info, CFSTR("VTSupportedProfileArray"), parray);
                CFDictionarySetValue(hevc_info, CFSTR("VTPerProfileDetails"), pdetails);
                CFMutableDictionaryRef dcaps = CFDictionaryCreateMutable(
                    kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFDictionarySetValue(dcaps, CFSTR("VTSupportedProfileArray"), parray);
                CFDictionarySetValue(dcaps, CFSTR("VTPerProfileDetails"), pdetails);
                CFDictionarySetValue(hevc_info, CFSTR("VTDecoderCapabilities"), dcaps);
                regDec(kCMVideoCodecType_HEVC, hevc_info, (void *)VIMVTDecoderHEVCCreateInstance);
#if __LP64__
                if (pass == 2 && darwin_major >= 21) {
                    CFMutableDictionaryRef tile_info = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, hevc_info);
                    if (kDecHW) CFDictionaryRemoveValue(tile_info, *kDecHW);
                    CFDictionaryRemoveValue(tile_info, CFSTR("HardwareAccelerated"));
                    CFDictionaryRemoveValue(tile_info, CFSTR("IsHardwareAccelerated"));
                    CFDictionaryRemoveValue(tile_info, CFSTR("VTIsHardwareAccelerated"));
                    int32_t tile_rating = kDecRatings[pass] - 1;
                    CFNumberRef n_tile_rating = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &tile_rating);
                    CFDictionarySetValue(tile_info, CFSTR("VTRating"), n_tile_rating);
                    CFDictionarySetValue(tile_info, CFSTR("PerformanceRating"), n_tile_rating);
                    CFDictionarySetValue(tile_info, CFSTR("CMClassImplementationID"), CFSTR("com.virtualintelmac.videodecoder.hevc.tile"));
                    CFDictionarySetValue(tile_info, CFSTR("DecoderID"), CFSTR("com.virtualintelmac.videodecoder.hevc.tile"));
                    regDec(kCMVideoCodecType_HEVC, tile_info, (void *)VIMVTDecoderHEVCTileCreateInstance);
                    CFRelease(n_tile_rating);
                    CFRelease(tile_info);
                }
#endif
                CFRelease(dcaps);
                CFRelease(pentry);
                CFRelease(pdetails);
                CFRelease(parray);
                CFRelease(n_level);
                CFRelease(hevc_info);
            }
            if (caps & VIM_VID_CAP_PRORES_DEC) {
                static const CMVideoCodecType pr_codecs[5] = {
                    kCMVideoCodecType_AppleProRes422, kCMVideoCodecType_AppleProRes422LT,
                    kCMVideoCodecType_AppleProRes422Proxy, kCMVideoCodecType_AppleProRes422HQ,
                    kCMVideoCodecType_AppleProRes4444
                };
                static const CFStringRef pr_ids[5][3] = {
                    { CFSTR("com.virtualintelmac.videodecoder.prores422"), CFSTR("com.virtualintelmac.videodecoder.prores422.hw"), CFSTR("com.virtualintelmac.videodecoder.prores422.direct") },
                    { CFSTR("com.virtualintelmac.videodecoder.prores422lt"), CFSTR("com.virtualintelmac.videodecoder.prores422lt.hw"), CFSTR("com.virtualintelmac.videodecoder.prores422lt.direct") },
                    { CFSTR("com.virtualintelmac.videodecoder.prores422proxy"), CFSTR("com.virtualintelmac.videodecoder.prores422proxy.hw"), CFSTR("com.virtualintelmac.videodecoder.prores422proxy.direct") },
                    { CFSTR("com.virtualintelmac.videodecoder.prores422hq"), CFSTR("com.virtualintelmac.videodecoder.prores422hq.hw"), CFSTR("com.virtualintelmac.videodecoder.prores422hq.direct") },
                    { CFSTR("com.virtualintelmac.videodecoder.prores4444"), CFSTR("com.virtualintelmac.videodecoder.prores4444.hw"), CFSTR("com.virtualintelmac.videodecoder.prores4444.direct") },
                };
                for (int pi = 0; pi < 5; ++pi) {
                    CFDictionarySetValue(dinfo, CFSTR("CMClassImplementationID"), pr_ids[pi][pass]);
                    CFDictionarySetValue(dinfo, CFSTR("DecoderID"), pr_ids[pi][pass]);
                    regDec(pr_codecs[pi], dinfo, (void *)VIMVTDecoderProResCreateInstance);
                }
            }
            if (caps & VIM_VID_CAP_VP9_DEC) {
                static const CFStringRef vp9_ids[3] = {
                    CFSTR("com.virtualintelmac.videodecoder.vp9"),
                    CFSTR("com.virtualintelmac.videodecoder.vp9.hw"),
                    CFSTR("com.virtualintelmac.videodecoder.vp9.direct"),
                };
                CFDictionarySetValue(dinfo, CFSTR("CMClassImplementationID"), vp9_ids[pass]);
                CFDictionarySetValue(dinfo, CFSTR("DecoderID"), vp9_ids[pass]);
                regDec(0x76703039u /* 'vp09' */, dinfo, (void *)VIMVTDecoderVP9CreateInstance);
            }
            if (caps & VIM_VID_CAP_AV1_DEC) {
                static const CFStringRef av1_ids[3] = {
                    CFSTR("com.virtualintelmac.videodecoder.av1"),
                    CFSTR("com.virtualintelmac.videodecoder.av1.hw"),
                    CFSTR("com.virtualintelmac.videodecoder.av1.direct"),
                };
                CFDictionarySetValue(dinfo, CFSTR("CMClassImplementationID"), av1_ids[pass]);
                CFDictionarySetValue(dinfo, CFSTR("DecoderID"), av1_ids[pass]);
                regDec(0x61763031u /* 'av01' */, dinfo, (void *)VIMVTDecoderAV1CreateInstance);
            }
            CFRelease(dinfo);
            CFRelease(n_pass_rating);
        }
        if (n_gpu) CFRelease(n_gpu);
    }
    if (regEnc) {
        int darwin_major = VIMDarwinMajorVersion();
        int is_enc_xpc = 0;
#if defined(__x86_64__)
        const char *eprog = getprogname();
        is_enc_xpc = (eprog && (strcmp(eprog, "VTDecoderXPCService") == 0 ||
                                strcmp(eprog, "VTEncoderXPCService") == 0));
#endif
        int pass_start = (darwin_major >= 21) ? 0 : 2;
        int pass_end = (darwin_major >= 21 && is_enc_xpc) ? 2 : 3;
        uint64_t egpu_reg_id = VIMQueryMetalGPURegistryID();
        CFNumberRef en_gpu = NULL;
        if (egpu_reg_id != 0) {
            int64_t erid_s64 = (int64_t)egpu_reg_id;
            en_gpu = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &erid_s64);
        }
        static const int32_t kEncRatings[3] = { 1002, 1001, 1000 };
        for (int pass = pass_start; pass < pass_end; ++pass) {
            int use_xpc_pass = (pass < 2);
            CFDictionaryValueCallBacks enc_val_cbs = kCFTypeDictionaryValueCallBacks;
            if (use_xpc_pass && !is_enc_xpc) {
                enc_val_cbs.retain = VIMAllowSandboxRetain;
            }
            int32_t erating = kEncRatings[pass];
            CFNumberRef n_erating = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &erating);
            CFMutableDictionaryRef einfo = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 16, &kCFTypeDictionaryKeyCallBacks, &enc_val_cbs);
            CFDictionarySetValue(einfo, kEncHW ? *kEncHW : CFSTR("VTIsHardwareAccelerated"), kCFBooleanTrue);
            CFDictionarySetValue(einfo, CFSTR("HardwareAccelerated"), kCFBooleanTrue);
            CFDictionarySetValue(einfo, CFSTR("IsHardwareAccelerated"), kCFBooleanTrue);
            CFDictionarySetValue(einfo, CFSTR("VTIsHardwareAccelerated"), kCFBooleanTrue);
            if (use_xpc_pass) {
                CFDictionarySetValue(einfo, CFSTR("VTIsParavirtualized"), kCFBooleanTrue);
                CFDictionarySetValue(einfo, kDecPref ? *kDecPref : CFSTR("IsPreferredInternalPlugin"), kCFBooleanTrue);
            }
            CFDictionarySetValue(einfo, CFSTR("VTRating"), n_erating);
            CFDictionarySetValue(einfo, CFSTR("PerformanceRating"), n_erating);
            if (en_gpu && use_xpc_pass) {
                CFDictionarySetValue(einfo, CFSTR("VTEncoderMetalRegistryID"), en_gpu);
            }
            if (caps & VIM_VID_CAP_H264_ENC) {
                static const CFStringRef h264_eids[3] = {
                    CFSTR("com.virtualintelmac.videoencoder.h264"),
                    CFSTR("com.virtualintelmac.videoencoder.h264.hw"),
                    CFSTR("com.virtualintelmac.videoencoder.h264.direct"),
                };
                CFDictionarySetValue(einfo, CFSTR("CMClassImplementationID"), h264_eids[pass]);
                CFDictionarySetValue(einfo, CFSTR("CodecName"), CFSTR("H.264"));
                CFDictionarySetValue(einfo, CFSTR("EncoderName"), CFSTR("Apple H.264 (HW)"));
                CFDictionarySetValue(einfo, CFSTR("DisplayName"), CFSTR("Apple H.264 (HW)"));
                CFDictionarySetValue(einfo, CFSTR("EncoderID"), h264_eids[pass]);
                regEnc(kCMVideoCodecType_H264, einfo, (void *)VIMVTEncoderH264CreateInstance);
            }
            if (caps & VIM_VID_CAP_HEVC_ENC) {
                static const CFStringRef hevc_eids[3] = {
                    CFSTR("com.virtualintelmac.videoencoder.hevc"),
                    CFSTR("com.virtualintelmac.videoencoder.hevc.hw"),
                    CFSTR("com.virtualintelmac.videoencoder.hevc.direct"),
                };
                CFDictionarySetValue(einfo, CFSTR("CMClassImplementationID"), hevc_eids[pass]);
                CFDictionarySetValue(einfo, CFSTR("CodecName"), CFSTR("HEVC"));
                CFDictionarySetValue(einfo, CFSTR("EncoderName"), CFSTR("Apple HEVC (HW)"));
                CFDictionarySetValue(einfo, CFSTR("DisplayName"), CFSTR("Apple HEVC (HW)"));
                CFDictionarySetValue(einfo, CFSTR("EncoderID"), hevc_eids[pass]);
                regEnc(kCMVideoCodecType_HEVC, einfo, (void *)VIMVTEncoderHEVCCreateInstance);
            }
            if (caps & VIM_VID_CAP_PRORES_ENC) {
                static const CFStringRef p422_eids[3] = {
                    CFSTR("com.virtualintelmac.videoencoder.prores422"),
                    CFSTR("com.virtualintelmac.videoencoder.prores422.hw"),
                    CFSTR("com.virtualintelmac.videoencoder.prores422.direct"),
                };
                static const CFStringRef phq_eids[3] = {
                    CFSTR("com.virtualintelmac.videoencoder.prores422hq"),
                    CFSTR("com.virtualintelmac.videoencoder.prores422hq.hw"),
                    CFSTR("com.virtualintelmac.videoencoder.prores422hq.direct"),
                };
                static const CFStringRef p4444_eids[3] = {
                    CFSTR("com.virtualintelmac.videoencoder.prores4444"),
                    CFSTR("com.virtualintelmac.videoencoder.prores4444.hw"),
                    CFSTR("com.virtualintelmac.videoencoder.prores4444.direct"),
                };
                CFDictionarySetValue(einfo, CFSTR("CMClassImplementationID"), p422_eids[pass]);
                CFDictionarySetValue(einfo, CFSTR("CodecName"), CFSTR("Apple ProRes 422"));
                CFDictionarySetValue(einfo, CFSTR("EncoderName"), CFSTR("Apple ProRes 422 (HW)"));
                CFDictionarySetValue(einfo, CFSTR("DisplayName"), CFSTR("Apple ProRes 422 (HW)"));
                CFDictionarySetValue(einfo, CFSTR("EncoderID"), p422_eids[pass]);
                regEnc(kCMVideoCodecType_AppleProRes422, einfo, (void *)VIMVTEncoderProResCreateInstance);
                CFDictionarySetValue(einfo, CFSTR("CMClassImplementationID"), phq_eids[pass]);
                CFDictionarySetValue(einfo, CFSTR("CodecName"), CFSTR("Apple ProRes 422 HQ"));
                CFDictionarySetValue(einfo, CFSTR("EncoderName"), CFSTR("Apple ProRes 422 HQ (HW)"));
                CFDictionarySetValue(einfo, CFSTR("DisplayName"), CFSTR("Apple ProRes 422 HQ (HW)"));
                CFDictionarySetValue(einfo, CFSTR("EncoderID"), phq_eids[pass]);
                regEnc(kCMVideoCodecType_AppleProRes422HQ, einfo, (void *)VIMVTEncoderProResCreateInstance);
                CFDictionarySetValue(einfo, CFSTR("CMClassImplementationID"), p4444_eids[pass]);
                CFDictionarySetValue(einfo, CFSTR("CodecName"), CFSTR("Apple ProRes 4444"));
                CFDictionarySetValue(einfo, CFSTR("EncoderName"), CFSTR("Apple ProRes 4444 (HW)"));
                CFDictionarySetValue(einfo, CFSTR("DisplayName"), CFSTR("Apple ProRes 4444 (HW)"));
                CFDictionarySetValue(einfo, CFSTR("EncoderID"), p4444_eids[pass]);
                regEnc(kCMVideoCodecType_AppleProRes4444, einfo, (void *)VIMVTEncoderProResCreateInstance);
            }
            CFRelease(einfo);
            CFRelease(n_erating);
        }
        if (en_gpu) CFRelease(en_gpu);
    }
    CFRelease(n_rating);
    registered = 1;
    pthread_mutex_unlock(&reg_lock);
}

__attribute__((constructor))
static void VIMHardwareVideoAutoRegister(void)
{
    /* With our VideoToolbox shim (10.8-10.14) this constructor runs inside the
     * shim's dlopen, under dyld's loader lock; registering here can deadlock
     * against the App Nap check (see passthrough-video-shim.c). The shim calls
     * VIMRegisterHardwareVideoCodecs itself once the load returns. Without the
     * shim (10.15+), the GPU bundle loads us during VideoToolbox's own codec
     * lookup, which only finds our codecs if we register now. */
    if (dlsym(RTLD_DEFAULT, "VIMVideoToolboxShimRegistersCodecs")) return;
    VIMRegisterHardwareVideoCodecs();
}
