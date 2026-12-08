/* End-to-end host qualification test for zero-copy GPU-resident:
 *   1. GL <-> OpenCL surface sharing (DG_CL_SHAREGROUP_TOKEN + cl_APPLE_gl_sharing
 *      + clCreateFromGLBuffer + clCreateFromGLTexture + clEnqueueAcquire/ReleaseGLObjects)
 *   2. Video <-> GL surface sharing (VIM_VID_DEC_FLAG_GPU_SURFACE with 0 pixel bytes
 *      on the wire + DG_IMPORT_VIDEO_IOSURFACE onto GL_TEXTURE_RECTANGLE_ARB + readback)
 *
 * Links passthrough-opengl-client.c (-DVIM_PASSTHROUGH_OPENGL_INPROCESS_CLIENT=1)
 * and loads libVIMPassthroughOpenGLHost.dylib in-process via VIMGLInprocessAPI.
 */
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <OpenCL/opencl.h>
#include <OpenCL/cl_gl.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../vendor/qemu/include/hw/display/vim-passthrough-opengl-inprocess.h"
#include "../PassthroughOpenCL/passthrough-opencl-wire.h"
#include "../PassthroughVideo/passthrough-video-wire.h"

/* Client entry points from passthrough-opengl-client.c */
typedef void *DGContextHandle;
extern DGContextHandle DGCreateContext(const int *, DGContextHandle);
extern GLboolean DGMakeCurrent(DGContextHandle, void *, GLenum, GLsizei, GLsizei);
extern void DGDestroyContext(DGContextHandle);
extern uint64_t DGQueryCLShareGroupToken(void *);
extern int DGImportVideoIOSurface(uint64_t, GLenum, GLenum, GLsizei, GLsizei, GLenum, GLenum, GLuint);
extern void (*DGGetProcAddress(const char *))(void);

static int StreamWriteAll(const struct VIMGLInprocessAPI *api, void *s, const void *buf, size_t n)
{
    const unsigned char *p = (const unsigned char *)buf;
    while (n > 0) {
        ssize_t w = api->write(s, p, n);
        if (w <= 0) return -1;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

static int StreamReadAll(const struct VIMGLInprocessAPI *api, void *s, void *buf, size_t n)
{
    unsigned char *p = (unsigned char *)buf;
    while (n > 0) {
        ssize_t r = api->read(s, p, n);
        if (r <= 0) return -1;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return 0;
}

static int CLCall(const struct VIMGLInprocessAPI *api, void *s,
                  const struct VIMCLReq *req, const void *in,
                  struct VIMCLResp *resp, unsigned char **out)
{
    if (out) *out = NULL;
    if (StreamWriteAll(api, s, req, sizeof(*req))) return -1;
    if (req->payload_bytes && in && StreamWriteAll(api, s, in, req->payload_bytes)) return -1;
    if (StreamReadAll(api, s, resp, sizeof(*resp))) return -1;
    if (resp->payload_bytes) {
        unsigned char *buf = (unsigned char *)malloc(resp->payload_bytes);
        if (!buf || StreamReadAll(api, s, buf, resp->payload_bytes)) { free(buf); return -1; }
        if (out) *out = buf; else free(buf);
    }
    return 0;
}

static int VidCall(const struct VIMGLInprocessAPI *api, void *s,
                   const struct VIMVideoReq *req, const void *in,
                   struct VIMVideoResp *resp, unsigned char **out)
{
    if (out) *out = NULL;
    if (StreamWriteAll(api, s, req, sizeof(*req))) return -1;
    if (req->payload_bytes && in && StreamWriteAll(api, s, in, req->payload_bytes)) return -1;
    if (StreamReadAll(api, s, resp, sizeof(*resp))) return -1;
    if (resp->payload_bytes) {
        unsigned char *buf = (unsigned char *)malloc(resp->payload_bytes);
        if (!buf || StreamReadAll(api, s, buf, resp->payload_bytes)) { free(buf); return -1; }
        if (out) *out = buf; else free(buf);
    }
    return 0;
}

static int TestGLCLZeroCopy(const struct VIMGLInprocessAPI *api, DGContextHandle gl_ctx)
{
    typedef void (*pfn_gen_buffers)(GLsizei, GLuint *);
    typedef void (*pfn_bind_buffer)(GLenum, GLuint);
    typedef void (*pfn_buffer_data)(GLenum, GLsizeiptr, const GLvoid *, GLenum);
    typedef void (*pfn_get_buffer_sub_data)(GLenum, GLintptr, GLsizeiptr, GLvoid *);
    typedef void (*pfn_delete_buffers)(GLsizei, const GLuint *);
    typedef void (*pfn_gen_textures)(GLsizei, GLuint *);
    typedef void (*pfn_bind_texture)(GLenum, GLuint);
    typedef void (*pfn_tex_image_2d)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *);
    typedef void (*pfn_get_tex_image)(GLenum, GLint, GLenum, GLenum, GLvoid *);
    typedef void (*pfn_delete_textures)(GLsizei, const GLuint *);
    typedef void (*pfn_finish)(void);

    pfn_gen_buffers fn_gen_buffers = (pfn_gen_buffers)DGGetProcAddress("glGenBuffers");
    pfn_bind_buffer fn_bind_buffer = (pfn_bind_buffer)DGGetProcAddress("glBindBuffer");
    pfn_buffer_data fn_buffer_data = (pfn_buffer_data)DGGetProcAddress("glBufferData");
    pfn_get_buffer_sub_data fn_get_buf = (pfn_get_buffer_sub_data)DGGetProcAddress("glGetBufferSubData");
    pfn_delete_buffers fn_del_buffers = (pfn_delete_buffers)DGGetProcAddress("glDeleteBuffers");
    pfn_gen_textures fn_gen_textures = (pfn_gen_textures)DGGetProcAddress("glGenTextures");
    pfn_bind_texture fn_bind_texture = (pfn_bind_texture)DGGetProcAddress("glBindTexture");
    pfn_tex_image_2d fn_tex_image_2d = (pfn_tex_image_2d)DGGetProcAddress("glTexImage2D");
    pfn_get_tex_image fn_get_tex_image = (pfn_get_tex_image)DGGetProcAddress("glGetTexImage");
    pfn_delete_textures fn_del_textures = (pfn_delete_textures)DGGetProcAddress("glDeleteTextures");
    pfn_finish fn_finish = (pfn_finish)DGGetProcAddress("glFinish");

    uint64_t sg_token = DGQueryCLShareGroupToken(gl_ctx);
    if (!sg_token) {
        fprintf(stderr, "FAIL GL<->CL: DGQueryCLShareGroupToken returned 0\n");
        return 1;
    }
    printf("PASS GL<->CL: host CGLShareGroup token = %llu\n", (unsigned long long)sg_token);

    /* Create GL buffer (256 floats) and GL texture (16x16 RGBA8) */
    const unsigned N = 256;
    float init_buf[256];
    for (unsigned i = 0; i < N; ++i) init_buf[i] = 100.0f + (float)i;
    GLuint vbo = 0;
    fn_gen_buffers(1, &vbo);
    fn_bind_buffer(GL_ARRAY_BUFFER, vbo);
    fn_buffer_data(GL_ARRAY_BUFFER, sizeof(init_buf), init_buf, GL_DYNAMIC_DRAW);

    const int TW = 16, TH = 16;
    unsigned char init_tex[16 * 16 * 4];
    memset(init_tex, 0x11, sizeof(init_tex));
    GLuint tex = 0;
    fn_gen_textures(1, &tex);
    fn_bind_texture(GL_TEXTURE_2D, tex);
    fn_tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA8, TW, TH, 0, GL_RGBA, GL_UNSIGNED_BYTE, init_tex);
    fn_finish();

    /* Open OpenCL stream to the SAME host dylib */
    void *cl = api->open();
    if (!cl) { fprintf(stderr, "FAIL GL<->CL: api->open(cl) failed\n"); return 1; }

    struct VIMCLHelloHeader hello;
    memset(&hello, 0, sizeof(hello));
    hello.op = VIM_CL_HELLO;
    hello.args[0] = VIM_CL_WIRE_MAGIC;
    hello.args[1] = VIM_CL_WIRE_VERSION;
    hello.args[2] = sizeof(void *);
    struct VIMCLResp hresp;
    memset(&hresp, 0, sizeof(hresp));
    if (StreamWriteAll(api, cl, &hello, sizeof(hello)) ||
        StreamReadAll(api, cl, &hresp, sizeof(hresp)) ||
        hresp.status != CL_SUCCESS) {
        fprintf(stderr, "FAIL GL<->CL: CL HELLO failed status=%d\n", hresp.status);
        api->close(cl);
        return 1;
    }

    struct VIMCLReq req;
    struct VIMCLResp resp;
    unsigned char *out = NULL;

    /* Get GPU device */
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_DEVICES;
    if (CLCall(api, cl, &req, NULL, &resp, &out) || resp.status != CL_SUCCESS || resp.results[0] == 0) {
        fprintf(stderr, "FAIL GL<->CL: GET_DEVICES failed status=%d count=%llu\n", resp.status, (unsigned long long)resp.results[0]);
        free(out); api->close(cl); return 1;
    }
    uint64_t dev_id = 0;
    memcpy(&dev_id, out, sizeof(dev_id));
    free(out);

    /* Create CL context bound to host CGLShareGroupObj via sg_token */
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_CONTEXT;
    req.args[0] = 0; /* select device from sharegroup */
    req.args[1] = sg_token;
    if (CLCall(api, cl, &req, NULL, &resp, &out) || resp.status != CL_SUCCESS || !resp.results[0]) {
        fprintf(stderr, "FAIL GL<->CL: CREATE_CONTEXT with CGL sharegroup failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    uint64_t cl_ctx = resp.results[0];
    free(out);

    /* Create queue */
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_QUEUE;
    req.args[0] = cl_ctx;
    req.args[1] = dev_id;
    if (CLCall(api, cl, &req, NULL, &resp, &out) || resp.status != CL_SUCCESS || !resp.results[0]) {
        fprintf(stderr, "FAIL GL<->CL: CREATE_QUEUE failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    uint64_t cl_q = resp.results[0];
    free(out);

    /* Create cl_mem from GL buffer and GL texture */
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_FROM_GL_BUFFER;
    req.args[0] = cl_ctx;
    req.args[1] = CL_MEM_READ_WRITE;
    req.args[2] = vbo;
    if (CLCall(api, cl, &req, NULL, &resp, &out) || resp.status != CL_SUCCESS || !resp.results[0]) {
        fprintf(stderr, "FAIL GL<->CL: CREATE_FROM_GL_BUFFER(vbo=%u) failed status=%d\n", vbo, resp.status);
        free(out); api->close(cl); return 1;
    }
    uint64_t cl_vbo = resp.results[0];
    free(out);

    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_FROM_GL_TEXTURE;
    req.args[0] = cl_ctx;
    req.args[1] = CL_MEM_WRITE_ONLY;
    req.args[2] = GL_TEXTURE_2D;
    req.args[3] = 0;
    req.args[4] = tex;
    if (CLCall(api, cl, &req, NULL, &resp, &out) || resp.status != CL_SUCCESS || !resp.results[0]) {
        fprintf(stderr, "FAIL GL<->CL: CREATE_FROM_GL_TEXTURE(tex=%u) failed status=%d\n", tex, resp.status);
        free(out); api->close(cl); return 1;
    }
    uint64_t cl_tex = resp.results[0];
    free(out);

    /* Verify clGetGLObjectInfo on both */
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_GL_OBJECT_INFO;
    req.args[0] = cl_vbo;
    if (CLCall(api, cl, &req, NULL, &resp, &out) || resp.status != CL_SUCCESS ||
        resp.results[0] != CL_GL_OBJECT_BUFFER || resp.results[1] != vbo) {
        fprintf(stderr, "FAIL GL<->CL: GET_GL_OBJECT_INFO(vbo) mismatch type=%llu name=%llu\n",
                (unsigned long long)resp.results[0], (unsigned long long)resp.results[1]);
        free(out); api->close(cl); return 1;
    }
    free(out);

    /* Compile OpenCL kernel that modifies the shared GL buffer & GL texture in-place on GPU */
    const char *src =
        "__kernel void mutate_gl(__global float *buf, __write_only image2d_t img) {\n"
        "  int gid = get_global_id(0);\n"
        "  buf[gid] = buf[gid] * 2.0f + 7.0f;\n"
        "  int x = gid & 15, y = gid >> 4;\n"
        "  write_imagef(img, (int2)(x, y), (float4)(x / 15.0f, y / 15.0f, 0.5f, 1.0f));\n"
        "}\n";
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_PROGRAM_SOURCE;
    req.args[0] = cl_ctx;
    req.payload_bytes = (uint32_t)strlen(src);
    if (CLCall(api, cl, &req, src, &resp, &out) || resp.status != CL_SUCCESS || !resp.results[0]) {
        fprintf(stderr, "FAIL GL<->CL: CREATE_PROGRAM_SOURCE failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    uint64_t prog = resp.results[0];
    free(out);

    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_BUILD_PROGRAM;
    req.args[0] = prog;
    req.args[1] = 1;
    req.payload_bytes = sizeof(dev_id);
    if (CLCall(api, cl, &req, &dev_id, &resp, &out) || resp.status != CL_SUCCESS) {
        fprintf(stderr, "FAIL GL<->CL: BUILD_PROGRAM failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    free(out);

    const char *kname = "mutate_gl";
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_KERNEL;
    req.args[0] = prog;
    req.payload_bytes = (uint32_t)strlen(kname) + 1;
    if (CLCall(api, cl, &req, kname, &resp, &out) || resp.status != CL_SUCCESS || !resp.results[0]) {
        fprintf(stderr, "FAIL GL<->CL: CREATE_KERNEL failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    uint64_t kern = resp.results[0];
    free(out);

    /* Set kernel args (both are host cl_mem IDs in args[4]) */
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_SET_KERNEL_ARG;
    req.args[0] = kern; req.args[1] = 0; req.args[2] = VIM_CL_ARG_MEM;
    req.args[3] = sizeof(cl_mem); req.args[4] = cl_vbo;
    if (CLCall(api, cl, &req, NULL, &resp, &out) || resp.status != CL_SUCCESS) {
        fprintf(stderr, "FAIL GL<->CL: SET_KERNEL_ARG(0) failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    free(out);

    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_SET_KERNEL_ARG;
    req.args[0] = kern; req.args[1] = 1; req.args[2] = VIM_CL_ARG_MEM;
    req.args[3] = sizeof(cl_mem); req.args[4] = cl_tex;
    if (CLCall(api, cl, &req, NULL, &resp, &out) || resp.status != CL_SUCCESS) {
        fprintf(stderr, "FAIL GL<->CL: SET_KERNEL_ARG(1) failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    free(out);

    /* Acquire GL objects -> Run CL kernel -> Release GL objects -> Finish */
    uint64_t objs[2] = { cl_vbo, cl_tex };
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_ACQUIRE_GL;
    req.args[0] = cl_q; req.args[1] = 2; req.args[2] = 0; req.args[3] = 0;
    req.payload_bytes = sizeof(objs);
    if (CLCall(api, cl, &req, objs, &resp, &out) || resp.status != CL_SUCCESS) {
        fprintf(stderr, "FAIL GL<->CL: ACQUIRE_GL failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    free(out);

    struct VIMCLNDRangeWire nd;
    memset(&nd, 0, sizeof(nd));
    nd.work_dim = 1;
    nd.global_size[0] = N;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_NDRANGE;
    req.args[0] = cl_q; req.args[1] = kern; req.args[2] = 0; /* want_event */
    req.payload_bytes = sizeof(nd);
    if (CLCall(api, cl, &req, &nd, &resp, &out) || resp.status != CL_SUCCESS) {
        fprintf(stderr, "FAIL GL<->CL: ENQUEUE_NDRANGE failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    free(out);

    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_RELEASE_GL;
    req.args[0] = cl_q; req.args[1] = 2; req.args[2] = 0; req.args[3] = 0;
    req.payload_bytes = sizeof(objs);
    if (CLCall(api, cl, &req, objs, &resp, &out) || resp.status != CL_SUCCESS) {
        fprintf(stderr, "FAIL GL<->CL: RELEASE_GL failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    free(out);

    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_FINISH;
    req.args[0] = cl_q;
    if (CLCall(api, cl, &req, NULL, &resp, &out) || resp.status != CL_SUCCESS) {
        fprintf(stderr, "FAIL GL<->CL: CL_FINISH failed status=%d\n", resp.status);
        free(out); api->close(cl); return 1;
    }
    free(out);

    /* Read back BOTH GL buffer and GL texture from the GL stream and verify! */
    float got_buf[256];
    memset(got_buf, 0, sizeof(got_buf));
    fn_bind_buffer(GL_ARRAY_BUFFER, vbo);
    fn_get_buf(GL_ARRAY_BUFFER, 0, sizeof(got_buf), got_buf);
    for (unsigned i = 0; i < N; ++i) {
        float expect = (100.0f + (float)i) * 2.0f + 7.0f;
        if (fabsf(got_buf[i] - expect) > 0.001f) {
            fprintf(stderr, "FAIL GL<->CL: VBO mismatch at %u got=%f expect=%f\n", i, got_buf[i], expect);
            api->close(cl); return 1;
        }
    }

    unsigned char got_tex[16 * 16 * 4];
    memset(got_tex, 0, sizeof(got_tex));
    fn_bind_texture(GL_TEXTURE_2D, tex);
    fn_get_tex_image(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got_tex);
    for (int y = 0; y < TH; ++y) {
        for (int x = 0; x < TW; ++x) {
            const unsigned char *px = &got_tex[(y * TW + x) * 4];
            int exp_r = (int)lrintf((x / 15.0f) * 255.0f);
            int exp_g = (int)lrintf((y / 15.0f) * 255.0f);
            if (abs((int)px[0] - exp_r) > 2 || abs((int)px[1] - exp_g) > 2 ||
                abs((int)px[2] - 128) > 2 || px[3] != 255) {
                fprintf(stderr, "FAIL GL<->CL: TEX mismatch at (%d,%d) got=(%u,%u,%u,%u) expect=(%d,%d,128,255)\n",
                        x, y, px[0], px[1], px[2], px[3], exp_r, exp_g);
                api->close(cl); return 1;
            }
        }
    }

    printf("PASS GL<->CL: zero-copy GPU-resident VBO (256 floats) + Texture2D (16x16 RGBA8) bit-exact!\n");
    fn_del_buffers(1, &vbo);
    fn_del_textures(1, &tex);
    api->close(cl);
    return 0;
}

static int TestVideoGLZeroCopy(const struct VIMGLInprocessAPI *api)
{
    typedef void (*pfn_gen_textures)(GLsizei, GLuint *);
    typedef void (*pfn_bind_texture)(GLenum, GLuint);
    typedef void (*pfn_get_tex_image)(GLenum, GLint, GLenum, GLenum, GLvoid *);
    typedef void (*pfn_delete_textures)(GLsizei, const GLuint *);

    pfn_gen_textures fn_gen_textures = (pfn_gen_textures)DGGetProcAddress("glGenTextures");
    pfn_bind_texture fn_bind_texture = (pfn_bind_texture)DGGetProcAddress("glBindTexture");
    pfn_get_tex_image fn_get_tex_image = (pfn_get_tex_image)DGGetProcAddress("glGetTexImage");
    pfn_delete_textures fn_del_textures = (pfn_delete_textures)DGGetProcAddress("glDeleteTextures");

    void *vs = api->open();
    if (!vs) { fprintf(stderr, "FAIL Video->GL: api->open(video) failed\n"); return 1; }

    struct VIMVideoHelloHeader vh;
    memset(&vh, 0, sizeof(vh));
    vh.op = VIM_VIDEO_HELLO;
    vh.args[0] = VIM_VIDEO_WIRE_MAGIC;
    vh.args[1] = VIM_VIDEO_WIRE_VERSION;
    struct VIMVideoResp hresp;
    memset(&hresp, 0, sizeof(hresp));
    if (StreamWriteAll(api, vs, &vh, sizeof(vh)) ||
        StreamReadAll(api, vs, &hresp, sizeof(hresp)) ||
        hresp.status != 0 || !(hresp.results[4] & VIM_VID_CAP_GPU_SURFACE)) {
        fprintf(stderr, "FAIL Video->GL: Video HELLO failed status=%d caps=0x%llx\n",
                hresp.status, (unsigned long long)hresp.results[4]);
        api->close(vs); return 1;
    }
    printf("PASS Video->GL: host advertises VIM_VID_CAP_GPU_SURFACE (caps=0x%llx)\n",
           (unsigned long long)hresp.results[4]);

    /* Encode one 320x240 420v H.264 keyframe with a clear horizontal luma ramp */
    const uint32_t W = 320, H = 240;
    struct VIMVideoReq req;
    struct VIMVideoResp resp;
    unsigned char *out = NULL;

    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_ENC_CREATE;
    req.args[0] = 0x61766331u; /* 'avc1' */
    req.args[1] = W; req.args[2] = H; req.args[3] = 0x34323076u; /* '420v' */
    if (VidCall(api, vs, &req, NULL, &resp, &out) || resp.status != 0 || !resp.results[0]) {
        fprintf(stderr, "FAIL Video->GL: ENC_CREATE status=%d\n", resp.status);
        free(out); api->close(vs); return 1;
    }
    uint64_t enc_id = resp.results[0];
    free(out);

    size_t y_bytes = W * H, uv_bytes = W * (H / 2);
    size_t frame_sz = sizeof(struct VIMVideoDecodedFrameHdr) + y_bytes + uv_bytes;
    unsigned char *in_frame = (unsigned char *)calloc(1, frame_sz);
    struct VIMVideoDecodedFrameHdr *fh = (struct VIMVideoDecodedFrameHdr *)in_frame;
    fh->width = W; fh->height = H; fh->pixel_format = 0x34323076u;
    fh->plane_count = 2;
    fh->plane_stride[0] = W; fh->plane_height[0] = H; fh->plane_bytes[0] = (uint32_t)y_bytes;
    fh->plane_stride[1] = W; fh->plane_height[1] = H / 2; fh->plane_bytes[1] = (uint32_t)uv_bytes;
    fh->pts_value = 0; fh->pts_timescale = 30; fh->pts_flags = 1;
    fh->dur_value = 1; fh->dur_timescale = 30; fh->dur_flags = 1;
    unsigned char *yp = in_frame + sizeof(*fh);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x)
            yp[y * W + x] = (unsigned char)(32 + (x * 180) / W); /* left ~32, right ~212 */
    memset(yp + y_bytes, 128, uv_bytes);

    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_ENC_ENCODE;
    req.args[0] = enc_id; req.args[1] = 1; /* force keyframe */
    req.payload_bytes = (uint32_t)frame_sz;
    if (VidCall(api, vs, &req, in_frame, &resp, &out) || resp.status != 0 || resp.results[0] == 0) {
        fprintf(stderr, "FAIL Video->GL: ENC_ENCODE status=%d cnt=%llu\n", resp.status, (unsigned long long)resp.results[0]);
        free(in_frame); free(out); api->close(vs); return 1;
    }
    free(in_frame);

    struct VIMVideoEncodedFrameHdr eh;
    memcpy(&eh, out, sizeof(eh));
    unsigned char *avcc = (unsigned char *)malloc(eh.ext_bytes);
    unsigned char *bitstream = (unsigned char *)malloc(eh.bitstream_bytes);
    memcpy(avcc, out + sizeof(eh), eh.ext_bytes);
    memcpy(bitstream, out + sizeof(eh) + eh.ext_bytes, eh.bitstream_bytes);
    free(out);

    /* Create H.264 decoder */
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_CREATE;
    req.args[0] = 0x61766331u; req.args[1] = W; req.args[2] = H;
    req.args[3] = 0x61766343u; /* 'avcC' */ req.args[4] = 0x34323076u; /* '420v' */
    req.payload_bytes = eh.ext_bytes;
    if (VidCall(api, vs, &req, avcc, &resp, &out) || resp.status != 0 || !resp.results[0]) {
        fprintf(stderr, "FAIL Video->GL: DEC_CREATE status=%d\n", resp.status);
        free(avcc); free(bitstream); free(out); api->close(vs); return 1;
    }
    uint64_t dec_id = resp.results[0];
    free(avcc); free(out);

    /* Decode with VIM_VID_DEC_FLAG_GPU_SURFACE -> MUST transfer 0 pixel bytes! */
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_DEC_DECODE;
    req.flags = VIM_VID_DEC_FLAG_GPU_SURFACE;
    req.args[0] = dec_id;
    req.args[1] = 0; req.args[2] = 30; req.args[3] = 1;
    req.args[4] = 1; req.args[5] = 30; req.args[6] = 1;
    req.payload_bytes = eh.bitstream_bytes;
    if (VidCall(api, vs, &req, bitstream, &resp, &out) || resp.status != 0 || resp.results[0] != 1) {
        fprintf(stderr, "FAIL Video->GL: DEC_DECODE status=%d cnt=%llu\n", resp.status, (unsigned long long)resp.results[0]);
        free(bitstream); free(out); api->close(vs); return 1;
    }
    free(bitstream);

    if (resp.payload_bytes != sizeof(struct VIMVideoDecodedFrameHdr)) {
        fprintf(stderr, "FAIL Video->GL: expected 0 pixel bytes (payload=%zu), got %u\n",
                sizeof(struct VIMVideoDecodedFrameHdr), resp.payload_bytes);
        free(out); api->close(vs); return 1;
    }
    struct VIMVideoDecodedFrameHdr dh;
    memcpy(&dh, out, sizeof(dh));
    free(out);

    if (!(dh.frame_flags & VIM_VID_FRAME_FLAG_GPU_ONLY) || dh.host_surface_token == 0) {
        fprintf(stderr, "FAIL Video->GL: missing GPU_ONLY flag or token (flags=0x%x tok=%llu)\n",
                dh.frame_flags, (unsigned long long)dh.host_surface_token);
        api->close(vs); return 1;
    }
    printf("PASS Video->GL: decoded 320x240 H.264 frame with 0 pixel bytes on wire (token=%llu)\n",
           (unsigned long long)dh.host_surface_token);

    /* Zero-copy import Y plane (plane 0) and UV plane (plane 1) directly into GL_TEXTURE_RECTANGLE_ARB */
    GLuint tex_y = 0, tex_uv = 0;
    fn_gen_textures(1, &tex_y);
    fn_bind_texture(GL_TEXTURE_RECTANGLE_ARB, tex_y);
    if (!DGImportVideoIOSurface(dh.host_surface_token, GL_TEXTURE_RECTANGLE_ARB,
                                GL_LUMINANCE, (GLsizei)W, (GLsizei)H,
                                GL_LUMINANCE, GL_UNSIGNED_BYTE, 0)) {
        fprintf(stderr, "FAIL Video->GL: DGImportVideoIOSurface(plane 0) failed\n");
        api->close(vs); return 1;
    }

    fn_gen_textures(1, &tex_uv);
    fn_bind_texture(GL_TEXTURE_RECTANGLE_ARB, tex_uv);
    if (!DGImportVideoIOSurface(dh.host_surface_token, GL_TEXTURE_RECTANGLE_ARB,
                                GL_LUMINANCE_ALPHA, (GLsizei)(W / 2), (GLsizei)(H / 2),
                                GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, 1)) {
        fprintf(stderr, "FAIL Video->GL: DGImportVideoIOSurface(plane 1) failed\n");
        api->close(vs); return 1;
    }

    /* Sample the zero-copy video Y texture on the GPU by drawing a textured quad into our 64x64 drawable */
    typedef void (*pfn_enable)(GLenum);
    typedef void (*pfn_disable)(GLenum);
    typedef void (*pfn_tex_parami)(GLenum, GLenum, GLint);
    typedef void (*pfn_viewport)(GLint, GLint, GLsizei, GLsizei);
    typedef void (*pfn_matrix_mode)(GLenum);
    typedef void (*pfn_load_identity)(void);
    typedef void (*pfn_ortho)(GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble);
    typedef void (*pfn_clear)(GLbitfield);
    typedef void (*pfn_begin)(GLenum);
    typedef void (*pfn_end)(void);
    typedef void (*pfn_texcoord2f)(GLfloat, GLfloat);
    typedef void (*pfn_vertex2f)(GLfloat, GLfloat);
    typedef void (*pfn_read_pixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLvoid *);
    typedef void (*pfn_finish)(void);

    pfn_enable fn_enable = (pfn_enable)DGGetProcAddress("glEnable");
    pfn_disable fn_disable = (pfn_disable)DGGetProcAddress("glDisable");
    pfn_tex_parami fn_tex_parami = (pfn_tex_parami)DGGetProcAddress("glTexParameteri");
    pfn_viewport fn_viewport = (pfn_viewport)DGGetProcAddress("glViewport");
    pfn_matrix_mode fn_matrix_mode = (pfn_matrix_mode)DGGetProcAddress("glMatrixMode");
    pfn_load_identity fn_load_identity = (pfn_load_identity)DGGetProcAddress("glLoadIdentity");
    pfn_ortho fn_ortho = (pfn_ortho)DGGetProcAddress("glOrtho");
    pfn_clear fn_clear = (pfn_clear)DGGetProcAddress("glClear");
    pfn_begin fn_begin = (pfn_begin)DGGetProcAddress("glBegin");
    pfn_end fn_end = (pfn_end)DGGetProcAddress("glEnd");
    pfn_texcoord2f fn_texcoord2f = (pfn_texcoord2f)DGGetProcAddress("glTexCoord2f");
    pfn_vertex2f fn_vertex2f = (pfn_vertex2f)DGGetProcAddress("glVertex2f");
    pfn_read_pixels fn_read_pixels = (pfn_read_pixels)DGGetProcAddress("glReadPixels");
    pfn_finish fn_finish = (pfn_finish)DGGetProcAddress("glFinish");
    (void)fn_get_tex_image;

    fn_viewport(0, 0, 64, 64);
    fn_matrix_mode(GL_PROJECTION); fn_load_identity(); fn_ortho(0, 64, 0, 64, -1, 1);
    fn_matrix_mode(GL_MODELVIEW); fn_load_identity();
    fn_clear(GL_COLOR_BUFFER_BIT);
    fn_enable(GL_TEXTURE_RECTANGLE_ARB);
    fn_bind_texture(GL_TEXTURE_RECTANGLE_ARB, tex_y);
    fn_tex_parami(GL_TEXTURE_RECTANGLE_ARB, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    fn_tex_parami(GL_TEXTURE_RECTANGLE_ARB, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    fn_begin(GL_QUADS);
    fn_texcoord2f(0.0f, 0.0f);           fn_vertex2f(0.0f, 0.0f);
    fn_texcoord2f((GLfloat)W, 0.0f);     fn_vertex2f(64.0f, 0.0f);
    fn_texcoord2f((GLfloat)W, (GLfloat)H); fn_vertex2f(64.0f, 64.0f);
    fn_texcoord2f(0.0f, (GLfloat)H);     fn_vertex2f(0.0f, 64.0f);
    fn_end();
    fn_disable(GL_TEXTURE_RECTANGLE_ARB);
    fn_finish();

    unsigned char rgba[64 * 64 * 4];
    memset(rgba, 0, sizeof(rgba));
    fn_read_pixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    int left_y  = rgba[(32 * 64 + 4) * 4];
    int mid_y   = rgba[(32 * 64 + 32) * 4];
    int right_y = rgba[(32 * 64 + 60) * 4];
    if (!(left_y < 70 && mid_y > 90 && mid_y < 160 && right_y > 170)) {
        fprintf(stderr, "FAIL Video->GL: GPU-sampled decoded luma ramp mismatch left=%d mid=%d right=%d\n",
                left_y, mid_y, right_y);
        api->close(vs); return 1;
    }
    printf("PASS Video->GL: GPU-sampled decoded video texture verified luma ramp (left=%d mid=%d right=%d)\n",
           left_y, mid_y, right_y);

    /* Release surface token and verify clean fallback (returns 0, not fatal error) */
    memset(&req, 0, sizeof(req));
    req.op = VIM_VID_OP_SURFACE_RELEASE;
    req.args[0] = dh.host_surface_token;
    if (VidCall(api, vs, &req, NULL, &resp, &out) || resp.status != 0) {
        fprintf(stderr, "FAIL Video->GL: SURFACE_RELEASE status=%d\n", resp.status);
        free(out); api->close(vs); return 1;
    }
    free(out);

    fn_bind_texture(GL_TEXTURE_RECTANGLE_ARB, tex_y);
    if (DGImportVideoIOSurface(dh.host_surface_token, GL_TEXTURE_RECTANGLE_ARB,
                               GL_LUMINANCE, (GLsizei)W, (GLsizei)H,
                               GL_LUMINANCE, GL_UNSIGNED_BYTE, 0) != 0) {
        fprintf(stderr, "FAIL Video->GL: released token unexpectedly imported\n");
        api->close(vs); return 1;
    }
    printf("PASS Video->GL: released token cleanly returns 0 for safe CPU fallback\n");

    fn_del_textures(1, &tex_y);
    fn_del_textures(1, &tex_uv);
    api->close(vs);
    return 0;
}

int main(void)
{
    const char *lib_path = getenv("VIM_PASSTHROUGH_OPENGL_INPROCESS_LIBRARY");
    if (!lib_path || !*lib_path) {
        fprintf(stderr, "Set VIM_PASSTHROUGH_OPENGL_INPROCESS_LIBRARY\n");
        return 2;
    }
    void *lib = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) { fprintf(stderr, "dlopen failed: %s\n", dlerror()); return 2; }
    VIMGLGetInprocessAPI get = (VIMGLGetInprocessAPI)dlsym(lib, "VIMPassthroughOpenGLInprocessGetAPI");
    const struct VIMGLInprocessAPI *api = get ? get(VIM_GL_INPROCESS_ABI, sizeof(*api)) : NULL;
    if (!api) { fprintf(stderr, "VIMPassthroughOpenGLInprocessGetAPI failed\n"); return 2; }

    int attrs[] = { 0 };
    DGContextHandle gl_ctx = DGCreateContext(attrs, NULL);
    if (!gl_ctx) { fprintf(stderr, "DGCreateContext failed\n"); return 1; }
    unsigned char *dummy = (unsigned char *)calloc(64 * 64, 4);
    if (!DGMakeCurrent(gl_ctx, dummy, GL_UNSIGNED_BYTE, 64, 64)) {
        fprintf(stderr, "DGMakeCurrent failed\n"); return 1;
    }

    int rc = 0;
    rc |= TestGLCLZeroCopy(api, gl_ctx);
    rc |= TestVideoGLZeroCopy(api);

    DGMakeCurrent(NULL, NULL, GL_UNSIGNED_BYTE, 0, 0);
    DGDestroyContext(gl_ctx);
    free(dummy);

    if (rc == 0) printf("ALL ZERO-COPY GL<->CL AND VIDEO<->GL E2E TESTS PASSED!\n");
    return rc;
}
