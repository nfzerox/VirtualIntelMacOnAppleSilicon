/* Guest VideoDecodeAcceleration.framework (VDA) Hardware H.264 Decoder.
 * Installed on Mac OS X 10.6.3 Snow Leopard – macOS 10.13 High Sierra so apps
 * using Apple's public VDA API (QuickTime X, FFmpeg, VLC, Plex, Flash, etc.)
 * execute H.264 decoding directly on the host Mac's hardware Media Engine. */

#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "passthrough-video-client.h"

#define VIM_VDA_EXPORT __attribute__((visibility("default")))

enum {
    kVDADecoderNoErr                   = 0,
    kVDADecoderHardwareNotSupportedErr = -12470,
    kVDADecoderFormatNotSupportedErr   = -12471,
    kVDADecoderConfigurationError      = -12472,
    kVDADecoderDecoderFailedErr        = -12473,
    kVDADecoderParamErr                = -12474,
    kVDADecoderAllocationFailedErr     = -12475,
};

enum {
    kVDADecoderDecodeFlags_DontEmitFrame = 1 << 0,
    kVDADecoderFlush_EmitFrames          = 1 << 0,
    kVDAInfoFlags_FrameDropped           = 1 << 0,
};

typedef void (*VDADecoderOutputCallback)(
    void *decompressionOutputRefCon,
    CFDictionaryRef frameInfo,
    OSStatus status,
    uint32_t infoFlags,
    CVImageBufferRef imageBuffer);

VIM_VDA_EXPORT const CFStringRef kVDADecoderConfiguration_Height       = CFSTR("height");
VIM_VDA_EXPORT const CFStringRef kVDADecoderConfiguration_Width        = CFSTR("width");
VIM_VDA_EXPORT const CFStringRef kVDADecoderConfiguration_SourceFormat = CFSTR("format");
VIM_VDA_EXPORT const CFStringRef kVDADecoderConfiguration_avcCData     = CFSTR("avcC");
VIM_VDA_EXPORT const CFStringRef kVDADecoderConfiguration_forceSW      = CFSTR("forceSW");

#define VIM_VDA_PENDING_MAX 64
struct VIMVDAPending {
    CFDictionaryRef frameInfo;
    int64_t seq;
};

struct OpaqueVDADecoder {
    struct VIMVidConn conn;
    uint64_t host_id;
    VDADecoderOutputCallback callback;
    void *refcon;
    int32_t width, height;
    uint32_t pixfmt;
    int64_t next_seq;
    pthread_mutex_t q_lock;
    struct VIMVDAPending pending[VIM_VDA_PENDING_MAX];
    uint32_t pending_count;
};

typedef struct OpaqueVDADecoder *VDADecoder;

static void VIMVDAPushInfo(VDADecoder dec, CFDictionaryRef info, int64_t seq)
{
    pthread_mutex_lock(&dec->q_lock);
    if (dec->pending_count < VIM_VDA_PENDING_MAX) {
        dec->pending[dec->pending_count].frameInfo = info ? (CFDictionaryRef)CFRetain(info) : NULL;
        dec->pending[dec->pending_count].seq = seq;
        dec->pending_count++;
    }
    pthread_mutex_unlock(&dec->q_lock);
}

static CFDictionaryRef VIMVDAPopInfo(VDADecoder dec, int64_t seq)
{
    CFDictionaryRef out = NULL;
    pthread_mutex_lock(&dec->q_lock);
    for (uint32_t i = 0; i < dec->pending_count; ++i) {
        if (dec->pending[i].seq == seq) {
            out = dec->pending[i].frameInfo;
            if (i + 1 < dec->pending_count) {
                memmove(&dec->pending[i], &dec->pending[i + 1],
                        (dec->pending_count - i - 1) * sizeof(dec->pending[0]));
            }
            dec->pending_count--;
            pthread_mutex_unlock(&dec->q_lock);
            return out;
        }
    }
    if (dec->pending_count > 0) {
        out = dec->pending[0].frameInfo;
        if (dec->pending_count > 1) {
            memmove(&dec->pending[0], &dec->pending[1],
                    (dec->pending_count - 1) * sizeof(dec->pending[0]));
        }
        dec->pending_count--;
    }
    pthread_mutex_unlock(&dec->q_lock);
    return out;
}

static void VIMVDAClearPending(VDADecoder dec)
{
    pthread_mutex_lock(&dec->q_lock);
    for (uint32_t i = 0; i < dec->pending_count; ++i) {
        if (dec->pending[i].frameInfo) CFRelease(dec->pending[i].frameInfo);
    }
    dec->pending_count = 0;
    pthread_mutex_unlock(&dec->q_lock);
}

static void VIMVDAEmitBatch(VDADecoder dec, uint32_t count, const unsigned char *data, uint32_t bytes)
{
    size_t pos = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (pos + sizeof(struct VIMVideoDecodedFrameHdr) > bytes) break;
        struct VIMVideoDecodedFrameHdr hdr;
        memcpy(&hdr, data + pos, sizeof(hdr));
        pos += sizeof(hdr);
        size_t px_bytes = 0;
        for (uint32_t p = 0; p < hdr.plane_count && p < 2; ++p) px_bytes += hdr.plane_bytes[p];
        if (pos + px_bytes > bytes) break;

        CVPixelBufferRef pb = VIMVidUnpackPixelBuffer(NULL, &hdr, data + pos, px_bytes);
        pos += px_bytes;

        CFDictionaryRef info = VIMVDAPopInfo(dec, hdr.pts_value);
        if (dec->callback) {
            if (pb) {
                dec->callback(dec->refcon, info, kVDADecoderNoErr, 0, pb);
            } else {
                dec->callback(dec->refcon, info, kVDADecoderAllocationFailedErr, 0, NULL);
            }
        }
        if (pb) CVPixelBufferRelease(pb);
        if (info) CFRelease(info);
    }
}

VIM_VDA_EXPORT OSStatus VDADecoderCreate(
    CFDictionaryRef decoderConfiguration,
    CFDictionaryRef destinationImageBufferAttributes,
    VDADecoderOutputCallback *outputCallback,
    void *decoderOutputCallbackRefcon,
    VDADecoder *decoderOut)
{
    if (!decoderConfiguration || !outputCallback || !decoderOut) return kVDADecoderParamErr;
    *decoderOut = NULL;

    int32_t w = 0, h = 0, src_fmt = 0x61766331; /* 'avc1' */
    CFNumberRef nw = (CFNumberRef)CFDictionaryGetValue(decoderConfiguration, kVDADecoderConfiguration_Width);
    CFNumberRef nh = (CFNumberRef)CFDictionaryGetValue(decoderConfiguration, kVDADecoderConfiguration_Height);
    CFNumberRef nf = (CFNumberRef)CFDictionaryGetValue(decoderConfiguration, kVDADecoderConfiguration_SourceFormat);
    CFDataRef avcc = (CFDataRef)CFDictionaryGetValue(decoderConfiguration, kVDADecoderConfiguration_avcCData);

    if (!nw || !nh || !avcc || CFGetTypeID(avcc) != CFDataGetTypeID()) return kVDADecoderConfigurationError;
    if (!CFNumberGetValue(nw, kCFNumberSInt32Type, &w) || !CFNumberGetValue(nh, kCFNumberSInt32Type, &h)) {
        return kVDADecoderConfigurationError;
    }
    if (nf && CFGetTypeID(nf) == CFNumberGetTypeID()) {
        CFNumberGetValue(nf, kCFNumberSInt32Type, &src_fmt);
    }
    if (src_fmt != 0x61766331 /* 'avc1' */) return kVDADecoderFormatNotSupportedErr;
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return kVDADecoderConfigurationError;

    uint32_t pixfmt = kCVPixelFormatType_422YpCbCr8; /* classic VDA default ('2vuy') */
    if (destinationImageBufferAttributes) {
        CFTypeRef pf_obj = CFDictionaryGetValue(destinationImageBufferAttributes, kCVPixelBufferPixelFormatTypeKey);
        if (pf_obj && CFGetTypeID(pf_obj) == CFNumberGetTypeID()) {
            int32_t req_pf = 0;
            if (CFNumberGetValue((CFNumberRef)pf_obj, kCFNumberSInt32Type, &req_pf) && req_pf) {
                pixfmt = (uint32_t)req_pf;
            }
        } else if (pf_obj && CFGetTypeID(pf_obj) == CFArrayGetTypeID() && CFArrayGetCount((CFArrayRef)pf_obj) > 0) {
            CFTypeRef first = CFArrayGetValueAtIndex((CFArrayRef)pf_obj, 0);
            int32_t req_pf = 0;
            if (first && CFGetTypeID(first) == CFNumberGetTypeID() &&
                CFNumberGetValue((CFNumberRef)first, kCFNumberSInt32Type, &req_pf) && req_pf) {
                pixfmt = (uint32_t)req_pf;
            }
        }
    }

    VDADecoder dec = (VDADecoder)calloc(1, sizeof(*dec));
    if (!dec) return kVDADecoderAllocationFailedErr;

    if (VIMVidConnOpen(&dec->conn) != 0) {
        free(dec);
        return kVDADecoderHardwareNotSupportedErr;
    }

    const unsigned char *ext = CFDataGetBytePtr(avcc);
    size_t ext_len = (size_t)CFDataGetLength(avcc);

    struct VIMVideoReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_CREATE;
    req.args[0] = (uint64_t)(uint32_t)src_fmt;
    req.args[1] = (uint64_t)(uint32_t)w;
    req.args[2] = (uint64_t)(uint32_t)h;
    req.args[3] = (uint64_t)0x61766343u; /* 'avcC' */
    req.args[4] = (uint64_t)pixfmt;
    req.payload_bytes = (uint32_t)ext_len;

    struct VIMVideoResp resp;
    if (VIMVidCall(&dec->conn, &req, ext, &resp, NULL) != 0 || resp.status != 0 || !resp.results[0]) {
        VIMVidConnClose(&dec->conn);
        free(dec);
        return kVDADecoderDecoderFailedErr;
    }

    dec->host_id = resp.results[0];
    /* Apple's VDA ABI passes the function pointer directly cast as VDADecoderOutputCallback * */
    dec->callback = (VDADecoderOutputCallback)(void *)outputCallback;
    dec->refcon = decoderOutputCallbackRefcon;
    dec->width = w;
    dec->height = h;
    dec->pixfmt = pixfmt;
    dec->next_seq = 1;
    pthread_mutex_init(&dec->q_lock, NULL);

    *decoderOut = dec;
    return kVDADecoderNoErr;
}

VIM_VDA_EXPORT OSStatus VDADecoderDecode(
    VDADecoder decoder,
    uint32_t decodeFlags,
    CFTypeRef compressedBuffer,
    CFDictionaryRef frameInfo)
{
    if (!decoder || !decoder->host_id || !compressedBuffer) return kVDADecoderParamErr;
    if (CFGetTypeID(compressedBuffer) != CFDataGetTypeID()) return kVDADecoderParamErr;

    CFDataRef cdata = (CFDataRef)compressedBuffer;
    const unsigned char *bytes = CFDataGetBytePtr(cdata);
    size_t len = (size_t)CFDataGetLength(cdata);
    if (!bytes || len == 0 || len > VIM_VIDEO_MAX_PAYLOAD) return kVDADecoderParamErr;

    int64_t seq = __sync_fetch_and_add(&decoder->next_seq, 1);
    VIMVDAPushInfo(decoder, frameInfo, seq);

    struct VIMVideoReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_DECODE;
    if (decodeFlags & kVDADecoderDecodeFlags_DontEmitFrame) {
        req.flags |= VIM_VID_DEC_FLAG_DONT_EMIT;
    }
    if (VIMVidZeroCopyGPUEnabled(decoder->conn.host_caps)) {
        req.flags |= VIM_VID_DEC_FLAG_GPU_SURFACE;
    }
    req.args[0] = decoder->host_id;
    req.args[1] = (uint64_t)seq;
    req.args[2] = 1000000u; /* timescale */
    req.args[3] = 1u;       /* kCMTimeFlags_Valid */
    req.payload_bytes = (uint32_t)len;

    struct VIMVideoResp resp;
    unsigned char *out_data = NULL;
    VIMVidCall(&decoder->conn, &req, bytes, &resp, &out_data);

    if (resp.status != 0) {
        free(out_data);
        CFDictionaryRef info = VIMVDAPopInfo(decoder, seq);
        if (decoder->callback) {
            decoder->callback(decoder->refcon, info, kVDADecoderDecoderFailedErr, 0, NULL);
        }
        if (info) CFRelease(info);
        return kVDADecoderDecoderFailedErr;
    }

    if (resp.results[0] > 0 && out_data && resp.payload_bytes >= sizeof(struct VIMVideoDecodedFrameHdr)) {
        VIMVDAEmitBatch(decoder, (uint32_t)resp.results[0], out_data, resp.payload_bytes);
    } else if (decodeFlags & kVDADecoderDecodeFlags_DontEmitFrame) {
        CFDictionaryRef info = VIMVDAPopInfo(decoder, seq);
        if (decoder->callback) {
            decoder->callback(decoder->refcon, info, kVDADecoderNoErr, kVDAInfoFlags_FrameDropped, NULL);
        }
        if (info) CFRelease(info);
    }
    free(out_data);
    return kVDADecoderNoErr;
}

VIM_VDA_EXPORT OSStatus VDADecoderFlush(VDADecoder decoder, uint32_t flushFlags)
{
    if (!decoder || !decoder->host_id) return kVDADecoderParamErr;

    struct VIMVideoReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_FLUSH;
    if (VIMVidZeroCopyGPUEnabled(decoder->conn.host_caps)) {
        req.flags |= VIM_VID_DEC_FLAG_GPU_SURFACE;
    }
    req.args[0] = decoder->host_id;
    req.args[1] = (flushFlags & kVDADecoderFlush_EmitFrames) ? 1u : 0u;

    struct VIMVideoResp resp;
    unsigned char *out_data = NULL;
    VIMVidCall(&decoder->conn, &req, NULL, &resp, &out_data);

    if ((flushFlags & kVDADecoderFlush_EmitFrames) && resp.status == 0 &&
        resp.results[0] > 0 && out_data && resp.payload_bytes >= sizeof(struct VIMVideoDecodedFrameHdr)) {
        VIMVDAEmitBatch(decoder, (uint32_t)resp.results[0], out_data, resp.payload_bytes);
    }
    free(out_data);
    VIMVDAClearPending(decoder);
    return (resp.status == 0) ? kVDADecoderNoErr : kVDADecoderDecoderFailedErr;
}

VIM_VDA_EXPORT OSStatus VDADecoderDestroy(VDADecoder decoder)
{
    if (!decoder) return kVDADecoderParamErr;
    if (decoder->host_id && decoder->conn.open) {
        struct VIMVideoReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_VID_OP_DEC_DESTROY;
        req.args[0] = decoder->host_id;
        struct VIMVideoResp resp;
        VIMVidCall(&decoder->conn, &req, NULL, &resp, NULL);
        decoder->host_id = 0;
    }
    VIMVidConnClose(&decoder->conn);
    VIMVDAClearPending(decoder);
    pthread_mutex_destroy(&decoder->q_lock);
    free(decoder);
    return kVDADecoderNoErr;
}
