/* Host end-to-end test for PassthroughVideo (VIMVideoBridge + passthrough-video-host.c
 * + VDA client ABI). Exercises real host Apple Silicon / Intel Media Engine hardware
 * H.264, HEVC 8-bit, HEVC 10-bit (x420), ProRes 422, B-frame flush, and mux framing. */
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#import "../VirtualIntelMac/VIMVideoBridge.h"
#include "../PassthroughVideo/passthrough-video-wire.h"

static int WriteAll(int fd, const void *buf, size_t n) {
    const unsigned char *p = (const unsigned char *)buf;
    while (n > 0) {
        ssize_t w = send(fd, p, n, 0);
        if (w <= 0) return -1;
        p += (size_t)w; n -= (size_t)w;
    }
    return 0;
}
static int ReadAll(int fd, void *buf, size_t n) {
    unsigned char *p = (unsigned char *)buf;
    while (n > 0) {
        ssize_t r = recv(fd, p, n, 0);
        if (r <= 0) return -1;
        p += (size_t)r; n -= (size_t)r;
    }
    return 0;
}
static int MuxSend(int fd, uint32_t kind, uint32_t ch, const void *a, size_t alen, const void *b, size_t blen) {
    struct VIMVideoMuxHdr m = { VIM_VIDEO_MUX_MAGIC, kind, ch, (uint32_t)(alen + blen) };
    if (WriteAll(fd, &m, sizeof(m))) return -1;
    if (alen && WriteAll(fd, a, alen)) return -1;
    if (blen && WriteAll(fd, b, blen)) return -1;
    return 0;
}
static int MuxRecvResp(int fd, uint32_t expect_ch, struct VIMVideoResp *resp, unsigned char **out) {
    *out = NULL;
    struct VIMVideoMuxHdr m;
    if (ReadAll(fd, &m, sizeof(m)) || m.magic != VIM_VIDEO_MUX_MAGIC || m.kind != VIM_VID_MUX_DATA || m.channel != expect_ch) return -1;
    if (m.length < sizeof(*resp)) return -1;
    if (ReadAll(fd, resp, sizeof(*resp))) return -1;
    size_t rem = m.length - sizeof(*resp);
    if (rem != resp->payload_bytes) return -1;
    if (rem > 0) {
        *out = (unsigned char *)malloc(rem);
        if (!*out || ReadAll(fd, *out, rem)) { free(*out); *out = NULL; return -1; }
    }
    return 0;
}
static int CallReq(int fd, uint32_t ch, const struct VIMVideoReq *req, const void *in, struct VIMVideoResp *resp, unsigned char **out) {
    if (MuxSend(fd, VIM_VID_MUX_DATA, ch, req, sizeof(*req), in, req->payload_bytes)) return -1;
    return MuxRecvResp(fd, ch, resp, out);
}

static int TestCodecRoundTrip(int fd, uint32_t ch, const char *name, uint32_t codec, uint32_t ext_tag,
                              uint32_t pixfmt, uint32_t profile_id, int reordering) {
    const uint32_t W = 320, H = 240;
    struct VIMVideoReq req;
    struct VIMVideoResp resp;
    unsigned char *out = NULL;

    /* 1. Create Encoder */
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_ENC_CREATE;
    req.args[0] = codec; req.args[1] = W; req.args[2] = H; req.args[3] = pixfmt;
    if (CallReq(fd, ch, &req, NULL, &resp, &out) || resp.status != 0 || !resp.results[0]) {
        fprintf(stderr, "FAIL %s enc create status=%d\n", name, resp.status); free(out); return 1;
    }
    uint64_t enc_id = resp.results[0];
    uint64_t enc_hw = resp.results[1];
    free(out);

    if (profile_id) {
        memset(&req, 0, sizeof(req));
        req.op = VIM_VID_OP_ENC_SET_PROP;
        req.args[0] = enc_id; req.args[1] = VIM_VID_PROP_PROFILE; req.args[2] = profile_id;
        CallReq(fd, ch, &req, NULL, &resp, &out); free(out);
    }
    if (reordering) {
        memset(&req, 0, sizeof(req));
        req.op = VIM_VID_OP_ENC_SET_PROP;
        req.args[0] = enc_id; req.args[1] = VIM_VID_PROP_REORDERING; req.args[2] = 1;
        CallReq(fd, ch, &req, NULL, &resp, &out); free(out);
    }

    /* Build synthetic pixel frame */
    struct VIMVideoDecodedFrameHdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.width = W; hdr.height = H; hdr.pixel_format = pixfmt;
    size_t px_bytes = 0;
    if (pixfmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || pixfmt == 0x78343230u) {
        hdr.plane_count = 2;
        hdr.plane_stride[0] = (uint32_t)VIMVideoTightPlaneStride(pixfmt, 0, W);
        hdr.plane_height[0] = H;
        hdr.plane_bytes[0] = hdr.plane_stride[0] * H;
        hdr.plane_stride[1] = (uint32_t)VIMVideoTightPlaneStride(pixfmt, 1, W / 2);
        hdr.plane_height[1] = H / 2;
        hdr.plane_bytes[1] = hdr.plane_stride[1] * (H / 2);
        px_bytes = hdr.plane_bytes[0] + hdr.plane_bytes[1];
    } else {
        hdr.plane_count = 1;
        hdr.plane_stride[0] = (uint32_t)(W * VIMVideoPackedBytesPerPixel(pixfmt));
        hdr.plane_height[0] = H;
        hdr.plane_bytes[0] = hdr.plane_stride[0] * H;
        px_bytes = hdr.plane_bytes[0];
    }
    unsigned char *frame_buf = (unsigned char *)calloc(1, sizeof(hdr) + px_bytes);
    memset(frame_buf + sizeof(hdr), 0x80, px_bytes);

    unsigned char *saved_ext = NULL; uint32_t saved_ext_len = 0;
    unsigned char *saved_bs[4] = {0}; uint32_t saved_bs_len[4] = {0};
    int encoded_cnt = 0;

    for (int f = 0; f < 4; ++f) {
        hdr.pts_value = f * 3000; hdr.pts_timescale = 90000; hdr.pts_flags = 1;
        hdr.dur_value = 3000; hdr.dur_timescale = 90000; hdr.dur_flags = 1;
        memcpy(frame_buf, &hdr, sizeof(hdr));
        memset(&req, 0, sizeof(req));
        req.op = VIM_VID_OP_ENC_ENCODE;
        req.args[0] = enc_id; req.args[1] = (f == 0) ? 1 : 0;
        req.payload_bytes = (uint32_t)(sizeof(hdr) + px_bytes);
        if (CallReq(fd, ch, &req, frame_buf, &resp, &out) || resp.status != 0) {
            fprintf(stderr, "FAIL %s enc frame %d status=%d\n", name, f, resp.status); free(out); free(frame_buf); return 1;
        }
        size_t pos = 0;
        for (uint64_t i = 0; i < resp.results[0] && encoded_cnt < 4; ++i) {
            struct VIMVideoEncodedFrameHdr eh; memcpy(&eh, out + pos, sizeof(eh)); pos += sizeof(eh);
            if (eh.ext_bytes && !saved_ext) { saved_ext = malloc(eh.ext_bytes); memcpy(saved_ext, out + pos, eh.ext_bytes); saved_ext_len = eh.ext_bytes; }
            pos += eh.ext_bytes;
            saved_bs[encoded_cnt] = malloc(eh.bitstream_bytes);
            memcpy(saved_bs[encoded_cnt], out + pos, eh.bitstream_bytes);
            saved_bs_len[encoded_cnt] = eh.bitstream_bytes;
            pos += eh.bitstream_bytes;
            encoded_cnt++;
        }
        free(out);
    }
    /* Complete encoder */
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_ENC_COMPLETE; req.args[0] = enc_id;
    CallReq(fd, ch, &req, NULL, &resp, &out);
    if (resp.status == 0 && resp.results[0] > 0 && out) {
        size_t pos = 0;
        for (uint64_t i = 0; i < resp.results[0] && encoded_cnt < 4; ++i) {
            struct VIMVideoEncodedFrameHdr eh; memcpy(&eh, out + pos, sizeof(eh)); pos += sizeof(eh);
            if (eh.ext_bytes && !saved_ext) { saved_ext = malloc(eh.ext_bytes); memcpy(saved_ext, out + pos, eh.ext_bytes); saved_ext_len = eh.ext_bytes; }
            pos += eh.ext_bytes;
            saved_bs[encoded_cnt] = malloc(eh.bitstream_bytes);
            memcpy(saved_bs[encoded_cnt], out + pos, eh.bitstream_bytes);
            saved_bs_len[encoded_cnt] = eh.bitstream_bytes;
            pos += eh.bitstream_bytes;
            encoded_cnt++;
        }
    }
    free(out);
    memset(&req, 0, sizeof(req)); req.op = VIM_VID_OP_ENC_DESTROY; req.args[0] = enc_id;
    CallReq(fd, ch, &req, NULL, &resp, &out); free(out);
    free(frame_buf);

    if (encoded_cnt < 4) {
        fprintf(stderr, "FAIL %s expected 4 encoded frames, got %d\n", name, encoded_cnt);
        return 1;
    }

    /* 2. Decode all 4 frames back */
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_CREATE;
    req.args[0] = codec; req.args[1] = W; req.args[2] = H; req.args[3] = ext_tag; req.args[4] = pixfmt;
    req.payload_bytes = saved_ext_len;
    if (CallReq(fd, ch, &req, saved_ext, &resp, &out) || resp.status != 0 || !resp.results[0]) {
        fprintf(stderr, "FAIL %s dec create status=%d\n", name, resp.status); free(out); return 1;
    }
    uint64_t dec_id = resp.results[0];
    uint64_t dec_hw = resp.results[1];
    free(out);

    int decoded_cnt = 0;
    for (int f = 0; f < 4; ++f) {
        memset(&req, 0, sizeof(req));
        req.op = VIM_VID_OP_DEC_DECODE;
        req.args[0] = dec_id; req.args[1] = f * 3000; req.args[2] = 90000; req.args[3] = 1;
        req.payload_bytes = saved_bs_len[f];
        if (CallReq(fd, ch, &req, saved_bs[f], &resp, &out) || resp.status != 0) {
            fprintf(stderr, "FAIL %s dec frame %d status=%d\n", name, f, resp.status); free(out); return 1;
        }
        decoded_cnt += (int)resp.results[0];
        free(out);
    }
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_FLUSH; req.args[0] = dec_id; req.args[1] = 1;
    CallReq(fd, ch, &req, NULL, &resp, &out);
    decoded_cnt += (int)resp.results[0];
    free(out);

    memset(&req, 0, sizeof(req)); req.op = VIM_VID_OP_DEC_DESTROY; req.args[0] = dec_id;
    CallReq(fd, ch, &req, NULL, &resp, &out); free(out);
    free(saved_ext);
    for (int f = 0; f < 4; ++f) free(saved_bs[f]);

    if (decoded_cnt < 4) {
        fprintf(stderr, "FAIL %s expected 4 decoded frames, got %d\n", name, decoded_cnt);
        return 1;
    }
    printf("PASS %s: encoded=%d (hw=%llu) decoded=%d (hw=%llu) pixfmt=0x%08x\n",
           name, encoded_cnt, enc_hw, decoded_cnt, dec_hw, pixfmt);
    return 0;
}

int main(void) {
    @autoreleasepool {
        char sock_path[] = "/tmp/vim-vid-test-XXXXXX";
        int tmp = mkstemp(sock_path); if (tmp >= 0) close(tmp);
        unlink(sock_path);

        int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un addr = { .sun_family = AF_UNIX };
        strlcpy(addr.sun_path, sock_path, sizeof(addr.sun_path));
        if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) || listen(lfd, 2)) {
            perror("bind/listen"); return 1;
        }

        VIMVideoBridge *bridge = [VIMVideoBridge new];
        NSError *err = nil;
        if (![bridge startWithSocketPath:@(sock_path) error:&err]) {
            fprintf(stderr, "FAIL bridge start: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        int peer = accept(lfd, NULL, NULL);
        close(lfd);
        if (peer < 0) { perror("accept"); return 1; }

        uint32_t ch = 1;
        MuxSend(peer, VIM_VID_MUX_OPEN, ch, NULL, 0, NULL, 0);
        struct VIMVideoHelloHeader hello;
        memset(&hello, 0, sizeof(hello));
        hello.op = VIM_VIDEO_HELLO;
        hello.args[0] = VIM_VIDEO_WIRE_MAGIC;
        hello.args[1] = VIM_VIDEO_WIRE_VERSION;
        MuxSend(peer, VIM_VID_MUX_DATA, ch, &hello, sizeof(hello), NULL, 0);

        struct VIMVideoResp hresp; unsigned char *out = NULL;
        if (MuxRecvResp(peer, ch, &hresp, &out) || hresp.status != 0) {
            fprintf(stderr, "FAIL hello status=%d\n", hresp.status); return 1;
        }
        free(out);
        uint64_t caps = hresp.results[4];
        printf("PASS hello: caps=0x%llx (h264=%d hevc=%d 10bit=%d prores_dec=%d prores_enc=%d vp9=%d av1=%d)\n",
               caps,
               !!(caps & VIM_VID_CAP_H264_DEC), !!(caps & VIM_VID_CAP_HEVC_DEC),
               !!(caps & VIM_VID_CAP_HEVC_10BIT), !!(caps & VIM_VID_CAP_PRORES_DEC),
               !!(caps & VIM_VID_CAP_PRORES_ENC), !!(caps & VIM_VID_CAP_VP9_DEC),
               !!(caps & VIM_VID_CAP_AV1_DEC));

        int fails = 0;
        fails += TestCodecRoundTrip(peer, ch, "H.264 8-bit + B-frames", kCMVideoCodecType_H264, 'avcC',
                                    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 3, 1);
        if (caps & VIM_VID_CAP_HEVC_ENC) {
            fails += TestCodecRoundTrip(peer, ch, "HEVC 8-bit", kCMVideoCodecType_HEVC, 'hvcC',
                                        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 10, 0);
        }
        if (caps & VIM_VID_CAP_HEVC_10BIT) {
            fails += TestCodecRoundTrip(peer, ch, "HEVC 10-bit (x420)", kCMVideoCodecType_HEVC, 'hvcC',
                                        0x78343230u, 11, 0);
        }
        if (caps & VIM_VID_CAP_PRORES_ENC) {
            fails += TestCodecRoundTrip(peer, ch, "ProRes 422 (apcn)", kCMVideoCodecType_AppleProRes422, 0,
                                        kCVPixelFormatType_422YpCbCr8, 0, 0);
        }

        MuxSend(peer, VIM_VID_MUX_CLOSE, ch, NULL, 0, NULL, 0);
        close(peer);
        [bridge stop];
        unlink(sock_path);
        printf("PassthroughVideo E2E failures=%d\n", fails);
        return fails ? 1 : 0;
    }
}
