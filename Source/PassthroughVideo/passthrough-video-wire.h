/* Shared wire protocol for PassthroughVideo (guest <-> host VideoToolbox HW).
 * Used over both:
 *   1. PassthroughOpenGLTransport / VMsvga2 type-2 streams (10.6.3–10.13)
 *      via an initial DGMessage with op == VIM_VIDEO_HELLO.
 *   2. /var/run/vim-video.sock -> virtio-serial org.vim.video (10.14–26)
 *      via multiplexed frames carrying the same VIMVideoHelloHeader / Req / Resp.
 */
#ifndef VIM_PASSTHROUGH_VIDEO_WIRE_H
#define VIM_PASSTHROUGH_VIDEO_WIRE_H

#include <stdint.h>
#include <stddef.h>

#define VIM_VIDEO_HELLO        0x30000u
#define VIM_VIDEO_WIRE_MAGIC   UINT64_C(0x56494D5649443031) /* "VIMVID01" */
#define VIM_VIDEO_WIRE_VERSION 1u
#define VIM_VIDEO_MAX_PAYLOAD  (64u * 1024u * 1024u)

/* Host capability bits returned in VIM_VIDEO_HELLO hresp.results[4] */
#define VIM_VID_CAP_H264_DEC   (UINT64_C(1) << 0)
#define VIM_VID_CAP_H264_ENC   (UINT64_C(1) << 1)
#define VIM_VID_CAP_HEVC_DEC   (UINT64_C(1) << 2)
#define VIM_VID_CAP_HEVC_ENC   (UINT64_C(1) << 3)
#define VIM_VID_CAP_HEVC_10BIT (UINT64_C(1) << 4)
#define VIM_VID_CAP_PRORES_DEC (UINT64_C(1) << 5)
#define VIM_VID_CAP_PRORES_ENC (UINT64_C(1) << 6)
#define VIM_VID_CAP_VP9_DEC    (UINT64_C(1) << 7)
#define VIM_VID_CAP_AV1_DEC    (UINT64_C(1) << 8)
#define VIM_VID_CAP_DEC_QUEUE  (UINT64_C(1) << 9)
#define VIM_VID_CAP_GPU_SURFACE (UINT64_C(1) << 10)

/* Flags in VIMVideoReq.flags for VIM_VID_OP_DEC_DECODE / VIM_VID_OP_DEC_FLUSH */
#define VIM_VID_DEC_FLAG_ASYNC       (1u << 0)
#define VIM_VID_DEC_FLAG_DONT_EMIT   (1u << 1)
#define VIM_VID_DEC_FLAG_GPU_SURFACE (1u << 2) /* omit CPU pixel copy; GPU-resident host IOSurface only */

/* Flags in VIMVideoDecodedFrameHdr.frame_flags */
#define VIM_VID_FRAME_FLAG_GPU_ONLY  (1u << 0)
#define VIM_VID_FRAME_FLAG_DIRECT_PB (1u << 1) /* pixels already DMA'd directly into guest CVPixelBuffer */

/* Multiplexing frame header used over virtio-serial org.vim.video */
#define VIM_VIDEO_MUX_MAGIC    0x564D5831u /* "VMX1" */
enum VIMVideoMuxKind {
    VIM_VID_MUX_OPEN  = 1,
    VIM_VID_MUX_DATA  = 2,
    VIM_VID_MUX_CLOSE = 3,
    VIM_VID_MUX_PING  = 4,
    VIM_VID_MUX_PONG  = 5,
};

struct VIMVideoMuxHdr {
    uint32_t magic;
    uint32_t kind;
    uint32_t channel;
    uint32_t length;
};

struct VIMVideoHelloHeader {
    uint32_t op;
    uint32_t context;
    uint32_t bytes;
    uint32_t flags;
    uint64_t args[16];
};

enum VIMVideoOp {
    VIM_VID_OP_DEC_CREATE  = 1,
    VIM_VID_OP_DEC_DECODE  = 2,
    VIM_VID_OP_DEC_FLUSH   = 3,
    VIM_VID_OP_DEC_DESTROY = 4,
    VIM_VID_OP_SURFACE_RELEASE = 5,

    VIM_VID_OP_ENC_CREATE   = 10,
    VIM_VID_OP_ENC_SET_PROP = 11,
    VIM_VID_OP_ENC_ENCODE   = 12,
    VIM_VID_OP_ENC_COMPLETE = 13,
    VIM_VID_OP_ENC_DESTROY  = 14,
};

enum VIMVideoEncProp {
    VIM_VID_PROP_BITRATE       = 1,
    VIM_VID_PROP_QUALITY       = 2, /* float bits in uint64 */
    VIM_VID_PROP_REALTIME      = 3,
    VIM_VID_PROP_MAX_KEYFRAME  = 4,
    VIM_VID_PROP_REORDERING    = 5,
    VIM_VID_PROP_FPS           = 6,
    VIM_VID_PROP_PROFILE       = 7, /* 1=H264_Base, 2=H264_Main, 3=H264_High, 10=HEVC_Main, 11=HEVC_Main10 */
};

struct VIMVideoReq {
    uint32_t op;
    uint32_t flags;
    uint32_t payload_bytes;
    uint32_t reserved;
    uint64_t args[8];
};

struct VIMVideoResp {
    int32_t status;
    uint32_t payload_bytes;
    uint64_t results[6];
};

/* Header preceding decoded pixel planes in VIM_VID_OP_DEC_DECODE / FLUSH response.
 * When resp.results[0] > 1, multiple [VIMVideoDecodedFrameHdr + plane bytes]
 * records are concatenated back-to-back in the response payload. */
struct VIMVideoDecodedFrameHdr {
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format; /* FourCC: '420v', '420f', 'x420', 'xf20', '2vuy', 'BGRA', etc. */
    uint32_t plane_count;
    uint32_t plane_stride[2];
    uint32_t plane_height[2];
    uint32_t plane_bytes[2];
    int64_t pts_value;
    int32_t pts_timescale;
    uint32_t pts_flags;
    int64_t dur_value;
    int32_t dur_timescale;
    uint32_t dur_flags;
    uint64_t host_surface_token; /* nonzero when backed by a GPU-resident host IOSurface */
    uint32_t frame_flags;        /* VIM_VID_FRAME_FLAG_* */
    uint32_t reserved0;
};
_Static_assert(sizeof(struct VIMVideoDecodedFrameHdr) == 88,
               "VIMVideoDecodedFrameHdr ABI must match across i386/x86_64/arm64");

/* Header preceding each encoded frame in VIM_VID_OP_ENC_ENCODE/COMPLETE response.
 * Followed by ext_bytes (avcC/hvcC atom if >0) then bitstream_bytes (AVCC/HVCC/ProRes). */
struct VIMVideoEncodedFrameHdr {
    uint32_t is_keyframe;
    uint32_t ext_atom_tag;     /* 'avcC' or 'hvcC' when ext_bytes > 0 */
    uint32_t ext_bytes;
    uint32_t bitstream_bytes;
    int64_t pts_value;
    int32_t pts_timescale;
    uint32_t pts_flags;
    int64_t dts_value;
    int32_t dts_timescale;
    uint32_t dts_flags;
    int64_t dur_value;
    int32_t dur_timescale;
    uint32_t dur_flags;
    uint32_t width;
    uint32_t height;
    uint32_t reserved;
    uint32_t reserved2;
};
_Static_assert(sizeof(struct VIMVideoReq) == 80, "VIMVideoReq ABI");
_Static_assert(sizeof(struct VIMVideoResp) == 56, "VIMVideoResp ABI");
_Static_assert(sizeof(struct VIMVideoEncodedFrameHdr) == 80,
               "VIMVideoEncodedFrameHdr ABI must match across i386/x86_64/arm64");

/* Tight row stride helper shared by guest and host for planar and packed formats */
static inline size_t VIMVideoTightPlaneStride(uint32_t pixfmt, size_t plane, size_t plane_width)
{
    /* 10-bit bi-planar YCbCr ('x420', 'xf20', 'x422', 'xf22', 'x444', 'xf44') */
    if (pixfmt == 0x78343230u /* 'x420' */ || pixfmt == 0x78663230u /* 'xf20' */ ||
        pixfmt == 0x78343232u /* 'x422' */ || pixfmt == 0x78663232u /* 'xf22' */ ||
        pixfmt == 0x78343434u /* 'x444' */ || pixfmt == 0x78663434u /* 'xf44' */) {
        return (plane == 0) ? (plane_width * 2) : (plane_width * 4);
    }
    /* 8-bit bi-planar YCbCr ('420v', '420f') */
    return (plane == 0) ? plane_width : (plane_width * 2);
}

static inline size_t VIMVideoPackedBytesPerPixel(uint32_t pixfmt)
{
    switch (pixfmt) {
    case 0x42475241u: /* 'BGRA' */
    case 0x00000020u: /* kCVPixelFormatType_32ARGB */
    case 0x41424752u: /* 'ABGR' */
    case 0x52474241u: /* 'RGBA' */
    case 0x72343038u: /* 'r408' 4:4:4:4 8-bit */
    case 0x76343038u: /* 'v408' */
        return 4;
    case 0x62363461u: /* 'b64a' 16-bit ARGB */
    case 0x79343136u: /* 'y416' 16-bit 4:4:4:4 */
        return 8;
    default:
        return 2; /* '2vuy', 'yuvs', etc. */
    }
}

#endif /* VIM_PASSTHROUGH_VIDEO_WIRE_H */
