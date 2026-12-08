/* Guest-side PassthroughOpenCL 1.2 multiplexer.
 * Routes GPU OpenCL devices/objects over the in-process PassthroughOpenGLTransport /
 * VMsvga2Accel type-2 stream to the host GPU (Apple Silicon or Intel GPU), while
 * preserving native stock CPU OpenCL via OpenCLStock.
 *
 * Implements all 114 OpenCL 1.2 + Apple extension _cl* entry points for both
 * x86_64 and i386 guest binaries. */

#define CL_SILENCE_DEPRECATION 1
#define GL_SILENCE_DEPRECATION 1

#include <OpenCL/opencl.h>
#include <OpenCL/cl_ext.h>
#include <OpenCL/cl_gl.h>
#include <OpenCL/cl_gl_ext.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <IOSurface/IOSurface.h>
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <pthread.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include "../vendor/source/VMsvga2/AC/UCMethods.h"
#include "../vendor/source/VMsvga2/vminclude/vim_passthrough_opengl.h"
#include "passthrough-opencl-wire.h"

#define VIM_CL_EXPORT __attribute__((visibility("default")))

/* =========================================================================
 * Stock OpenCL (CPU fallback & platform provider)
 * ========================================================================= */
static pthread_once_t vim_cl_stock_once = PTHREAD_ONCE_INIT;
static void *vim_cl_stock_handle = NULL;

static void VIMCLInitStock(void)
{
    const char *override_path = getenv("VIM_PASSTHROUGH_OPENCL_STOCK_PATH");
    if (override_path && *override_path) {
        vim_cl_stock_handle = dlopen(override_path, RTLD_LAZY | RTLD_LOCAL);
    }
    if (!vim_cl_stock_handle) {
        vim_cl_stock_handle = dlopen(
            "/System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS",
            RTLD_LAZY | RTLD_LOCAL);
    }
    if (!vim_cl_stock_handle) {
        vim_cl_stock_handle = dlopen(
            "/System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCLStock",
            RTLD_LAZY | RTLD_LOCAL);
    }
}

static void *VIMCLStockSym(const char *name)
{
    pthread_once(&vim_cl_stock_once, VIMCLInitStock);
    if (!vim_cl_stock_handle) return NULL;
    void *sym = dlsym(vim_cl_stock_handle, name);
    if (!sym) return NULL;
    /* Guard against flat-namespace or same-install_name self-recursion */
    Dl_info self_info, sym_info;
    if (dladdr((const void *)VIMCLStockSym, &self_info) &&
        dladdr(sym, &sym_info) &&
        self_info.dli_fbase == sym_info.dli_fbase) {
        return NULL;
    }
    return sym;
}

#define STOCK_FN(ret, name, params) \
    ((ret (*) params)VIMCLStockSym(#name))

/* =========================================================================
 * Guest <-> Host Transport (same type-2 userclient as PassthroughOpenGL)
 * ========================================================================= */
struct VIMCLConn {
    pthread_mutex_t lock;
    io_connect_t device;
    int initialized;
    int available;
    uint32_t gpu_count;
};

static struct VIMCLConn vim_cl_conn = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .device = 0,
    .initialized = 0,
    .available = 0,
    .gpu_count = 0,
};

static int VIMCLTransferLocked(void *buffer, size_t bytes, int writing)
{
    unsigned char *p = (unsigned char *)buffer;
    while (bytes > 0) {
        uint32_t chunk = bytes > VIM_GL_CHUNK ? VIM_GL_CHUNK : (uint32_t)bytes;
        struct VIMGLTransfer req = { writing ? 2u : 3u, chunk, (uintptr_t)p };
        struct VIMGLResult res = { 0, 0 };
        size_t res_sz = sizeof(res);
        IOReturn kr = IOConnectCallStructMethod(
            vim_cl_conn.device, kIOVM2DDirectGLTransfer,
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

static io_service_t VIMCLFindService(const char *class_name)
{
    CFMutableDictionaryRef match = IOServiceMatching(class_name);
    if (!match) return 0;
    return IOServiceGetMatchingService(kIOMasterPortDefault, match);
}

static int VIMCLEnsureConnectedLocked(void)
{
    if (vim_cl_conn.initialized) return vim_cl_conn.available;
    vim_cl_conn.initialized = 1;
    vim_cl_conn.available = 0;

    const char *disable = getenv("VIM_PASSTHROUGH_OPENCL_DISABLE");
    if (disable && strcmp(disable, "1") == 0) return 0;

    int diag = getenv("VIM_PASSTHROUGH_OPENCL_DIAGNOSTICS") != NULL;
    io_service_t svc = VIMCLFindService("PassthroughOpenGLTransport");
    if (!svc) svc = VIMCLFindService("VMsvga2Accel");
    if (!svc) {
        if (diag) fprintf(stderr, "PassthroughOpenCL: no PassthroughOpenGLTransport/VMsvga2Accel service\n");
        return 0;
    }

    io_connect_t dev = 0;
    IOReturn kr = IOServiceOpen(svc, mach_task_self(), 2, &dev);
    IOObjectRelease(svc);
    if (kr != kIOReturnSuccess || !dev) {
        if (diag) fprintf(stderr, "PassthroughOpenCL: IOServiceOpen failed kr=0x%x dev=%u\n", kr, dev);
        return 0;
    }

    struct VIMGLTransfer open_req = { 1u, 0u, 0u };
    struct VIMGLResult open_res = { 0, 0 };
    size_t res_sz = sizeof(open_res);
    kr = IOConnectCallStructMethod(
        dev, kIOVM2DDirectGLTransfer,
        &open_req, sizeof(open_req), &open_res, &res_sz);
    if (kr != kIOReturnSuccess || res_sz != sizeof(open_res) || open_res.count != 0) {
        if (diag) fprintf(stderr, "PassthroughOpenCL: open stream failed kr=0x%x res_sz=%zu count=%d\n", kr, res_sz, open_res.count);
        IOServiceClose(dev);
        return 0;
    }

    vim_cl_conn.device = dev;

    /* Send DGMessage-compatible HELLO with op = VIM_CL_HELLO to enter OpenCL mode */
    struct VIMCLHelloHeader hello;
    memset(&hello, 0, sizeof(hello));
    hello.op = VIM_CL_HELLO;
    hello.args[0] = VIM_CL_WIRE_MAGIC;
    hello.args[1] = VIM_CL_WIRE_VERSION;
    hello.args[2] = (uint64_t)sizeof(void *);

    struct VIMCLResp hresp;
    memset(&hresp, 0, sizeof(hresp));
    int werr = VIMCLTransferLocked(&hello, sizeof(hello), 1);
    int rerr = werr ? -1 : VIMCLTransferLocked(&hresp, sizeof(hresp), 0);
    if (werr || rerr ||
        hresp.status != CL_SUCCESS ||
        hresp.results[0] != VIM_CL_WIRE_MAGIC ||
        hresp.results[1] != VIM_CL_WIRE_VERSION) {
        if (diag) fprintf(stderr, "PassthroughOpenCL: HELLO failed werr=%d rerr=%d status=%d r0=0x%llx r1=%llu\n",
                          werr, rerr, hresp.status, (unsigned long long)hresp.results[0], (unsigned long long)hresp.results[1]);
        IOServiceClose(dev);
        vim_cl_conn.device = 0;
        return 0;
    }

    vim_cl_conn.gpu_count = (uint32_t)hresp.results[2];
    vim_cl_conn.available = (vim_cl_conn.gpu_count > 0);
    if (diag) fprintf(stderr, "PassthroughOpenCL: connected! gpu_count=%u\n", vim_cl_conn.gpu_count);
    return vim_cl_conn.available;
}

static int VIMCLCall(const struct VIMCLReq *req, const void *in_payload,
                     struct VIMCLResp *out_resp, void **out_payload)
{
    if (out_payload) *out_payload = NULL;
    memset(out_resp, 0, sizeof(*out_resp));

    pthread_mutex_lock(&vim_cl_conn.lock);
    if (!VIMCLEnsureConnectedLocked()) {
        pthread_mutex_unlock(&vim_cl_conn.lock);
        out_resp->status = CL_DEVICE_NOT_AVAILABLE;
        return -1;
    }

    int err = VIMCLTransferLocked((void *)req, sizeof(*req), 1);
    if (!err && req->payload_bytes > 0 && in_payload) {
        err = VIMCLTransferLocked((void *)in_payload, req->payload_bytes, 1);
    }
    if (!err) {
        err = VIMCLTransferLocked(out_resp, sizeof(*out_resp), 0);
    }
    if (!err && out_resp->payload_bytes > 0) {
        if (out_resp->payload_bytes > VIM_CL_MAX_PAYLOAD) {
            err = -1;
        } else {
            void *buf = malloc(out_resp->payload_bytes);
            if (!buf) {
                err = -1;
            } else if (VIMCLTransferLocked(buf, out_resp->payload_bytes, 0)) {
                free(buf);
                err = -1;
            } else if (out_payload) {
                *out_payload = buf;
            } else {
                free(buf);
            }
        }
    }
    if (err) {
        if (vim_cl_conn.device) {
            IOServiceClose(vim_cl_conn.device);
            vim_cl_conn.device = 0;
        }
        vim_cl_conn.available = 0;
        out_resp->status = CL_DEVICE_NOT_AVAILABLE;
    }
    pthread_mutex_unlock(&vim_cl_conn.lock);
    return err;
}

/* =========================================================================
 * Guest Proxy Object Registry (Hash Table — safe against invalid pointers)
 * ========================================================================= */
enum VIMCLObjKind {
    VIM_CL_OBJ_NONE = 0,
    VIM_CL_OBJ_DEVICE,
    VIM_CL_OBJ_CONTEXT,
    VIM_CL_OBJ_QUEUE,
    VIM_CL_OBJ_MEM,
    VIM_CL_OBJ_SAMPLER,
    VIM_CL_OBJ_PROGRAM,
    VIM_CL_OBJ_KERNEL,
    VIM_CL_OBJ_EVENT,
};

struct VIMCLDtorRec {
    void (CL_CALLBACK *fn)(cl_mem, void *);
    void *user_data;
    struct VIMCLDtorRec *next;
};

struct VIMCLMapRec {
    void *mapped_ptr;
    int is_image;
    cl_map_flags flags;
    size_t offset;
    size_t size;
    size_t origin[3];
    size_t region[3];
    size_t row_pitch;
    size_t slice_pitch;
    int owns_alloc;
    struct VIMCLMapRec *next;
};

struct VIMCLObj {
    struct VIMCLObj *hash_next;
    enum VIMCLObjKind kind;
    int32_t refs;
    uint64_t host_id;
    int is_root_device;

    /* Common parent refs */
    cl_context ctx;
    cl_device_id dev;
    cl_command_queue queue;
    cl_program prog;
    cl_mem parent_mem;

    /* Context metadata */
    cl_device_id devs[8];
    cl_uint num_devs;
    cl_context_properties *props;
    size_t props_count;
    void *gl_sharegroup;
    uint64_t gl_sg_token;

    /* Queue metadata */
    cl_command_queue_properties qprops;

    /* Mem/Image metadata */
    cl_mem_flags mem_flags;
    cl_mem_object_type mem_type;
    size_t mem_size;
    size_t mem_offset;
    void *host_ptr;
    cl_image_format img_fmt;
    cl_image_desc img_desc;
    size_t img_elem_bytes;
    IOSurfaceRef iosurface;
    uint32_t map_count;
    struct VIMCLMapRec *maps;
    struct VIMCLDtorRec *dtors;

    /* Sampler metadata */
    cl_bool smp_norm;
    cl_addressing_mode smp_addr;
    cl_filter_mode smp_filt;

    /* Program metadata */
    char *source;
    size_t source_len;

    /* Event metadata */
    cl_command_type cmd_type;

    /* Sub-device parent */
    cl_device_id parent_dev;
};

#define VIM_CL_HASH_BUCKETS 1024u
static pthread_mutex_t vim_cl_obj_lock = PTHREAD_MUTEX_INITIALIZER;
static struct VIMCLObj *vim_cl_obj_buckets[VIM_CL_HASH_BUCKETS];

static uint32_t VIMCLPtrHash(const void *p)
{
    uintptr_t v = (uintptr_t)p;
    v ^= v >> 16;
    v *= (uintptr_t)0x45d9f3bu;
    v ^= v >> 16;
    return (uint32_t)(v & (VIM_CL_HASH_BUCKETS - 1u));
}

static struct VIMCLObj *VIMCLObjAlloc(enum VIMCLObjKind kind, uint64_t host_id)
{
    struct VIMCLObj *o = (struct VIMCLObj *)calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->kind = kind;
    o->refs = 1;
    o->host_id = host_id;
    pthread_mutex_lock(&vim_cl_obj_lock);
    uint32_t b = VIMCLPtrHash(o);
    o->hash_next = vim_cl_obj_buckets[b];
    vim_cl_obj_buckets[b] = o;
    pthread_mutex_unlock(&vim_cl_obj_lock);
    return o;
}

static struct VIMCLObj *VIMCLObjLookup(const void *p, enum VIMCLObjKind kind)
{
    if (!p) return NULL;
    pthread_mutex_lock(&vim_cl_obj_lock);
    uint32_t b = VIMCLPtrHash(p);
    struct VIMCLObj *cur = vim_cl_obj_buckets[b];
    while (cur) {
        if ((const void *)cur == p) {
            struct VIMCLObj *res = (kind == VIM_CL_OBJ_NONE || cur->kind == kind) ? cur : NULL;
            pthread_mutex_unlock(&vim_cl_obj_lock);
            return res;
        }
        cur = cur->hash_next;
    }
    pthread_mutex_unlock(&vim_cl_obj_lock);
    return NULL;
}

static void VIMCLObjUnregister(struct VIMCLObj *o)
{
    pthread_mutex_lock(&vim_cl_obj_lock);
    uint32_t b = VIMCLPtrHash(o);
    struct VIMCLObj **pp = &vim_cl_obj_buckets[b];
    while (*pp) {
        if (*pp == o) { *pp = o->hash_next; break; }
        pp = &(*pp)->hash_next;
    }
    pthread_mutex_unlock(&vim_cl_obj_lock);
}

/* Cached root GPU device proxies */
static pthread_mutex_t vim_cl_dev_lock = PTHREAD_MUTEX_INITIALIZER;
static int vim_cl_devs_loaded = 0;
static struct VIMCLObj *vim_cl_gpu_devs[8];
static cl_uint vim_cl_gpu_dev_count = 0;
static cl_platform_id vim_cl_platform = NULL;

static cl_platform_id VIMCLGetPlatform(void)
{
    if (vim_cl_platform) return vim_cl_platform;
    cl_int (*fn)(cl_uint, cl_platform_id *, cl_uint *) =
        STOCK_FN(cl_int, clGetPlatformIDs, (cl_uint, cl_platform_id *, cl_uint *));
    if (fn) {
        cl_platform_id p = NULL;
        cl_uint n = 0;
        if (fn(1, &p, &n) == CL_SUCCESS && n > 0 && p) {
            vim_cl_platform = p;
            return p;
        }
    }
    static int synthetic_platform_tag = 0x56494D50;
    vim_cl_platform = (cl_platform_id)&synthetic_platform_tag;
    return vim_cl_platform;
}

static void VIMCLEnsureGPUDevices(void)
{
    pthread_mutex_lock(&vim_cl_dev_lock);
    if (vim_cl_devs_loaded) {
        pthread_mutex_unlock(&vim_cl_dev_lock);
        return;
    }
    vim_cl_devs_loaded = 1;
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_DEVICES;
    struct VIMCLResp resp;
    void *payload = NULL;
    if (VIMCLCall(&req, NULL, &resp, &payload) == 0 && resp.status == CL_SUCCESS) {
        uint32_t count = (uint32_t)resp.results[0];
        if (count > 8) count = 8;
        if (payload && resp.payload_bytes >= count * sizeof(uint64_t)) {
            const uint64_t *ids = (const uint64_t *)payload;
            for (uint32_t i = 0; i < count; ++i) {
                struct VIMCLObj *d = VIMCLObjAlloc(VIM_CL_OBJ_DEVICE, ids[i]);
                if (d) {
                    d->is_root_device = 1;
                    vim_cl_gpu_devs[vim_cl_gpu_dev_count++] = d;
                }
            }
        }
    }
    free(payload);
    pthread_mutex_unlock(&vim_cl_dev_lock);
}

/* =========================================================================
 * Helper utilities (info return, size_t narrowing, image byte calculations)
 * ========================================================================= */
static cl_int VIMCLReturnBytes(const void *src, size_t src_len,
                               size_t param_value_size, void *param_value,
                               size_t *param_value_size_ret)
{
    if (param_value_size_ret) *param_value_size_ret = src_len;
    if (param_value) {
        if (param_value_size < src_len) return CL_INVALID_VALUE;
        if (src_len > 0 && src) memcpy(param_value, src, src_len);
    }
    return CL_SUCCESS;
}

/* Convert array of uint64_t host size_t values into guest size_t values */
static cl_int VIMCLReturnHostSizeT(const void *src, size_t src_bytes,
                                   size_t param_value_size, void *param_value,
                                   size_t *param_value_size_ret)
{
    if (sizeof(size_t) == 8) {
        return VIMCLReturnBytes(src, src_bytes, param_value_size, param_value, param_value_size_ret);
    }
    size_t count = src_bytes / 8u;
    size_t out_bytes = count * sizeof(size_t);
    if (param_value_size_ret) *param_value_size_ret = out_bytes;
    if (param_value) {
        if (param_value_size < out_bytes) return CL_INVALID_VALUE;
        const uint64_t *in64 = (const uint64_t *)src;
        size_t *out = (size_t *)param_value;
        for (size_t i = 0; i < count; ++i) {
            out[i] = (in64[i] > UINT32_MAX) ? (size_t)UINT32_MAX : (size_t)in64[i];
        }
    }
    return CL_SUCCESS;
}

static size_t VIMCLCalcImageElementBytes(const cl_image_format *fmt)
{
    if (!fmt) return 4;
    size_t ch = 4, dt = 1;
    switch (fmt->image_channel_order) {
    case CL_R: case CL_A: case CL_INTENSITY: case CL_LUMINANCE: case CL_DEPTH: ch = 1; break;
    case CL_RG: case CL_RA: case CL_Rx: ch = 2; break;
    case CL_RGB: case CL_RGx: ch = 3; break;
    default: ch = 4; break;
    }
    switch (fmt->image_channel_data_type) {
    case CL_SNORM_INT8: case CL_UNORM_INT8: case CL_SIGNED_INT8: case CL_UNSIGNED_INT8: dt = 1; break;
    case CL_SNORM_INT16: case CL_UNORM_INT16: case CL_SIGNED_INT16: case CL_UNSIGNED_INT16:
    case CL_HALF_FLOAT: dt = 2; break;
    case CL_UNORM_SHORT_565: case CL_UNORM_SHORT_555: return 2;
    case CL_UNORM_INT_101010: case CL_UNORM_INT24: return 4;
    case CL_SIGNED_INT32: case CL_UNSIGNED_INT32: case CL_FLOAT: dt = 4; break;
    default: dt = 4; break;
    }
    return ch * dt;
}

static int VIMCLCollectWaitEvents(cl_uint num, const cl_event *list, uint64_t *out_ids)
{
    if (num == 0 && list == NULL) return 0;
    if ((num == 0 && list != NULL) || (num > 0 && list == NULL) || num > 64) return -1;
    for (cl_uint i = 0; i < num; ++i) {
        struct VIMCLObj *eo = VIMCLObjLookup(list[i], VIM_CL_OBJ_EVENT);
        if (!eo) return -1;
        out_ids[i] = eo->host_id;
    }
    return 0;
}

static cl_event VIMCLWrapEvent(cl_context ctx, cl_command_queue q, cl_command_type ctype, uint64_t hid)
{
    if (!hid) return NULL;
    struct VIMCLObj *eo = VIMCLObjAlloc(VIM_CL_OBJ_EVENT, hid);
    if (!eo) return NULL;
    eo->ctx = ctx;
    eo->queue = q;
    eo->cmd_type = ctype;
    return (cl_event)eo;
}

/* =========================================================================
 * Platform & Device APIs
 * ========================================================================= */
VIM_CL_EXPORT cl_int clGetPlatformIDs(cl_uint num_entries, cl_platform_id *platforms, cl_uint *num_platforms)
{
    if ((num_entries == 0 && platforms != NULL) || (platforms == NULL && num_platforms == NULL))
        return CL_INVALID_VALUE;
    cl_platform_id p = VIMCLGetPlatform();
    if (num_platforms) *num_platforms = 1;
    if (platforms && num_entries >= 1) platforms[0] = p;
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clGetPlatformInfo(cl_platform_id platform, cl_platform_info param_name,
                                       size_t param_value_size, void *param_value,
                                       size_t *param_value_size_ret)
{
    cl_int (*fn)(cl_platform_id, cl_platform_info, size_t, void *, size_t *) =
        STOCK_FN(cl_int, clGetPlatformInfo, (cl_platform_id, cl_platform_info, size_t, void *, size_t *));
    if (fn) {
        return fn(platform ? platform : VIMCLGetPlatform(), param_name,
                  param_value_size, param_value, param_value_size_ret);
    }
    const char *val = NULL;
    switch (param_name) {
    case CL_PLATFORM_PROFILE: val = "FULL_PROFILE"; break;
    case CL_PLATFORM_VERSION: val = "OpenCL 1.2 (PassthroughOpenCL)"; break;
    case CL_PLATFORM_NAME: val = "Apple"; break;
    case CL_PLATFORM_VENDOR: val = "Apple"; break;
    case CL_PLATFORM_EXTENSIONS: val = "cl_APPLE_SetMemObjectDestructor cl_APPLE_ContextLoggingFunctions cl_APPLE_clut cl_APPLE_query_kernel_names cl_APPLE_gl_sharing cl_khr_gl_event"; break;
    default: return CL_INVALID_VALUE;
    }
    return VIMCLReturnBytes(val, strlen(val) + 1, param_value_size, param_value, param_value_size_ret);
}

VIM_CL_EXPORT cl_int clGetDeviceIDs(cl_platform_id platform, cl_device_type device_type,
                                    cl_uint num_entries, cl_device_id *devices, cl_uint *num_devices)
{
    if ((num_entries == 0 && devices != NULL) || (devices == NULL && num_devices == NULL))
        return CL_INVALID_VALUE;

    const cl_device_type valid_mask = CL_DEVICE_TYPE_DEFAULT | CL_DEVICE_TYPE_CPU |
        CL_DEVICE_TYPE_GPU | CL_DEVICE_TYPE_ACCELERATOR | CL_DEVICE_TYPE_CUSTOM;
    if (device_type != CL_DEVICE_TYPE_ALL && (device_type & ~valid_mask) != 0)
        return CL_INVALID_DEVICE_TYPE;

    VIMCLEnsureGPUDevices();

    cl_device_id combined[16];
    cl_uint total = 0;

    int want_gpu = (device_type == CL_DEVICE_TYPE_ALL) ||
                   ((device_type & (CL_DEVICE_TYPE_GPU | CL_DEVICE_TYPE_DEFAULT)) != 0);
    int want_cpu = (device_type == CL_DEVICE_TYPE_ALL) ||
                   ((device_type & CL_DEVICE_TYPE_CPU) != 0) ||
                   (((device_type & CL_DEVICE_TYPE_DEFAULT) != 0) && vim_cl_gpu_dev_count == 0);

    if (want_gpu) {
        for (cl_uint i = 0; i < vim_cl_gpu_dev_count && total < 16; ++i) {
            combined[total++] = (cl_device_id)vim_cl_gpu_devs[i];
        }
    }
    if (want_cpu) {
        cl_int (*fn)(cl_platform_id, cl_device_type, cl_uint, cl_device_id *, cl_uint *) =
            STOCK_FN(cl_int, clGetDeviceIDs, (cl_platform_id, cl_device_type, cl_uint, cl_device_id *, cl_uint *));
        if (fn) {
            cl_device_id cdevs[8];
            cl_uint cn = 0;
            if (fn(platform ? platform : VIMCLGetPlatform(), CL_DEVICE_TYPE_CPU, 8, cdevs, &cn) == CL_SUCCESS) {
                for (cl_uint i = 0; i < cn && total < 16; ++i) combined[total++] = cdevs[i];
            }
        }
    }

    if (total == 0) {
        if (num_devices) *num_devices = 0;
        return CL_DEVICE_NOT_FOUND;
    }
    if (num_devices) *num_devices = total;
    if (devices) {
        cl_uint copy = total < num_entries ? total : num_entries;
        for (cl_uint i = 0; i < copy; ++i) devices[i] = combined[i];
    }
    return CL_SUCCESS;
}

static int VIMCLDeviceInfoIsSizeT(cl_device_info param)
{
    switch (param) {
    case CL_DEVICE_MAX_WORK_GROUP_SIZE:
    case CL_DEVICE_MAX_WORK_ITEM_SIZES:
    case CL_DEVICE_IMAGE2D_MAX_WIDTH:
    case CL_DEVICE_IMAGE2D_MAX_HEIGHT:
    case CL_DEVICE_IMAGE3D_MAX_WIDTH:
    case CL_DEVICE_IMAGE3D_MAX_HEIGHT:
    case CL_DEVICE_IMAGE3D_MAX_DEPTH:
    case CL_DEVICE_IMAGE_MAX_BUFFER_SIZE:
    case CL_DEVICE_IMAGE_MAX_ARRAY_SIZE:
    case CL_DEVICE_MAX_PARAMETER_SIZE:
    case CL_DEVICE_PRINTF_BUFFER_SIZE:
    case CL_DEVICE_PROFILING_TIMER_RESOLUTION:
        return 1;
    default:
        return 0;
    }
}

VIM_CL_EXPORT cl_int clGetDeviceInfo(cl_device_id device, cl_device_info param_name,
                                     size_t param_value_size, void *param_value,
                                     size_t *param_value_size_ret)
{
    struct VIMCLObj *d = VIMCLObjLookup(device, VIM_CL_OBJ_DEVICE);
    if (!d) {
        cl_int (*fn)(cl_device_id, cl_device_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetDeviceInfo, (cl_device_id, cl_device_info, size_t, void *, size_t *));
        return fn ? fn(device, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_DEVICE;
    }

    if (param_name == CL_DEVICE_PLATFORM) {
        cl_platform_id p = VIMCLGetPlatform();
        return VIMCLReturnBytes(&p, sizeof(p), param_value_size, param_value, param_value_size_ret);
    }
    if (param_name == CL_DEVICE_PARENT_DEVICE) {
        cl_device_id pd = d->parent_dev;
        return VIMCLReturnBytes(&pd, sizeof(pd), param_value_size, param_value, param_value_size_ret);
    }
    if (param_name == CL_DEVICE_REFERENCE_COUNT) {
        cl_uint rc = (cl_uint)d->refs;
        return VIMCLReturnBytes(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
    }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_DEVICE_INFO;
    req.args[0] = d->host_id;
    req.args[1] = (uint64_t)param_name;
    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, NULL, &resp, &payload);
    if (resp.status != CL_SUCCESS) {
        free(payload);
        return resp.status;
    }
    cl_int r;
    if (VIMCLDeviceInfoIsSizeT(param_name)) {
        r = VIMCLReturnHostSizeT(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
    } else {
        r = VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
    }
    free(payload);
    return r;
}

VIM_CL_EXPORT cl_int clCreateSubDevices(cl_device_id in_device,
                                        const cl_device_partition_property *properties,
                                        cl_uint num_devices, cl_device_id *out_devices,
                                        cl_uint *num_devices_ret)
{
    struct VIMCLObj *d = VIMCLObjLookup(in_device, VIM_CL_OBJ_DEVICE);
    if (!d) {
        cl_int (*fn)(cl_device_id, const cl_device_partition_property *, cl_uint, cl_device_id *, cl_uint *) =
            STOCK_FN(cl_int, clCreateSubDevices, (cl_device_id, const cl_device_partition_property *, cl_uint, cl_device_id *, cl_uint *));
        return fn ? fn(in_device, properties, num_devices, out_devices, num_devices_ret) : CL_INVALID_DEVICE;
    }
    if (!properties) return CL_INVALID_VALUE;
    size_t pcount = 0;
    while (pcount < 64 && properties[pcount] != 0) pcount++;
    uint64_t wire_props[65];
    for (size_t i = 0; i < pcount; ++i) wire_props[i] = (uint64_t)properties[i];
    wire_props[pcount++] = 0;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_SUB_DEVICES;
    req.args[0] = d->host_id;
    req.args[1] = out_devices ? 1 : 0;
    req.payload_bytes = (uint32_t)(pcount * sizeof(uint64_t));
    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, wire_props, &resp, &payload);
    if (resp.status == CL_SUCCESS) {
        cl_uint count = (cl_uint)resp.results[0];
        if (num_devices_ret) *num_devices_ret = count;
        if (out_devices && payload) {
            const uint64_t *ids = (const uint64_t *)payload;
            cl_uint n = count < num_devices ? count : num_devices;
            for (cl_uint i = 0; i < n; ++i) {
                struct VIMCLObj *sub = VIMCLObjAlloc(VIM_CL_OBJ_DEVICE, ids[i]);
                if (sub) sub->parent_dev = in_device;
                out_devices[i] = (cl_device_id)sub;
            }
        }
    }
    free(payload);
    return resp.status;
}

VIM_CL_EXPORT cl_int clRetainDevice(cl_device_id device)
{
    struct VIMCLObj *d = VIMCLObjLookup(device, VIM_CL_OBJ_DEVICE);
    if (!d) {
        cl_int (*fn)(cl_device_id) = STOCK_FN(cl_int, clRetainDevice, (cl_device_id));
        return fn ? fn(device) : CL_INVALID_DEVICE;
    }
    if (!d->is_root_device) __sync_add_and_fetch(&d->refs, 1);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clReleaseDevice(cl_device_id device)
{
    struct VIMCLObj *d = VIMCLObjLookup(device, VIM_CL_OBJ_DEVICE);
    if (!d) {
        cl_int (*fn)(cl_device_id) = STOCK_FN(cl_int, clReleaseDevice, (cl_device_id));
        return fn ? fn(device) : CL_INVALID_DEVICE;
    }
    if (d->is_root_device) return CL_SUCCESS;
    if (__sync_sub_and_fetch(&d->refs, 1) == 0) {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_RELEASE_DEVICE;
        req.args[0] = d->host_id;
        struct VIMCLResp resp;
        VIMCLCall(&req, NULL, &resp, NULL);
        VIMCLObjUnregister(d);
        free(d);
        return resp.status;
    }
    return CL_SUCCESS;
}

/* =========================================================================
 * Context APIs
 * ========================================================================= */
static void *VIMCLExtractShareGroup(const cl_context_properties *props, size_t *out_count)
{
    void *sg = NULL;
    size_t n = 0;
    if (props) {
        while (props[n] != 0 && n < 64) {
            if (props[n] == CL_CONTEXT_PROPERTY_USE_CGL_SHAREGROUP_APPLE) {
                sg = (void *)props[n + 1];
            }
            n += 2;
        }
        n += 1; /* include terminating 0 */
    }
    if (out_count) *out_count = n;
    return sg;
}

/* Optional bridge for PassthroughOpenGL to register guest CGLShareGroup -> host token */
struct VIMCLGLSGMap {
    void *guest_sg;
    uint64_t host_token;
};
static pthread_mutex_t vim_cl_glsg_lock = PTHREAD_MUTEX_INITIALIZER;
static struct VIMCLGLSGMap vim_cl_glsg_map[64];
static size_t vim_cl_glsg_count = 0;

struct VIMCLGLSGHandle {
    uint64_t magic;
    uint64_t host_token;
};
#define VIM_CL_GLSG_HANDLE_MAGIC UINT64_C(0x56494D434C534731)

VIM_CL_EXPORT void VIMOpenCLRegisterGLShareGroup(void *guest_sg, uint64_t host_token)
{
    if (!guest_sg || !host_token) return;
    pthread_mutex_lock(&vim_cl_glsg_lock);
    for (size_t i = 0; i < vim_cl_glsg_count; ++i) {
        if (vim_cl_glsg_map[i].guest_sg == guest_sg) {
            vim_cl_glsg_map[i].host_token = host_token;
            pthread_mutex_unlock(&vim_cl_glsg_lock);
            return;
        }
    }
    if (vim_cl_glsg_count < 64) {
        vim_cl_glsg_map[vim_cl_glsg_count++] = (struct VIMCLGLSGMap){ guest_sg, host_token };
    }
    pthread_mutex_unlock(&vim_cl_glsg_lock);
}

VIM_CL_EXPORT void VIMOpenCLUnregisterGLShareGroup(void *guest_sg)
{
    if (!guest_sg) return;
    pthread_mutex_lock(&vim_cl_glsg_lock);
    for (size_t i = 0; i < vim_cl_glsg_count; ++i) {
        if (vim_cl_glsg_map[i].guest_sg == guest_sg) {
            vim_cl_glsg_map[i] = vim_cl_glsg_map[--vim_cl_glsg_count];
            break;
        }
    }
    pthread_mutex_unlock(&vim_cl_glsg_lock);
}

static uint64_t VIMCLLookupGLShareGroupToken(void *guest_sg)
{
    if (!guest_sg) return 0;
    pthread_mutex_lock(&vim_cl_glsg_lock);
    uint64_t tok = 0;
    for (size_t i = 0; i < vim_cl_glsg_count; ++i) {
        if (vim_cl_glsg_map[i].guest_sg == guest_sg) { tok = vim_cl_glsg_map[i].host_token; break; }
    }
    pthread_mutex_unlock(&vim_cl_glsg_lock);
    if (!tok) {
        const struct VIMCLGLSGHandle *h = (const struct VIMCLGLSGHandle *)guest_sg;
        if (h->magic == VIM_CL_GLSG_HANDLE_MAGIC && h->host_token != 0) tok = h->host_token;
    }
    return tok;
}

static void VIMCLFlushCurrentGL(int finish)
{
    typedef void *(*cgl_cur_fn)(void);
    typedef void (*gl_void_fn)(void);
    static cgl_cur_fn fn_cur = NULL;
    static gl_void_fn fn_flush = NULL;
    static gl_void_fn fn_finish = NULL;
    static int resolved = 0;
    if (!resolved) {
        fn_cur = (cgl_cur_fn)dlsym(RTLD_DEFAULT, "CGLGetCurrentContext");
        fn_flush = (gl_void_fn)dlsym(RTLD_DEFAULT, "glFlush");
        fn_finish = (gl_void_fn)dlsym(RTLD_DEFAULT, "glFinish");
        resolved = 1;
    }
    if (fn_cur && fn_cur() != NULL) {
        if (finish && fn_finish) fn_finish();
        else if (fn_flush) fn_flush();
    }
}

VIM_CL_EXPORT cl_context clCreateContext(const cl_context_properties *properties,
                                         cl_uint num_devices, const cl_device_id *devices,
                                         void (CL_CALLBACK *pfn_notify)(const char *, const void *, size_t, void *),
                                         void *user_data, cl_int *errcode_ret)
{
    size_t prop_count = 0;
    void *sg = VIMCLExtractShareGroup(properties, &prop_count);

    int has_gpu = 0;
    if (num_devices > 0 && devices != NULL) {
        for (cl_uint i = 0; i < num_devices; ++i) {
            if (VIMCLObjLookup(devices[i], VIM_CL_OBJ_DEVICE)) has_gpu = 1;
        }
    } else if (sg != NULL) {
        VIMCLEnsureGPUDevices();
        if (vim_cl_gpu_dev_count > 0) has_gpu = 1;
    }

    if (!has_gpu) {
        if (sg != NULL && VIMCLLookupGLShareGroupToken(sg) != 0) {
            /* Never forward our VIM GL share-group handle into stock OpenCS/libGFXShared */
            if (errcode_ret) *errcode_ret = CL_INVALID_GL_CONTEXT_APPLE;
            return NULL;
        }
        cl_context (*fn)(const cl_context_properties *, cl_uint, const cl_device_id *,
                         void (CL_CALLBACK *)(const char *, const void *, size_t, void *), void *, cl_int *) =
            STOCK_FN(cl_context, clCreateContext,
                     (const cl_context_properties *, cl_uint, const cl_device_id *,
                      void (CL_CALLBACK *)(const char *, const void *, size_t, void *), void *, cl_int *));
        if (fn) return fn(properties, num_devices, devices, pfn_notify, user_data, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_DEVICE_NOT_AVAILABLE;
        return NULL;
    }

    uint64_t host_dev_ids[8];
    cl_device_id ctx_devs[8];
    cl_uint gpu_n = 0;

    if (num_devices > 0 && devices != NULL) {
        for (cl_uint i = 0; i < num_devices && gpu_n < 8; ++i) {
            struct VIMCLObj *d = VIMCLObjLookup(devices[i], VIM_CL_OBJ_DEVICE);
            if (d) {
                host_dev_ids[gpu_n] = d->host_id;
                ctx_devs[gpu_n] = devices[i];
                gpu_n++;
            }
        }
    } else {
        VIMCLEnsureGPUDevices();
        for (cl_uint i = 0; i < vim_cl_gpu_dev_count && gpu_n < 8; ++i) {
            host_dev_ids[gpu_n] = vim_cl_gpu_devs[i]->host_id;
            ctx_devs[gpu_n] = (cl_device_id)vim_cl_gpu_devs[i];
            gpu_n++;
        }
    }

    uint64_t sg_tok = VIMCLLookupGLShareGroupToken(sg);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_CONTEXT;
    req.args[0] = (sg_tok && num_devices == 0) ? 0 : gpu_n;
    req.args[1] = sg_tok;
    req.payload_bytes = (uint32_t)(req.args[0] * sizeof(uint64_t));

    struct VIMCLResp resp;
    VIMCLCall(&req, req.payload_bytes ? host_dev_ids : NULL, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;

    struct VIMCLObj *co = VIMCLObjAlloc(VIM_CL_OBJ_CONTEXT, resp.results[0]);
    if (!co) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    co->num_devs = gpu_n;
    for (cl_uint i = 0; i < gpu_n; ++i) co->devs[i] = ctx_devs[i];
    co->gl_sharegroup = sg;
    co->gl_sg_token = sg_tok;
    if (prop_count > 0 && properties) {
        co->props = (cl_context_properties *)malloc(prop_count * sizeof(cl_context_properties));
        if (co->props) {
            memcpy(co->props, properties, prop_count * sizeof(cl_context_properties));
            co->props_count = prop_count;
        }
    }
    return (cl_context)co;
}

VIM_CL_EXPORT cl_context clCreateContextFromType(const cl_context_properties *properties,
                                                 cl_device_type device_type,
                                                 void (CL_CALLBACK *pfn_notify)(const char *, const void *, size_t, void *),
                                                 void *user_data, cl_int *errcode_ret)
{
    cl_device_id devs[8];
    cl_uint n = 0;
    cl_int err = clGetDeviceIDs(VIMCLGetPlatform(), device_type, 8, devs, &n);
    if (err != CL_SUCCESS || n == 0) {
        if (errcode_ret) *errcode_ret = err ? err : CL_DEVICE_NOT_FOUND;
        return NULL;
    }
    return clCreateContext(properties, n, devs, pfn_notify, user_data, errcode_ret);
}

VIM_CL_EXPORT cl_int clRetainContext(cl_context context)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_int (*fn)(cl_context) = STOCK_FN(cl_int, clRetainContext, (cl_context));
        return fn ? fn(context) : CL_INVALID_CONTEXT;
    }
    __sync_add_and_fetch(&c->refs, 1);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clReleaseContext(cl_context context)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_int (*fn)(cl_context) = STOCK_FN(cl_int, clReleaseContext, (cl_context));
        return fn ? fn(context) : CL_INVALID_CONTEXT;
    }
    if (__sync_sub_and_fetch(&c->refs, 1) == 0) {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_RELEASE_CONTEXT;
        req.args[0] = c->host_id;
        struct VIMCLResp resp;
        VIMCLCall(&req, NULL, &resp, NULL);
        VIMCLObjUnregister(c);
        free(c->props);
        free(c);
        return resp.status;
    }
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clGetContextInfo(cl_context context, cl_context_info param_name,
                                      size_t param_value_size, void *param_value,
                                      size_t *param_value_size_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_int (*fn)(cl_context, cl_context_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetContextInfo, (cl_context, cl_context_info, size_t, void *, size_t *));
        return fn ? fn(context, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_CONTEXT;
    }
    switch (param_name) {
    case CL_CONTEXT_REFERENCE_COUNT: {
        cl_uint rc = (cl_uint)c->refs;
        return VIMCLReturnBytes(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
    }
    case CL_CONTEXT_NUM_DEVICES:
        return VIMCLReturnBytes(&c->num_devs, sizeof(c->num_devs), param_value_size, param_value, param_value_size_ret);
    case CL_CONTEXT_DEVICES:
        return VIMCLReturnBytes(c->devs, c->num_devs * sizeof(cl_device_id), param_value_size, param_value, param_value_size_ret);
    case CL_CONTEXT_PROPERTIES:
        return VIMCLReturnBytes(c->props, c->props_count * sizeof(cl_context_properties), param_value_size, param_value, param_value_size_ret);
    default: {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_GET_CONTEXT_INFO;
        req.args[0] = c->host_id;
        req.args[1] = (uint64_t)param_name;
        struct VIMCLResp resp;
        void *payload = NULL;
        VIMCLCall(&req, NULL, &resp, &payload);
        if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
        cl_int r = VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
        free(payload);
        return r;
    }
    }
}

/* =========================================================================
 * Command Queue APIs
 * ========================================================================= */
VIM_CL_EXPORT cl_command_queue clCreateCommandQueue(cl_context context, cl_device_id device,
                                                    cl_command_queue_properties properties,
                                                    cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_command_queue (*fn)(cl_context, cl_device_id, cl_command_queue_properties, cl_int *) =
            STOCK_FN(cl_command_queue, clCreateCommandQueue, (cl_context, cl_device_id, cl_command_queue_properties, cl_int *));
        if (fn) return fn(context, device, properties, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    struct VIMCLObj *d = VIMCLObjLookup(device, VIM_CL_OBJ_DEVICE);
    if (!d) {
        if (errcode_ret) *errcode_ret = CL_INVALID_DEVICE;
        return NULL;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_QUEUE;
    req.args[0] = c->host_id;
    req.args[1] = d->host_id;
    req.args[2] = (uint64_t)properties;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;

    struct VIMCLObj *qo = VIMCLObjAlloc(VIM_CL_OBJ_QUEUE, resp.results[0]);
    if (!qo) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    qo->ctx = context;
    qo->dev = device;
    qo->qprops = properties;
    clRetainContext(context);
    return (cl_command_queue)qo;
}

VIM_CL_EXPORT cl_command_queue clCreateCommandQueueWithPropertiesAPPLE(cl_context context, cl_device_id device,
                                                                       const cl_queue_properties_APPLE *properties,
                                                                       cl_int *errcode_ret)
{
    if (!VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT)) {
        cl_command_queue (*fn)(cl_context, cl_device_id, const cl_queue_properties_APPLE *, cl_int *) =
            STOCK_FN(cl_command_queue, clCreateCommandQueueWithPropertiesAPPLE,
                     (cl_context, cl_device_id, const cl_queue_properties_APPLE *, cl_int *));
        if (fn) return fn(context, device, properties, errcode_ret);
    }
    cl_command_queue_properties qprops = 0;
    if (properties) {
        for (size_t i = 0; properties[i] != 0 && i < 32; i += 2) {
            if (properties[i] == CL_QUEUE_PROPERTIES) qprops = (cl_command_queue_properties)properties[i + 1];
        }
    }
    return clCreateCommandQueue(context, device, qprops, errcode_ret);
}

VIM_CL_EXPORT cl_int clSetCommandQueueProperty(cl_command_queue command_queue,
                                               cl_command_queue_properties properties,
                                               cl_bool enable,
                                               cl_command_queue_properties *old_properties)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_command_queue_properties, cl_bool, cl_command_queue_properties *) =
            STOCK_FN(cl_int, clSetCommandQueueProperty, (cl_command_queue, cl_command_queue_properties, cl_bool, cl_command_queue_properties *));
        return fn ? fn(command_queue, properties, enable, old_properties) : CL_INVALID_COMMAND_QUEUE;
    }
    if (old_properties) *old_properties = q->qprops;
    if (enable) q->qprops |= properties;
    else q->qprops &= ~properties;
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clRetainCommandQueue(cl_command_queue command_queue)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue) = STOCK_FN(cl_int, clRetainCommandQueue, (cl_command_queue));
        return fn ? fn(command_queue) : CL_INVALID_COMMAND_QUEUE;
    }
    __sync_add_and_fetch(&q->refs, 1);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clReleaseCommandQueue(cl_command_queue command_queue)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue) = STOCK_FN(cl_int, clReleaseCommandQueue, (cl_command_queue));
        return fn ? fn(command_queue) : CL_INVALID_COMMAND_QUEUE;
    }
    if (__sync_sub_and_fetch(&q->refs, 1) == 0) {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_RELEASE_QUEUE;
        req.args[0] = q->host_id;
        struct VIMCLResp resp;
        VIMCLCall(&req, NULL, &resp, NULL);
        cl_context ctx = q->ctx;
        VIMCLObjUnregister(q);
        free(q);
        if (ctx) clReleaseContext(ctx);
        return resp.status;
    }
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clGetCommandQueueInfo(cl_command_queue command_queue, cl_command_queue_info param_name,
                                           size_t param_value_size, void *param_value,
                                           size_t *param_value_size_ret)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_command_queue_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetCommandQueueInfo, (cl_command_queue, cl_command_queue_info, size_t, void *, size_t *));
        return fn ? fn(command_queue, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_COMMAND_QUEUE;
    }
    switch (param_name) {
    case CL_QUEUE_CONTEXT:
        return VIMCLReturnBytes(&q->ctx, sizeof(q->ctx), param_value_size, param_value, param_value_size_ret);
    case CL_QUEUE_DEVICE:
        return VIMCLReturnBytes(&q->dev, sizeof(q->dev), param_value_size, param_value, param_value_size_ret);
    case CL_QUEUE_REFERENCE_COUNT: {
        cl_uint rc = (cl_uint)q->refs;
        return VIMCLReturnBytes(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
    }
    case CL_QUEUE_PROPERTIES:
        return VIMCLReturnBytes(&q->qprops, sizeof(q->qprops), param_value_size, param_value, param_value_size_ret);
    default: {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_GET_QUEUE_INFO;
        req.args[0] = q->host_id;
        req.args[1] = (uint64_t)param_name;
        struct VIMCLResp resp;
        void *payload = NULL;
        VIMCLCall(&req, NULL, &resp, &payload);
        if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
        cl_int r = VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
        free(payload);
        return r;
    }
    }
}

VIM_CL_EXPORT cl_int clFlush(cl_command_queue command_queue)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue) = STOCK_FN(cl_int, clFlush, (cl_command_queue));
        return fn ? fn(command_queue) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_FLUSH;
    req.args[0] = q->host_id;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    return resp.status;
}

VIM_CL_EXPORT cl_int clFinish(cl_command_queue command_queue)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue) = STOCK_FN(cl_int, clFinish, (cl_command_queue));
        return fn ? fn(command_queue) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_FINISH;
    req.args[0] = q->host_id;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    return resp.status;
}

/* =========================================================================
 * Memory Object (Buffer & Image) APIs
 * ========================================================================= */
VIM_CL_EXPORT cl_mem clCreateBuffer(cl_context context, cl_mem_flags flags, size_t size,
                                    void *host_ptr, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_mem (*fn)(cl_context, cl_mem_flags, size_t, void *, cl_int *) =
            STOCK_FN(cl_mem, clCreateBuffer, (cl_context, cl_mem_flags, size_t, void *, cl_int *));
        if (fn) return fn(context, flags, size, host_ptr, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (size == 0 || size > VIM_CL_MAX_PAYLOAD) {
        if (errcode_ret) *errcode_ret = CL_INVALID_BUFFER_SIZE;
        return NULL;
    }
    int need_data = ((flags & (CL_MEM_COPY_HOST_PTR | CL_MEM_USE_HOST_PTR)) != 0);
    if (need_data && !host_ptr) {
        if (errcode_ret) *errcode_ret = CL_INVALID_HOST_PTR;
        return NULL;
    }
    if (!need_data && host_ptr) {
        if (errcode_ret) *errcode_ret = CL_INVALID_HOST_PTR;
        return NULL;
    }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_BUFFER;
    req.args[0] = c->host_id;
    req.args[1] = (uint64_t)flags;
    req.args[2] = (uint64_t)size;
    req.payload_bytes = need_data ? (uint32_t)size : 0u;

    struct VIMCLResp resp;
    VIMCLCall(&req, need_data ? host_ptr : NULL, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;

    struct VIMCLObj *mo = VIMCLObjAlloc(VIM_CL_OBJ_MEM, resp.results[0]);
    if (!mo) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    mo->ctx = context;
    mo->mem_flags = flags;
    mo->mem_type = CL_MEM_OBJECT_BUFFER;
    mo->mem_size = size;
    mo->host_ptr = (flags & CL_MEM_USE_HOST_PTR) ? host_ptr : NULL;
    clRetainContext(context);
    return (cl_mem)mo;
}

VIM_CL_EXPORT cl_mem clCreateSubBuffer(cl_mem buffer, cl_mem_flags flags,
                                       cl_buffer_create_type buffer_create_type,
                                       const void *buffer_create_info, cl_int *errcode_ret)
{
    struct VIMCLObj *parent = VIMCLObjLookup(buffer, VIM_CL_OBJ_MEM);
    if (!parent) {
        cl_mem (*fn)(cl_mem, cl_mem_flags, cl_buffer_create_type, const void *, cl_int *) =
            STOCK_FN(cl_mem, clCreateSubBuffer, (cl_mem, cl_mem_flags, cl_buffer_create_type, const void *, cl_int *));
        if (fn) return fn(buffer, flags, buffer_create_type, buffer_create_info, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_MEM_OBJECT;
        return NULL;
    }
    if (buffer_create_type != CL_BUFFER_CREATE_TYPE_REGION || !buffer_create_info) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    const cl_buffer_region *reg = (const cl_buffer_region *)buffer_create_info;
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_SUB_BUFFER;
    req.args[0] = parent->host_id;
    req.args[1] = (uint64_t)flags;
    req.args[2] = (uint64_t)buffer_create_type;
    req.args[3] = (uint64_t)reg->origin;
    req.args[4] = (uint64_t)reg->size;

    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;

    struct VIMCLObj *mo = VIMCLObjAlloc(VIM_CL_OBJ_MEM, resp.results[0]);
    if (!mo) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    mo->ctx = parent->ctx;
    mo->parent_mem = buffer;
    mo->mem_flags = flags ? flags : parent->mem_flags;
    mo->mem_type = CL_MEM_OBJECT_BUFFER;
    mo->mem_size = reg->size;
    mo->mem_offset = reg->origin;
    mo->host_ptr = parent->host_ptr ? ((unsigned char *)parent->host_ptr + reg->origin) : NULL;
    clRetainMemObject(buffer);
    clRetainContext(parent->ctx);
    return (cl_mem)mo;
}

VIM_CL_EXPORT cl_mem clCreateImage(cl_context context, cl_mem_flags flags,
                                   const cl_image_format *image_format,
                                   const cl_image_desc *image_desc,
                                   void *host_ptr, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_mem (*fn)(cl_context, cl_mem_flags, const cl_image_format *, const cl_image_desc *, void *, cl_int *) =
            STOCK_FN(cl_mem, clCreateImage, (cl_context, cl_mem_flags, const cl_image_format *, const cl_image_desc *, void *, cl_int *));
        if (fn) return fn(context, flags, image_format, image_desc, host_ptr, errcode_ret);
        /* OS X 10.6/10.7 stock OpenCS is OpenCL 1.0/1.1 and lacks clCreateImage;
         * fall back to stock clCreateImage2D/clCreateImage3D for CPU contexts. */
        if (image_desc && image_desc->image_type == CL_MEM_OBJECT_IMAGE2D) {
            cl_mem (*fn2d)(cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, size_t, void *, cl_int *) =
                STOCK_FN(cl_mem, clCreateImage2D, (cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, size_t, void *, cl_int *));
            if (fn2d) return fn2d(context, flags, image_format, image_desc->image_width, image_desc->image_height,
                                  image_desc->image_row_pitch, host_ptr, errcode_ret);
        } else if (image_desc && image_desc->image_type == CL_MEM_OBJECT_IMAGE3D) {
            cl_mem (*fn3d)(cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, size_t, size_t, size_t, void *, cl_int *) =
                STOCK_FN(cl_mem, clCreateImage3D, (cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, size_t, size_t, size_t, void *, cl_int *));
            if (fn3d) return fn3d(context, flags, image_format, image_desc->image_width, image_desc->image_height,
                                  image_desc->image_depth, image_desc->image_row_pitch, image_desc->image_slice_pitch,
                                  host_ptr, errcode_ret);
        }
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (!image_format || !image_desc) {
        if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_DESCRIPTOR;
        return NULL;
    }

    size_t elem = VIMCLCalcImageElementBytes(image_format);
    size_t w = image_desc->image_width ? image_desc->image_width : 1;
    size_t h = 1, slices = 1;
    switch (image_desc->image_type) {
    case CL_MEM_OBJECT_IMAGE1D:
    case CL_MEM_OBJECT_IMAGE1D_BUFFER:
        h = 1; slices = 1; break;
    case CL_MEM_OBJECT_IMAGE1D_ARRAY:
        h = 1; slices = image_desc->image_array_size ? image_desc->image_array_size : 1; break;
    case CL_MEM_OBJECT_IMAGE2D:
        h = image_desc->image_height ? image_desc->image_height : 1; slices = 1; break;
    case CL_MEM_OBJECT_IMAGE2D_ARRAY:
        h = image_desc->image_height ? image_desc->image_height : 1;
        slices = image_desc->image_array_size ? image_desc->image_array_size : 1; break;
    case CL_MEM_OBJECT_IMAGE3D:
        h = image_desc->image_height ? image_desc->image_height : 1;
        slices = image_desc->image_depth ? image_desc->image_depth : 1; break;
    default:
        if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_DESCRIPTOR;
        return NULL;
    }

    int need_data = ((flags & (CL_MEM_COPY_HOST_PTR | CL_MEM_USE_HOST_PTR)) != 0);
    if (need_data && !host_ptr) {
        if (errcode_ret) *errcode_ret = CL_INVALID_HOST_PTR;
        return NULL;
    }

    size_t tight_row = w * elem;
    size_t tight_slice = tight_row * h;
    size_t tight_total = need_data ? (tight_slice * slices) : 0;

    struct VIMCLImageFormatWire fw = {
        image_format->image_channel_order,
        image_format->image_channel_data_type
    };
    struct VIMCLImageDescWire dw;
    memset(&dw, 0, sizeof(dw));
    dw.image_type = image_desc->image_type;
    dw.image_width = image_desc->image_width;
    dw.image_height = image_desc->image_height;
    dw.image_depth = image_desc->image_depth;
    dw.image_array_size = image_desc->image_array_size;
    dw.image_row_pitch = need_data ? tight_row : 0;
    dw.image_slice_pitch = (need_data && slices > 1) ? tight_slice : 0;
    dw.num_mip_levels = image_desc->num_mip_levels;
    dw.num_samples = image_desc->num_samples;
    if (image_desc->buffer) {
        struct VIMCLObj *bo = VIMCLObjLookup(image_desc->buffer, VIM_CL_OBJ_MEM);
        if (!bo) { if (errcode_ret) *errcode_ret = CL_INVALID_MEM_OBJECT; return NULL; }
        dw.buffer_id = bo->host_id;
    }

    size_t hdr_sz = sizeof(fw) + sizeof(dw);
    if (hdr_sz + tight_total > VIM_CL_MAX_PAYLOAD) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    unsigned char *payload = (unsigned char *)malloc(hdr_sz + tight_total);
    if (!payload) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    memcpy(payload, &fw, sizeof(fw));
    memcpy(payload + sizeof(fw), &dw, sizeof(dw));

    if (need_data) {
        size_t src_rp = image_desc->image_row_pitch ? image_desc->image_row_pitch : tight_row;
        size_t src_sp = image_desc->image_slice_pitch ? image_desc->image_slice_pitch : (src_rp * h);
        const unsigned char *src = (const unsigned char *)host_ptr;
        unsigned char *dst = payload + hdr_sz;
        for (size_t z = 0; z < slices; ++z) {
            for (size_t y = 0; y < h; ++y) {
                memcpy(dst + z * tight_slice + y * tight_row,
                       src + z * src_sp + y * src_rp, tight_row);
            }
        }
    }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_IMAGE;
    req.args[0] = c->host_id;
    req.args[1] = (uint64_t)flags;
    req.payload_bytes = (uint32_t)(hdr_sz + tight_total);

    struct VIMCLResp resp;
    VIMCLCall(&req, payload, &resp, NULL);
    free(payload);

    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;

    struct VIMCLObj *mo = VIMCLObjAlloc(VIM_CL_OBJ_MEM, resp.results[0]);
    if (!mo) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    mo->ctx = context;
    mo->mem_flags = flags;
    mo->mem_type = image_desc->image_type;
    mo->mem_size = tight_slice * slices;
    mo->host_ptr = (flags & CL_MEM_USE_HOST_PTR) ? host_ptr : NULL;
    mo->img_fmt = *image_format;
    mo->img_desc = *image_desc;
    mo->img_elem_bytes = elem;
    clRetainContext(context);
    return (cl_mem)mo;
}

VIM_CL_EXPORT cl_mem clCreateImage2D(cl_context context, cl_mem_flags flags,
                                     const cl_image_format *image_format,
                                     size_t image_width, size_t image_height,
                                     size_t image_row_pitch, void *host_ptr, cl_int *errcode_ret)
{
    if (!VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT)) {
        cl_mem (*fn)(cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, size_t, void *, cl_int *) =
            STOCK_FN(cl_mem, clCreateImage2D, (cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, size_t, void *, cl_int *));
        if (fn) return fn(context, flags, image_format, image_width, image_height, image_row_pitch, host_ptr, errcode_ret);
    }
    cl_image_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE2D;
    desc.image_width = image_width;
    desc.image_height = image_height;
    desc.image_row_pitch = image_row_pitch;
    return clCreateImage(context, flags, image_format, &desc, host_ptr, errcode_ret);
}

VIM_CL_EXPORT cl_mem clCreateImage3D(cl_context context, cl_mem_flags flags,
                                     const cl_image_format *image_format,
                                     size_t image_width, size_t image_height, size_t image_depth,
                                     size_t image_row_pitch, size_t image_slice_pitch,
                                     void *host_ptr, cl_int *errcode_ret)
{
    if (!VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT)) {
        cl_mem (*fn)(cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, size_t, size_t, size_t, void *, cl_int *) =
            STOCK_FN(cl_mem, clCreateImage3D, (cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, size_t, size_t, size_t, void *, cl_int *));
        if (fn) return fn(context, flags, image_format, image_width, image_height, image_depth, image_row_pitch, image_slice_pitch, host_ptr, errcode_ret);
    }
    cl_image_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE3D;
    desc.image_width = image_width;
    desc.image_height = image_height;
    desc.image_depth = image_depth;
    desc.image_row_pitch = image_row_pitch;
    desc.image_slice_pitch = image_slice_pitch;
    return clCreateImage(context, flags, image_format, &desc, host_ptr, errcode_ret);
}

VIM_CL_EXPORT cl_mem clCreateImageFromIOSurface2DAPPLE(cl_context context, cl_mem_flags flags,
                                                       const cl_image_format *image_format,
                                                       size_t image_width, size_t image_height,
                                                       IOSurfaceRef iosurface, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_mem (*fn)(cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, IOSurfaceRef, cl_int *) =
            STOCK_FN(cl_mem, clCreateImageFromIOSurface2DAPPLE,
                     (cl_context, cl_mem_flags, const cl_image_format *, size_t, size_t, IOSurfaceRef, cl_int *));
        if (fn) return fn(context, flags, image_format, image_width, image_height, iosurface, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (!iosurface || !image_format) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    IOSurfaceLock(iosurface, kIOSurfaceLockReadOnly, NULL);
    void *base = IOSurfaceGetBaseAddress(iosurface);
    size_t bpr = IOSurfaceGetBytesPerRow(iosurface);
    cl_mem_flags use_flags = (flags & ~(CL_MEM_USE_HOST_PTR | CL_MEM_ALLOC_HOST_PTR)) | CL_MEM_COPY_HOST_PTR;
    cl_mem m = clCreateImage2D(context, use_flags, image_format, image_width, image_height, bpr, base, errcode_ret);
    IOSurfaceUnlock(iosurface, kIOSurfaceLockReadOnly, NULL);
    if (m) {
        struct VIMCLObj *mo = VIMCLObjLookup(m, VIM_CL_OBJ_MEM);
        if (mo) {
            CFRetain(iosurface);
            mo->iosurface = iosurface;
        }
    }
    return m;
}

VIM_CL_EXPORT cl_mem clCreateImageFromIOSurfaceWithPropertiesAPPLE(cl_context context, cl_mem_flags flags,
                                                                   const cl_image_format *image_format,
                                                                   const cl_image_desc *image_desc,
                                                                   cl_iosurface_properties_APPLE *properties,
                                                                   cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_mem (*fn)(cl_context, cl_mem_flags, const cl_image_format *, const cl_image_desc *,
                     cl_iosurface_properties_APPLE *, cl_int *) =
            STOCK_FN(cl_mem, clCreateImageFromIOSurfaceWithPropertiesAPPLE,
                     (cl_context, cl_mem_flags, const cl_image_format *, const cl_image_desc *,
                      cl_iosurface_properties_APPLE *, cl_int *));
        if (fn) return fn(context, flags, image_format, image_desc, properties, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    IOSurfaceRef surf = NULL;
    if (properties) {
        for (size_t i = 0; properties[i] != 0 && i < 32; i += 2) {
            if (properties[i] == CL_IOSURFACE_REF_APPLE) surf = (IOSurfaceRef)properties[i + 1];
        }
    }
    if (!surf || !image_desc) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    return clCreateImageFromIOSurface2DAPPLE(context, flags, image_format,
        image_desc->image_width, image_desc->image_height, surf, errcode_ret);
}

VIM_CL_EXPORT cl_int clGetSupportedImageFormats(cl_context context, cl_mem_flags flags,
                                                cl_mem_object_type image_type,
                                                cl_uint num_entries, cl_image_format *image_formats,
                                                cl_uint *num_image_formats)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_int (*fn)(cl_context, cl_mem_flags, cl_mem_object_type, cl_uint, cl_image_format *, cl_uint *) =
            STOCK_FN(cl_int, clGetSupportedImageFormats,
                     (cl_context, cl_mem_flags, cl_mem_object_type, cl_uint, cl_image_format *, cl_uint *));
        return fn ? fn(context, flags, image_type, num_entries, image_formats, num_image_formats) : CL_INVALID_CONTEXT;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_SUPPORTED_IMAGE_FORMATS;
    req.args[0] = c->host_id;
    req.args[1] = (uint64_t)flags;
    req.args[2] = (uint64_t)image_type;
    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, NULL, &resp, &payload);
    if (resp.status == CL_SUCCESS) {
        cl_uint count = (cl_uint)resp.results[0];
        if (num_image_formats) *num_image_formats = count;
        if (image_formats && payload) {
            const struct VIMCLImageFormatWire *w = (const struct VIMCLImageFormatWire *)payload;
            cl_uint n = count < num_entries ? count : num_entries;
            for (cl_uint i = 0; i < n; ++i) {
                image_formats[i].image_channel_order = w[i].channel_order;
                image_formats[i].image_channel_data_type = w[i].channel_data_type;
            }
        }
    }
    free(payload);
    return resp.status;
}

VIM_CL_EXPORT cl_int clRetainMemObject(cl_mem memobj)
{
    struct VIMCLObj *m = VIMCLObjLookup(memobj, VIM_CL_OBJ_MEM);
    if (!m) {
        cl_int (*fn)(cl_mem) = STOCK_FN(cl_int, clRetainMemObject, (cl_mem));
        return fn ? fn(memobj) : CL_INVALID_MEM_OBJECT;
    }
    __sync_add_and_fetch(&m->refs, 1);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clReleaseMemObject(cl_mem memobj)
{
    struct VIMCLObj *m = VIMCLObjLookup(memobj, VIM_CL_OBJ_MEM);
    if (!m) {
        cl_int (*fn)(cl_mem) = STOCK_FN(cl_int, clReleaseMemObject, (cl_mem));
        return fn ? fn(memobj) : CL_INVALID_MEM_OBJECT;
    }
    if (__sync_sub_and_fetch(&m->refs, 1) == 0) {
        /* Invoke destructor callbacks in LIFO order per OpenCL 1.1+ spec */
        struct VIMCLDtorRec *dt = m->dtors;
        m->dtors = NULL;
        while (dt) {
            struct VIMCLDtorRec *next = dt->next;
            if (dt->fn) dt->fn(memobj, dt->user_data);
            free(dt);
            dt = next;
        }
        /* Free any leaked map records */
        struct VIMCLMapRec *mr = m->maps;
        while (mr) {
            struct VIMCLMapRec *next = mr->next;
            if (mr->owns_alloc) free(mr->mapped_ptr);
            free(mr);
            mr = next;
        }
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_RELEASE_MEM;
        req.args[0] = m->host_id;
        struct VIMCLResp resp;
        VIMCLCall(&req, NULL, &resp, NULL);

        cl_context ctx = m->ctx;
        cl_mem parent = m->parent_mem;
        IOSurfaceRef surf = m->iosurface;
        VIMCLObjUnregister(m);
        free(m);
        if (surf) CFRelease(surf);
        if (parent) clReleaseMemObject(parent);
        if (ctx) clReleaseContext(ctx);
        return resp.status;
    }
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clSetMemObjectDestructorCallback(cl_mem memobj,
                                                      void (CL_CALLBACK *pfn_notify)(cl_mem, void *),
                                                      void *user_data)
{
    struct VIMCLObj *m = VIMCLObjLookup(memobj, VIM_CL_OBJ_MEM);
    if (!m) {
        cl_int (*fn)(cl_mem, void (CL_CALLBACK *)(cl_mem, void *), void *) =
            STOCK_FN(cl_int, clSetMemObjectDestructorCallback, (cl_mem, void (CL_CALLBACK *)(cl_mem, void *), void *));
        return fn ? fn(memobj, pfn_notify, user_data) : CL_INVALID_MEM_OBJECT;
    }
    if (!pfn_notify) return CL_INVALID_VALUE;
    struct VIMCLDtorRec *rec = (struct VIMCLDtorRec *)malloc(sizeof(*rec));
    if (!rec) return CL_OUT_OF_HOST_MEMORY;
    rec->fn = pfn_notify;
    rec->user_data = user_data;
    pthread_mutex_lock(&vim_cl_obj_lock);
    rec->next = m->dtors;
    m->dtors = rec;
    pthread_mutex_unlock(&vim_cl_obj_lock);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clSetMemObjectDestructorAPPLE(cl_mem memobj,
                                                   void (*pfn_notify)(cl_mem, void *),
                                                   void *user_data)
{
    if (!VIMCLObjLookup(memobj, VIM_CL_OBJ_MEM)) {
        cl_int (*fn)(cl_mem, void (*)(cl_mem, void *), void *) =
            STOCK_FN(cl_int, clSetMemObjectDestructorAPPLE, (cl_mem, void (*)(cl_mem, void *), void *));
        if (fn) return fn(memobj, pfn_notify, user_data);
    }
    return clSetMemObjectDestructorCallback(memobj, pfn_notify, user_data);
}

VIM_CL_EXPORT cl_int clGetMemObjectInfo(cl_mem memobj, cl_mem_info param_name,
                                        size_t param_value_size, void *param_value,
                                        size_t *param_value_size_ret)
{
    struct VIMCLObj *m = VIMCLObjLookup(memobj, VIM_CL_OBJ_MEM);
    if (!m) {
        cl_int (*fn)(cl_mem, cl_mem_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetMemObjectInfo, (cl_mem, cl_mem_info, size_t, void *, size_t *));
        return fn ? fn(memobj, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_MEM_OBJECT;
    }
    switch (param_name) {
    case CL_MEM_TYPE:
        return VIMCLReturnBytes(&m->mem_type, sizeof(m->mem_type), param_value_size, param_value, param_value_size_ret);
    case CL_MEM_FLAGS:
        return VIMCLReturnBytes(&m->mem_flags, sizeof(m->mem_flags), param_value_size, param_value, param_value_size_ret);
    case CL_MEM_SIZE:
        return VIMCLReturnBytes(&m->mem_size, sizeof(m->mem_size), param_value_size, param_value, param_value_size_ret);
    case CL_MEM_HOST_PTR:
        return VIMCLReturnBytes(&m->host_ptr, sizeof(m->host_ptr), param_value_size, param_value, param_value_size_ret);
    case CL_MEM_MAP_COUNT:
        return VIMCLReturnBytes(&m->map_count, sizeof(m->map_count), param_value_size, param_value, param_value_size_ret);
    case CL_MEM_REFERENCE_COUNT: {
        cl_uint rc = (cl_uint)m->refs;
        return VIMCLReturnBytes(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
    }
    case CL_MEM_CONTEXT:
        return VIMCLReturnBytes(&m->ctx, sizeof(m->ctx), param_value_size, param_value, param_value_size_ret);
    case CL_MEM_ASSOCIATED_MEMOBJECT:
        return VIMCLReturnBytes(&m->parent_mem, sizeof(m->parent_mem), param_value_size, param_value, param_value_size_ret);
    case CL_MEM_OFFSET:
        return VIMCLReturnBytes(&m->mem_offset, sizeof(m->mem_offset), param_value_size, param_value, param_value_size_ret);
    default: {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_GET_MEM_INFO;
        req.args[0] = m->host_id;
        req.args[1] = (uint64_t)param_name;
        struct VIMCLResp resp;
        void *payload = NULL;
        VIMCLCall(&req, NULL, &resp, &payload);
        if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
        cl_int r = VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
        free(payload);
        return r;
    }
    }
}

VIM_CL_EXPORT cl_int clGetImageInfo(cl_mem image, cl_image_info param_name,
                                    size_t param_value_size, void *param_value,
                                    size_t *param_value_size_ret)
{
    struct VIMCLObj *m = VIMCLObjLookup(image, VIM_CL_OBJ_MEM);
    if (!m) {
        cl_int (*fn)(cl_mem, cl_image_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetImageInfo, (cl_mem, cl_image_info, size_t, void *, size_t *));
        return fn ? fn(image, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_MEM_OBJECT;
    }
    if (param_name == CL_IMAGE_BUFFER) {
        cl_mem b = m->img_desc.buffer;
        return VIMCLReturnBytes(&b, sizeof(b), param_value_size, param_value, param_value_size_ret);
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_IMAGE_INFO;
    req.args[0] = m->host_id;
    req.args[1] = (uint64_t)param_name;
    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, NULL, &resp, &payload);
    if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }

    int is_sizet = (param_name == CL_IMAGE_ELEMENT_SIZE || param_name == CL_IMAGE_ROW_PITCH ||
                    param_name == CL_IMAGE_SLICE_PITCH || param_name == CL_IMAGE_WIDTH ||
                    param_name == CL_IMAGE_HEIGHT || param_name == CL_IMAGE_DEPTH ||
                    param_name == CL_IMAGE_ARRAY_SIZE);
    cl_int r = is_sizet
        ? VIMCLReturnHostSizeT(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret)
        : VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
    free(payload);
    return r;
}

/* =========================================================================
 * Sampler APIs
 * ========================================================================= */
VIM_CL_EXPORT cl_sampler clCreateSampler(cl_context context, cl_bool normalized_coords,
                                         cl_addressing_mode addressing_mode,
                                         cl_filter_mode filter_mode, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_sampler (*fn)(cl_context, cl_bool, cl_addressing_mode, cl_filter_mode, cl_int *) =
            STOCK_FN(cl_sampler, clCreateSampler, (cl_context, cl_bool, cl_addressing_mode, cl_filter_mode, cl_int *));
        if (fn) return fn(context, normalized_coords, addressing_mode, filter_mode, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_SAMPLER;
    req.args[0] = c->host_id;
    req.args[1] = (uint64_t)normalized_coords;
    req.args[2] = (uint64_t)addressing_mode;
    req.args[3] = (uint64_t)filter_mode;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;

    struct VIMCLObj *so = VIMCLObjAlloc(VIM_CL_OBJ_SAMPLER, resp.results[0]);
    if (!so) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    so->ctx = context;
    so->smp_norm = normalized_coords;
    so->smp_addr = addressing_mode;
    so->smp_filt = filter_mode;
    clRetainContext(context);
    return (cl_sampler)so;
}

VIM_CL_EXPORT cl_int clRetainSampler(cl_sampler sampler)
{
    struct VIMCLObj *s = VIMCLObjLookup(sampler, VIM_CL_OBJ_SAMPLER);
    if (!s) {
        cl_int (*fn)(cl_sampler) = STOCK_FN(cl_int, clRetainSampler, (cl_sampler));
        return fn ? fn(sampler) : CL_INVALID_SAMPLER;
    }
    __sync_add_and_fetch(&s->refs, 1);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clReleaseSampler(cl_sampler sampler)
{
    struct VIMCLObj *s = VIMCLObjLookup(sampler, VIM_CL_OBJ_SAMPLER);
    if (!s) {
        cl_int (*fn)(cl_sampler) = STOCK_FN(cl_int, clReleaseSampler, (cl_sampler));
        return fn ? fn(sampler) : CL_INVALID_SAMPLER;
    }
    if (__sync_sub_and_fetch(&s->refs, 1) == 0) {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_RELEASE_SAMPLER;
        req.args[0] = s->host_id;
        struct VIMCLResp resp;
        VIMCLCall(&req, NULL, &resp, NULL);
        cl_context ctx = s->ctx;
        VIMCLObjUnregister(s);
        free(s);
        if (ctx) clReleaseContext(ctx);
        return resp.status;
    }
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clGetSamplerInfo(cl_sampler sampler, cl_sampler_info param_name,
                                      size_t param_value_size, void *param_value,
                                      size_t *param_value_size_ret)
{
    struct VIMCLObj *s = VIMCLObjLookup(sampler, VIM_CL_OBJ_SAMPLER);
    if (!s) {
        cl_int (*fn)(cl_sampler, cl_sampler_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetSamplerInfo, (cl_sampler, cl_sampler_info, size_t, void *, size_t *));
        return fn ? fn(sampler, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_SAMPLER;
    }
    switch (param_name) {
    case CL_SAMPLER_REFERENCE_COUNT: {
        cl_uint rc = (cl_uint)s->refs;
        return VIMCLReturnBytes(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
    }
    case CL_SAMPLER_CONTEXT:
        return VIMCLReturnBytes(&s->ctx, sizeof(s->ctx), param_value_size, param_value, param_value_size_ret);
    case CL_SAMPLER_NORMALIZED_COORDS:
        return VIMCLReturnBytes(&s->smp_norm, sizeof(s->smp_norm), param_value_size, param_value, param_value_size_ret);
    case CL_SAMPLER_ADDRESSING_MODE:
        return VIMCLReturnBytes(&s->smp_addr, sizeof(s->smp_addr), param_value_size, param_value, param_value_size_ret);
    case CL_SAMPLER_FILTER_MODE:
        return VIMCLReturnBytes(&s->smp_filt, sizeof(s->smp_filt), param_value_size, param_value, param_value_size_ret);
    default:
        return CL_INVALID_VALUE;
    }
}

/* =========================================================================
 * Program APIs
 * ========================================================================= */
VIM_CL_EXPORT cl_program clCreateProgramWithSource(cl_context context, cl_uint count,
                                                   const char **strings, const size_t *lengths,
                                                   cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_program (*fn)(cl_context, cl_uint, const char **, const size_t *, cl_int *) =
            STOCK_FN(cl_program, clCreateProgramWithSource, (cl_context, cl_uint, const char **, const size_t *, cl_int *));
        if (fn) return fn(context, count, strings, lengths, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (count == 0 || !strings) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    size_t total = 0;
    for (cl_uint i = 0; i < count; ++i) {
        if (!strings[i]) { if (errcode_ret) *errcode_ret = CL_INVALID_VALUE; return NULL; }
        total += (lengths && lengths[i]) ? lengths[i] : strlen(strings[i]);
    }
    char *joined = (char *)malloc(total + 1);
    if (!joined) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    size_t pos = 0;
    for (cl_uint i = 0; i < count; ++i) {
        size_t l = (lengths && lengths[i]) ? lengths[i] : strlen(strings[i]);
        memcpy(joined + pos, strings[i], l);
        pos += l;
    }
    joined[total] = '\0';

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_PROGRAM_SOURCE;
    req.args[0] = c->host_id;
    req.payload_bytes = (uint32_t)total;
    struct VIMCLResp resp;
    VIMCLCall(&req, joined, &resp, NULL);

    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) {
        free(joined);
        return NULL;
    }
    struct VIMCLObj *po = VIMCLObjAlloc(VIM_CL_OBJ_PROGRAM, resp.results[0]);
    if (!po) { free(joined); if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    po->ctx = context;
    po->num_devs = c->num_devs;
    for (cl_uint i = 0; i < c->num_devs; ++i) po->devs[i] = c->devs[i];
    po->source = joined;
    po->source_len = total;
    clRetainContext(context);
    return (cl_program)po;
}

VIM_CL_EXPORT cl_program clCreateProgramWithBinary(cl_context context, cl_uint num_devices,
                                                   const cl_device_id *device_list,
                                                   const size_t *lengths, const unsigned char **binaries,
                                                   cl_int *binary_status, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_program (*fn)(cl_context, cl_uint, const cl_device_id *, const size_t *,
                         const unsigned char **, cl_int *, cl_int *) =
            STOCK_FN(cl_program, clCreateProgramWithBinary,
                     (cl_context, cl_uint, const cl_device_id *, const size_t *,
                      const unsigned char **, cl_int *, cl_int *));
        if (fn) return fn(context, num_devices, device_list, lengths, binaries, binary_status, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (num_devices == 0 || !device_list || !lengths || !binaries || !binaries[0]) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    struct VIMCLObj *d = VIMCLObjLookup(device_list[0], VIM_CL_OBJ_DEVICE);
    if (!d) { if (errcode_ret) *errcode_ret = CL_INVALID_DEVICE; return NULL; }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_PROGRAM_BINARY;
    req.args[0] = c->host_id;
    req.args[1] = d->host_id;
    req.payload_bytes = (uint32_t)lengths[0];
    struct VIMCLResp resp;
    VIMCLCall(&req, binaries[0], &resp, NULL);
    if (binary_status) binary_status[0] = (cl_int)(int64_t)resp.results[1];
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;

    struct VIMCLObj *po = VIMCLObjAlloc(VIM_CL_OBJ_PROGRAM, resp.results[0]);
    if (!po) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    po->ctx = context;
    po->num_devs = 1;
    po->devs[0] = device_list[0];
    clRetainContext(context);
    return (cl_program)po;
}

VIM_CL_EXPORT cl_program clCreateProgramWithBuiltInKernels(cl_context context, cl_uint num_devices,
                                                           const cl_device_id *device_list,
                                                           const char *kernel_names, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_program (*fn)(cl_context, cl_uint, const cl_device_id *, const char *, cl_int *) =
            STOCK_FN(cl_program, clCreateProgramWithBuiltInKernels,
                     (cl_context, cl_uint, const cl_device_id *, const char *, cl_int *));
        if (fn) return fn(context, num_devices, device_list, kernel_names, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (num_devices == 0 || !device_list || !kernel_names) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    struct VIMCLObj *d = VIMCLObjLookup(device_list[0], VIM_CL_OBJ_DEVICE);
    if (!d) { if (errcode_ret) *errcode_ret = CL_INVALID_DEVICE; return NULL; }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_PROGRAM_BUILTINS;
    req.args[0] = c->host_id;
    req.args[1] = d->host_id;
    req.payload_bytes = (uint32_t)strlen(kernel_names);
    struct VIMCLResp resp;
    VIMCLCall(&req, kernel_names, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;

    struct VIMCLObj *po = VIMCLObjAlloc(VIM_CL_OBJ_PROGRAM, resp.results[0]);
    if (!po) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    po->ctx = context;
    po->num_devs = 1;
    po->devs[0] = device_list[0];
    clRetainContext(context);
    return (cl_program)po;
}

VIM_CL_EXPORT cl_int clRetainProgram(cl_program program)
{
    struct VIMCLObj *p = VIMCLObjLookup(program, VIM_CL_OBJ_PROGRAM);
    if (!p) {
        cl_int (*fn)(cl_program) = STOCK_FN(cl_int, clRetainProgram, (cl_program));
        return fn ? fn(program) : CL_INVALID_PROGRAM;
    }
    __sync_add_and_fetch(&p->refs, 1);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clReleaseProgram(cl_program program)
{
    struct VIMCLObj *p = VIMCLObjLookup(program, VIM_CL_OBJ_PROGRAM);
    if (!p) {
        cl_int (*fn)(cl_program) = STOCK_FN(cl_int, clReleaseProgram, (cl_program));
        return fn ? fn(program) : CL_INVALID_PROGRAM;
    }
    if (__sync_sub_and_fetch(&p->refs, 1) == 0) {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_RELEASE_PROGRAM;
        req.args[0] = p->host_id;
        struct VIMCLResp resp;
        VIMCLCall(&req, NULL, &resp, NULL);
        cl_context ctx = p->ctx;
        VIMCLObjUnregister(p);
        free(p->source);
        free(p);
        if (ctx) clReleaseContext(ctx);
        return resp.status;
    }
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clBuildProgram(cl_program program, cl_uint num_devices,
                                    const cl_device_id *device_list, const char *options,
                                    void (CL_CALLBACK *pfn_notify)(cl_program, void *),
                                    void *user_data)
{
    struct VIMCLObj *p = VIMCLObjLookup(program, VIM_CL_OBJ_PROGRAM);
    if (!p) {
        cl_int (*fn)(cl_program, cl_uint, const cl_device_id *, const char *,
                     void (CL_CALLBACK *)(cl_program, void *), void *) =
            STOCK_FN(cl_int, clBuildProgram,
                     (cl_program, cl_uint, const cl_device_id *, const char *,
                      void (CL_CALLBACK *)(cl_program, void *), void *));
        return fn ? fn(program, num_devices, device_list, options, pfn_notify, user_data) : CL_INVALID_PROGRAM;
    }
    if (num_devices > 8 || (num_devices > 0 && !device_list) || (num_devices == 0 && device_list != NULL))
        return CL_INVALID_VALUE;

    uint64_t dids[8];
    for (cl_uint i = 0; i < num_devices; ++i) {
        struct VIMCLObj *d = VIMCLObjLookup(device_list[i], VIM_CL_OBJ_DEVICE);
        if (!d) return CL_INVALID_DEVICE;
        dids[i] = d->host_id;
    }
    size_t opt_len = options ? strlen(options) : 0;
    size_t pay_sz = num_devices * sizeof(uint64_t) + opt_len;
    unsigned char *payload = pay_sz ? (unsigned char *)malloc(pay_sz) : NULL;
    if (pay_sz && !payload) return CL_OUT_OF_HOST_MEMORY;
    if (num_devices) memcpy(payload, dids, num_devices * sizeof(uint64_t));
    if (opt_len) memcpy(payload + num_devices * sizeof(uint64_t), options, opt_len);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_BUILD_PROGRAM;
    req.args[0] = p->host_id;
    req.args[1] = num_devices;
    req.payload_bytes = (uint32_t)pay_sz;
    struct VIMCLResp resp;
    VIMCLCall(&req, payload, &resp, NULL);
    free(payload);

    if (pfn_notify) pfn_notify(program, user_data);
    return resp.status;
}

VIM_CL_EXPORT cl_int clCompileProgram(cl_program program, cl_uint num_devices,
                                      const cl_device_id *device_list, const char *options,
                                      cl_uint num_input_headers, const cl_program *input_headers,
                                      const char **header_include_names,
                                      void (CL_CALLBACK *pfn_notify)(cl_program, void *),
                                      void *user_data)
{
    struct VIMCLObj *p = VIMCLObjLookup(program, VIM_CL_OBJ_PROGRAM);
    if (!p) {
        cl_int (*fn)(cl_program, cl_uint, const cl_device_id *, const char *,
                     cl_uint, const cl_program *, const char **,
                     void (CL_CALLBACK *)(cl_program, void *), void *) =
            STOCK_FN(cl_int, clCompileProgram,
                     (cl_program, cl_uint, const cl_device_id *, const char *,
                      cl_uint, const cl_program *, const char **,
                      void (CL_CALLBACK *)(cl_program, void *), void *));
        return fn ? fn(program, num_devices, device_list, options, num_input_headers,
                       input_headers, header_include_names, pfn_notify, user_data) : CL_INVALID_PROGRAM;
    }
    if (num_devices > 8 || num_input_headers > 64) return CL_INVALID_VALUE;

    size_t opt_len = options ? strlen(options) : 0;
    size_t total = num_devices * 8 + opt_len;
    for (cl_uint i = 0; i < num_input_headers; ++i) {
        if (!input_headers || !header_include_names || !header_include_names[i]) return CL_INVALID_VALUE;
        total += 12 + strlen(header_include_names[i]);
    }
    unsigned char *payload = total ? (unsigned char *)malloc(total) : NULL;
    if (total && !payload) return CL_OUT_OF_HOST_MEMORY;
    size_t pos = 0;
    for (cl_uint i = 0; i < num_devices; ++i) {
        struct VIMCLObj *d = VIMCLObjLookup(device_list[i], VIM_CL_OBJ_DEVICE);
        if (!d) { free(payload); return CL_INVALID_DEVICE; }
        memcpy(payload + pos, &d->host_id, 8); pos += 8;
    }
    if (opt_len) { memcpy(payload + pos, options, opt_len); pos += opt_len; }
    for (cl_uint i = 0; i < num_input_headers; ++i) {
        struct VIMCLObj *hp = VIMCLObjLookup(input_headers[i], VIM_CL_OBJ_PROGRAM);
        if (!hp) { free(payload); return CL_INVALID_PROGRAM; }
        uint32_t nl = (uint32_t)strlen(header_include_names[i]);
        memcpy(payload + pos, &hp->host_id, 8); pos += 8;
        memcpy(payload + pos, &nl, 4); pos += 4;
        memcpy(payload + pos, header_include_names[i], nl); pos += nl;
    }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_COMPILE_PROGRAM;
    req.args[0] = p->host_id;
    req.args[1] = num_devices;
    req.args[2] = num_input_headers;
    req.args[3] = (uint64_t)opt_len;
    req.payload_bytes = (uint32_t)pos;
    struct VIMCLResp resp;
    VIMCLCall(&req, payload, &resp, NULL);
    free(payload);

    if (pfn_notify) pfn_notify(program, user_data);
    return resp.status;
}

VIM_CL_EXPORT cl_program clLinkProgram(cl_context context, cl_uint num_devices,
                                       const cl_device_id *device_list, const char *options,
                                       cl_uint num_input_programs, const cl_program *input_programs,
                                       void (CL_CALLBACK *pfn_notify)(cl_program, void *),
                                       void *user_data, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_program (*fn)(cl_context, cl_uint, const cl_device_id *, const char *,
                         cl_uint, const cl_program *,
                         void (CL_CALLBACK *)(cl_program, void *), void *, cl_int *) =
            STOCK_FN(cl_program, clLinkProgram,
                     (cl_context, cl_uint, const cl_device_id *, const char *,
                      cl_uint, const cl_program *,
                      void (CL_CALLBACK *)(cl_program, void *), void *, cl_int *));
        if (fn) return fn(context, num_devices, device_list, options, num_input_programs,
                          input_programs, pfn_notify, user_data, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (num_devices > 8 || num_input_programs == 0 || num_input_programs > 64 || !input_programs) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    size_t opt_len = options ? strlen(options) : 0;
    size_t total = (num_devices + num_input_programs) * 8 + opt_len;
    unsigned char *payload = (unsigned char *)malloc(total);
    if (!payload) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    size_t pos = 0;
    for (cl_uint i = 0; i < num_devices; ++i) {
        struct VIMCLObj *d = VIMCLObjLookup(device_list[i], VIM_CL_OBJ_DEVICE);
        if (!d) { free(payload); if (errcode_ret) *errcode_ret = CL_INVALID_DEVICE; return NULL; }
        memcpy(payload + pos, &d->host_id, 8); pos += 8;
    }
    for (cl_uint i = 0; i < num_input_programs; ++i) {
        struct VIMCLObj *ip = VIMCLObjLookup(input_programs[i], VIM_CL_OBJ_PROGRAM);
        if (!ip) { free(payload); if (errcode_ret) *errcode_ret = CL_INVALID_PROGRAM; return NULL; }
        memcpy(payload + pos, &ip->host_id, 8); pos += 8;
    }
    if (opt_len) { memcpy(payload + pos, options, opt_len); pos += opt_len; }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_LINK_PROGRAM;
    req.args[0] = c->host_id;
    req.args[1] = num_devices;
    req.args[2] = num_input_programs;
    req.args[3] = (uint64_t)opt_len;
    req.payload_bytes = (uint32_t)pos;
    struct VIMCLResp resp;
    VIMCLCall(&req, payload, &resp, NULL);
    free(payload);

    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;
    struct VIMCLObj *po = VIMCLObjAlloc(VIM_CL_OBJ_PROGRAM, resp.results[0]);
    if (!po) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    po->ctx = context;
    po->num_devs = c->num_devs;
    for (cl_uint i = 0; i < c->num_devs; ++i) po->devs[i] = c->devs[i];
    clRetainContext(context);
    if (pfn_notify) pfn_notify((cl_program)po, user_data);
    return (cl_program)po;
}

VIM_CL_EXPORT cl_int clGetProgramInfo(cl_program program, cl_program_info param_name,
                                      size_t param_value_size, void *param_value,
                                      size_t *param_value_size_ret)
{
    struct VIMCLObj *p = VIMCLObjLookup(program, VIM_CL_OBJ_PROGRAM);
    if (!p) {
        cl_int (*fn)(cl_program, cl_program_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetProgramInfo, (cl_program, cl_program_info, size_t, void *, size_t *));
        return fn ? fn(program, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_PROGRAM;
    }
    switch (param_name) {
    case CL_PROGRAM_REFERENCE_COUNT: {
        cl_uint rc = (cl_uint)p->refs;
        return VIMCLReturnBytes(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
    }
    case CL_PROGRAM_CONTEXT:
        return VIMCLReturnBytes(&p->ctx, sizeof(p->ctx), param_value_size, param_value, param_value_size_ret);
    case CL_PROGRAM_NUM_DEVICES:
        return VIMCLReturnBytes(&p->num_devs, sizeof(p->num_devs), param_value_size, param_value, param_value_size_ret);
    case CL_PROGRAM_DEVICES:
        return VIMCLReturnBytes(p->devs, p->num_devs * sizeof(cl_device_id), param_value_size, param_value, param_value_size_ret);
    case CL_PROGRAM_SOURCE: {
        const char *src = p->source ? p->source : "";
        size_t len = p->source ? (p->source_len + 1) : 1;
        return VIMCLReturnBytes(src, len, param_value_size, param_value, param_value_size_ret);
    }
    case CL_PROGRAM_BINARIES: {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_GET_PROGRAM_INFO;
        req.args[0] = p->host_id;
        req.args[1] = (uint64_t)param_name;
        struct VIMCLResp resp;
        void *payload = NULL;
        VIMCLCall(&req, NULL, &resp, &payload);
        if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
        size_t ptrs_sz = p->num_devs * sizeof(unsigned char *);
        if (param_value_size_ret) *param_value_size_ret = ptrs_sz;
        if (param_value && param_value_size >= sizeof(unsigned char *)) {
            unsigned char **dsts = (unsigned char **)param_value;
            if (dsts[0] && payload && resp.payload_bytes) {
                memcpy(dsts[0], payload, resp.payload_bytes);
            }
        }
        free(payload);
        return CL_SUCCESS;
    }
    default: {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_GET_PROGRAM_INFO;
        req.args[0] = p->host_id;
        req.args[1] = (uint64_t)param_name;
        struct VIMCLResp resp;
        void *payload = NULL;
        VIMCLCall(&req, NULL, &resp, &payload);
        if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
        int is_sizet = (param_name == CL_PROGRAM_BINARY_SIZES || param_name == CL_PROGRAM_NUM_KERNELS);
        cl_int r = is_sizet
            ? VIMCLReturnHostSizeT(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret)
            : VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
        free(payload);
        return r;
    }
    }
}

VIM_CL_EXPORT cl_int clGetProgramBuildInfo(cl_program program, cl_device_id device,
                                           cl_program_build_info param_name,
                                           size_t param_value_size, void *param_value,
                                           size_t *param_value_size_ret)
{
    struct VIMCLObj *p = VIMCLObjLookup(program, VIM_CL_OBJ_PROGRAM);
    if (!p) {
        cl_int (*fn)(cl_program, cl_device_id, cl_program_build_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetProgramBuildInfo,
                     (cl_program, cl_device_id, cl_program_build_info, size_t, void *, size_t *));
        return fn ? fn(program, device, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_PROGRAM;
    }
    struct VIMCLObj *d = VIMCLObjLookup(device, VIM_CL_OBJ_DEVICE);
    if (!d) return CL_INVALID_DEVICE;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_PROGRAM_BUILD_INFO;
    req.args[0] = p->host_id;
    req.args[1] = d->host_id;
    req.args[2] = (uint64_t)param_name;
    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, NULL, &resp, &payload);
    if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
    cl_int r = VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
    free(payload);
    return r;
}

VIM_CL_EXPORT cl_int clUnloadCompiler(void)
{
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_UNLOAD_COMPILER;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    cl_int (*fn)(void) = STOCK_FN(cl_int, clUnloadCompiler, (void));
    if (fn) fn();
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clUnloadPlatformCompiler(cl_platform_id platform)
{
    (void)platform;
    return clUnloadCompiler();
}

/* =========================================================================
 * Kernel APIs
 * ========================================================================= */
VIM_CL_EXPORT cl_kernel clCreateKernel(cl_program program, const char *kernel_name, cl_int *errcode_ret)
{
    struct VIMCLObj *p = VIMCLObjLookup(program, VIM_CL_OBJ_PROGRAM);
    if (!p) {
        cl_kernel (*fn)(cl_program, const char *, cl_int *) =
            STOCK_FN(cl_kernel, clCreateKernel, (cl_program, const char *, cl_int *));
        if (fn) return fn(program, kernel_name, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_PROGRAM;
        return NULL;
    }
    if (!kernel_name) { if (errcode_ret) *errcode_ret = CL_INVALID_VALUE; return NULL; }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_KERNEL;
    req.args[0] = p->host_id;
    req.payload_bytes = (uint32_t)strlen(kernel_name);
    struct VIMCLResp resp;
    VIMCLCall(&req, kernel_name, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;

    struct VIMCLObj *ko = VIMCLObjAlloc(VIM_CL_OBJ_KERNEL, resp.results[0]);
    if (!ko) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    ko->ctx = p->ctx;
    ko->prog = program;
    clRetainProgram(program);
    return (cl_kernel)ko;
}

VIM_CL_EXPORT cl_int clCreateKernelsInProgram(cl_program program, cl_uint num_kernels,
                                              cl_kernel *kernels, cl_uint *num_kernels_ret)
{
    struct VIMCLObj *p = VIMCLObjLookup(program, VIM_CL_OBJ_PROGRAM);
    if (!p) {
        cl_int (*fn)(cl_program, cl_uint, cl_kernel *, cl_uint *) =
            STOCK_FN(cl_int, clCreateKernelsInProgram, (cl_program, cl_uint, cl_kernel *, cl_uint *));
        return fn ? fn(program, num_kernels, kernels, num_kernels_ret) : CL_INVALID_PROGRAM;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_KERNELS_IN_PROGRAM;
    req.args[0] = p->host_id;
    req.args[1] = kernels ? 1 : 0;
    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, NULL, &resp, &payload);
    if (resp.status == CL_SUCCESS) {
        cl_uint count = (cl_uint)resp.results[0];
        if (num_kernels_ret) *num_kernels_ret = count;
        if (kernels && payload) {
            const uint64_t *ids = (const uint64_t *)payload;
            cl_uint n = count < num_kernels ? count : num_kernels;
            for (cl_uint i = 0; i < n; ++i) {
                struct VIMCLObj *ko = VIMCLObjAlloc(VIM_CL_OBJ_KERNEL, ids[i]);
                if (ko) {
                    ko->ctx = p->ctx;
                    ko->prog = program;
                    clRetainProgram(program);
                }
                kernels[i] = (cl_kernel)ko;
            }
        }
    }
    free(payload);
    return resp.status;
}

VIM_CL_EXPORT cl_int clRetainKernel(cl_kernel kernel)
{
    struct VIMCLObj *k = VIMCLObjLookup(kernel, VIM_CL_OBJ_KERNEL);
    if (!k) {
        cl_int (*fn)(cl_kernel) = STOCK_FN(cl_int, clRetainKernel, (cl_kernel));
        return fn ? fn(kernel) : CL_INVALID_KERNEL;
    }
    __sync_add_and_fetch(&k->refs, 1);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clReleaseKernel(cl_kernel kernel)
{
    struct VIMCLObj *k = VIMCLObjLookup(kernel, VIM_CL_OBJ_KERNEL);
    if (!k) {
        cl_int (*fn)(cl_kernel) = STOCK_FN(cl_int, clReleaseKernel, (cl_kernel));
        return fn ? fn(kernel) : CL_INVALID_KERNEL;
    }
    if (__sync_sub_and_fetch(&k->refs, 1) == 0) {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_RELEASE_KERNEL;
        req.args[0] = k->host_id;
        struct VIMCLResp resp;
        VIMCLCall(&req, NULL, &resp, NULL);
        cl_program prog = k->prog;
        VIMCLObjUnregister(k);
        free(k);
        if (prog) clReleaseProgram(prog);
        return resp.status;
    }
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clSetKernelArg(cl_kernel kernel, cl_uint arg_index,
                                    size_t arg_size, const void *arg_value)
{
    struct VIMCLObj *k = VIMCLObjLookup(kernel, VIM_CL_OBJ_KERNEL);
    if (!k) {
        cl_int (*fn)(cl_kernel, cl_uint, size_t, const void *) =
            STOCK_FN(cl_int, clSetKernelArg, (cl_kernel, cl_uint, size_t, const void *));
        return fn ? fn(kernel, arg_index, arg_size, arg_value) : CL_INVALID_KERNEL;
    }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_SET_KERNEL_ARG;
    req.args[0] = k->host_id;
    req.args[1] = arg_index;
    req.args[3] = (uint64_t)arg_size;

    const void *payload = NULL;
    if (arg_value == NULL) {
        req.args[2] = VIM_CL_ARG_LOCAL;
    } else if (arg_size == sizeof(void *)) {
        void *maybe_ptr = NULL;
        memcpy(&maybe_ptr, arg_value, sizeof(void *));
        struct VIMCLObj *obj = VIMCLObjLookup(maybe_ptr, VIM_CL_OBJ_NONE);
        if (obj && obj->kind == VIM_CL_OBJ_MEM) {
            req.args[2] = VIM_CL_ARG_MEM;
            req.args[4] = obj->host_id;
        } else if (obj && obj->kind == VIM_CL_OBJ_SAMPLER) {
            req.args[2] = VIM_CL_ARG_SAMPLER;
            req.args[4] = obj->host_id;
        } else {
            req.args[2] = VIM_CL_ARG_VALUE;
            req.payload_bytes = (uint32_t)arg_size;
            payload = arg_value;
        }
    } else {
        req.args[2] = VIM_CL_ARG_VALUE;
        req.payload_bytes = (uint32_t)arg_size;
        payload = arg_value;
    }

    struct VIMCLResp resp;
    VIMCLCall(&req, payload, &resp, NULL);
    return resp.status;
}

VIM_CL_EXPORT cl_int clGetKernelInfo(cl_kernel kernel, cl_kernel_info param_name,
                                     size_t param_value_size, void *param_value,
                                     size_t *param_value_size_ret)
{
    struct VIMCLObj *k = VIMCLObjLookup(kernel, VIM_CL_OBJ_KERNEL);
    if (!k) {
        cl_int (*fn)(cl_kernel, cl_kernel_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetKernelInfo, (cl_kernel, cl_kernel_info, size_t, void *, size_t *));
        return fn ? fn(kernel, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_KERNEL;
    }
    switch (param_name) {
    case CL_KERNEL_REFERENCE_COUNT: {
        cl_uint rc = (cl_uint)k->refs;
        return VIMCLReturnBytes(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
    }
    case CL_KERNEL_CONTEXT:
        return VIMCLReturnBytes(&k->ctx, sizeof(k->ctx), param_value_size, param_value, param_value_size_ret);
    case CL_KERNEL_PROGRAM:
        return VIMCLReturnBytes(&k->prog, sizeof(k->prog), param_value_size, param_value, param_value_size_ret);
    default: {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_GET_KERNEL_INFO;
        req.args[0] = k->host_id;
        req.args[1] = (uint64_t)param_name;
        struct VIMCLResp resp;
        void *payload = NULL;
        VIMCLCall(&req, NULL, &resp, &payload);
        if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
        cl_int r = VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
        free(payload);
        return r;
    }
    }
}

VIM_CL_EXPORT cl_int clGetKernelArgInfo(cl_kernel kernel, cl_uint arg_indx,
                                        cl_kernel_arg_info param_name,
                                        size_t param_value_size, void *param_value,
                                        size_t *param_value_size_ret)
{
    struct VIMCLObj *k = VIMCLObjLookup(kernel, VIM_CL_OBJ_KERNEL);
    if (!k) {
        cl_int (*fn)(cl_kernel, cl_uint, cl_kernel_arg_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetKernelArgInfo, (cl_kernel, cl_uint, cl_kernel_arg_info, size_t, void *, size_t *));
        return fn ? fn(kernel, arg_indx, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_KERNEL;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_KERNEL_ARG_INFO;
    req.args[0] = k->host_id;
    req.args[1] = arg_indx;
    req.args[2] = (uint64_t)param_name;
    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, NULL, &resp, &payload);
    if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
    cl_int r = VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
    free(payload);
    return r;
}

VIM_CL_EXPORT cl_int clGetKernelWorkGroupInfo(cl_kernel kernel, cl_device_id device,
                                              cl_kernel_work_group_info param_name,
                                              size_t param_value_size, void *param_value,
                                              size_t *param_value_size_ret)
{
    struct VIMCLObj *k = VIMCLObjLookup(kernel, VIM_CL_OBJ_KERNEL);
    if (!k) {
        cl_int (*fn)(cl_kernel, cl_device_id, cl_kernel_work_group_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetKernelWorkGroupInfo,
                     (cl_kernel, cl_device_id, cl_kernel_work_group_info, size_t, void *, size_t *));
        return fn ? fn(kernel, device, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_KERNEL;
    }
    uint64_t dev_hid = 0;
    if (device) {
        struct VIMCLObj *d = VIMCLObjLookup(device, VIM_CL_OBJ_DEVICE);
        if (!d) return CL_INVALID_DEVICE;
        dev_hid = d->host_id;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_KERNEL_WG_INFO;
    req.args[0] = k->host_id;
    req.args[1] = dev_hid;
    req.args[2] = (uint64_t)param_name;
    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, NULL, &resp, &payload);
    if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }

    int is_sizet = (param_name == CL_KERNEL_WORK_GROUP_SIZE ||
                    param_name == CL_KERNEL_COMPILE_WORK_GROUP_SIZE ||
                    param_name == CL_KERNEL_PREFERRED_WORK_GROUP_SIZE_MULTIPLE ||
                    param_name == CL_KERNEL_GLOBAL_WORK_SIZE);
    cl_int r = is_sizet
        ? VIMCLReturnHostSizeT(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret)
        : VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
    free(payload);
    return r;
}

/* =========================================================================
 * Execution & Data Transfer Enqueue APIs
 * ========================================================================= */
VIM_CL_EXPORT cl_int clEnqueueNDRangeKernel(cl_command_queue command_queue, cl_kernel kernel,
                                            cl_uint work_dim, const size_t *global_work_offset,
                                            const size_t *global_work_size, const size_t *local_work_size,
                                            cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                            cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *,
                     const size_t *, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueNDRangeKernel,
                     (cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *,
                      const size_t *, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, kernel, work_dim, global_work_offset, global_work_size,
                       local_work_size, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *k = VIMCLObjLookup(kernel, VIM_CL_OBJ_KERNEL);
    if (!k) return CL_INVALID_KERNEL;
    if (work_dim < 1 || work_dim > 3 || !global_work_size) return CL_INVALID_WORK_DIMENSION;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLNDRangeWire nd;
    memset(&nd, 0, sizeof(nd));
    nd.work_dim = work_dim;
    nd.has_offset = global_work_offset != NULL;
    nd.has_local = local_work_size != NULL;
    nd.num_wait_events = num_events_in_wait_list;
    for (cl_uint i = 0; i < work_dim; ++i) {
        nd.global_size[i] = (uint64_t)global_work_size[i];
        if (global_work_offset) nd.global_offset[i] = (uint64_t)global_work_offset[i];
        if (local_work_size) nd.local_size[i] = (uint64_t)local_work_size[i];
    }

    unsigned char buf[sizeof(nd) + 64 * 8];
    memcpy(buf, &nd, sizeof(nd));
    if (num_events_in_wait_list) memcpy(buf + sizeof(nd), wids, num_events_in_wait_list * 8);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_NDRANGE;
    req.args[0] = q->host_id;
    req.args[1] = k->host_id;
    req.args[2] = event != NULL;
    req.payload_bytes = (uint32_t)(sizeof(nd) + num_events_in_wait_list * 8);

    struct VIMCLResp resp;
    VIMCLCall(&req, buf, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_NDRANGE_KERNEL, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueTask(cl_command_queue command_queue, cl_kernel kernel,
                                   cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                   cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_kernel, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueTask, (cl_command_queue, cl_kernel, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, kernel, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *k = VIMCLObjLookup(kernel, VIM_CL_OBJ_KERNEL);
    if (!k) return CL_INVALID_KERNEL;
    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_TASK;
    req.args[0] = q->host_id;
    req.args[1] = k->host_id;
    req.args[2] = event != NULL;
    req.args[3] = num_events_in_wait_list;
    req.payload_bytes = num_events_in_wait_list * 8;
    struct VIMCLResp resp;
    VIMCLCall(&req, num_events_in_wait_list ? wids : NULL, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_TASK, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueNativeKernel(cl_command_queue command_queue,
                                           void (CL_CALLBACK *user_func)(void *),
                                           void *args, size_t cb_args,
                                           cl_uint num_mem_objects, const cl_mem *mem_list,
                                           const void **args_mem_loc,
                                           cl_uint num_events_in_wait_list,
                                           const cl_event *event_wait_list, cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, void (CL_CALLBACK *)(void *), void *, size_t,
                     cl_uint, const cl_mem *, const void **, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueNativeKernel,
                     (cl_command_queue, void (CL_CALLBACK *)(void *), void *, size_t,
                      cl_uint, const cl_mem *, const void **, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, user_func, args, cb_args, num_mem_objects, mem_list,
                       args_mem_loc, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    return CL_INVALID_OPERATION; /* GPU devices do not advertise CL_EXEC_NATIVE_KERNEL */
}

VIM_CL_EXPORT cl_int clEnqueueReadBuffer(cl_command_queue command_queue, cl_mem buffer,
                                         cl_bool blocking_read, size_t offset, size_t size, void *ptr,
                                         cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                         cl_event *event)
{
    (void)blocking_read;
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_bool, size_t, size_t, void *,
                     cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueReadBuffer,
                     (cl_command_queue, cl_mem, cl_bool, size_t, size_t, void *,
                      cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, buffer, blocking_read, offset, size, ptr,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *m = VIMCLObjLookup(buffer, VIM_CL_OBJ_MEM);
    if (!m) return CL_INVALID_MEM_OBJECT;
    if (!ptr && size > 0) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_READ_BUFFER;
    req.args[0] = q->host_id;
    req.args[1] = m->host_id;
    req.args[2] = (uint64_t)offset;
    req.args[3] = (uint64_t)size;
    req.args[4] = event != NULL;
    req.args[5] = num_events_in_wait_list;
    req.payload_bytes = num_events_in_wait_list * 8;

    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, num_events_in_wait_list ? wids : NULL, &resp, &payload);
    if (resp.status == CL_SUCCESS) {
        if (size > 0 && payload && resp.payload_bytes == size) memcpy(ptr, payload, size);
        if (event) *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_READ_BUFFER, resp.results[0]);
    }
    free(payload);
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueWriteBuffer(cl_command_queue command_queue, cl_mem buffer,
                                          cl_bool blocking_write, size_t offset, size_t size, const void *ptr,
                                          cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                          cl_event *event)
{
    (void)blocking_write;
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_bool, size_t, size_t, const void *,
                     cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueWriteBuffer,
                     (cl_command_queue, cl_mem, cl_bool, size_t, size_t, const void *,
                      cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, buffer, blocking_write, offset, size, ptr,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *m = VIMCLObjLookup(buffer, VIM_CL_OBJ_MEM);
    if (!m) return CL_INVALID_MEM_OBJECT;
    if (!ptr && size > 0) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    size_t hdr = num_events_in_wait_list * 8;
    if (hdr + size > VIM_CL_MAX_PAYLOAD) return CL_OUT_OF_HOST_MEMORY;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_WRITE_BUFFER;
    req.args[0] = q->host_id;
    req.args[1] = m->host_id;
    req.args[2] = (uint64_t)offset;
    req.args[3] = (uint64_t)size;
    req.args[4] = event != NULL;
    req.args[5] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(hdr + size);

    struct VIMCLResp resp;
    if (hdr == 0) {
        /* Zero-copy fast path: send caller buffer directly! */
        VIMCLCall(&req, ptr, &resp, NULL);
    } else {
        unsigned char *buf = (unsigned char *)malloc(hdr + size);
        if (!buf) return CL_OUT_OF_HOST_MEMORY;
        memcpy(buf, wids, hdr);
        if (size > 0) memcpy(buf + hdr, ptr, size);
        VIMCLCall(&req, buf, &resp, NULL);
        free(buf);
    }
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_WRITE_BUFFER, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueCopyBuffer(cl_command_queue command_queue, cl_mem src_buffer, cl_mem dst_buffer,
                                         size_t src_offset, size_t dst_offset, size_t size,
                                         cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                         cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_mem, size_t, size_t, size_t,
                     cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueCopyBuffer,
                     (cl_command_queue, cl_mem, cl_mem, size_t, size_t, size_t,
                      cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, src_buffer, dst_buffer, src_offset, dst_offset, size,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *ms = VIMCLObjLookup(src_buffer, VIM_CL_OBJ_MEM);
    struct VIMCLObj *md = VIMCLObjLookup(dst_buffer, VIM_CL_OBJ_MEM);
    if (!ms || !md) return CL_INVALID_MEM_OBJECT;
    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_COPY_BUFFER;
    req.args[0] = q->host_id;
    req.args[1] = ms->host_id;
    req.args[2] = md->host_id;
    req.args[3] = (uint64_t)src_offset;
    req.args[4] = (uint64_t)dst_offset;
    req.args[5] = (uint64_t)size;
    req.args[6] = event != NULL;
    req.args[7] = num_events_in_wait_list;
    req.payload_bytes = num_events_in_wait_list * 8;
    struct VIMCLResp resp;
    VIMCLCall(&req, num_events_in_wait_list ? wids : NULL, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_COPY_BUFFER, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueReadBufferRect(cl_command_queue command_queue, cl_mem buffer,
                                             cl_bool blocking_read,
                                             const size_t *buffer_origin, const size_t *host_origin,
                                             const size_t *region,
                                             size_t buffer_row_pitch, size_t buffer_slice_pitch,
                                             size_t host_row_pitch, size_t host_slice_pitch,
                                             void *ptr,
                                             cl_uint num_events_in_wait_list,
                                             const cl_event *event_wait_list, cl_event *event)
{
    (void)blocking_read;
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_bool, const size_t *, const size_t *, const size_t *,
                     size_t, size_t, size_t, size_t, void *, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueReadBufferRect,
                     (cl_command_queue, cl_mem, cl_bool, const size_t *, const size_t *, const size_t *,
                      size_t, size_t, size_t, size_t, void *, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, buffer, blocking_read, buffer_origin, host_origin, region,
                       buffer_row_pitch, buffer_slice_pitch, host_row_pitch, host_slice_pitch,
                       ptr, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *m = VIMCLObjLookup(buffer, VIM_CL_OBJ_MEM);
    if (!m) return CL_INVALID_MEM_OBJECT;
    if (!buffer_origin || !host_origin || !region || !ptr) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLBufferRectWire r;
    memset(&r, 0, sizeof(r));
    for (int i = 0; i < 3; ++i) {
        r.buffer_origin[i] = buffer_origin[i];
        r.host_origin[i] = host_origin[i];
        r.region[i] = region[i];
    }
    r.buffer_row_pitch = buffer_row_pitch;
    r.buffer_slice_pitch = buffer_slice_pitch;
    r.host_row_pitch = host_row_pitch;
    r.host_slice_pitch = host_slice_pitch;

    unsigned char inbuf[sizeof(r) + 64 * 8];
    memcpy(inbuf, &r, sizeof(r));
    if (num_events_in_wait_list) memcpy(inbuf + sizeof(r), wids, num_events_in_wait_list * 8);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_READ_BUFFER_RECT;
    req.args[0] = q->host_id;
    req.args[1] = m->host_id;
    req.args[2] = event != NULL;
    req.args[3] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(sizeof(r) + num_events_in_wait_list * 8);

    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, inbuf, &resp, &payload);
    if (resp.status == CL_SUCCESS) {
        size_t hrp = host_row_pitch ? host_row_pitch : region[0];
        size_t hsp = host_slice_pitch ? host_slice_pitch : (hrp * region[1]);
        const unsigned char *src = (const unsigned char *)payload;
        unsigned char *dst = (unsigned char *)ptr;
        for (size_t z = 0; z < region[2]; ++z) {
            for (size_t y = 0; y < region[1]; ++y) {
                memcpy(dst + (host_origin[2] + z) * hsp + (host_origin[1] + y) * hrp + host_origin[0],
                       src + (z * region[1] + y) * region[0], region[0]);
            }
        }
        if (event) *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_READ_BUFFER_RECT, resp.results[0]);
    }
    free(payload);
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueWriteBufferRect(cl_command_queue command_queue, cl_mem buffer,
                                              cl_bool blocking_write,
                                              const size_t *buffer_origin, const size_t *host_origin,
                                              const size_t *region,
                                              size_t buffer_row_pitch, size_t buffer_slice_pitch,
                                              size_t host_row_pitch, size_t host_slice_pitch,
                                              const void *ptr,
                                              cl_uint num_events_in_wait_list,
                                              const cl_event *event_wait_list, cl_event *event)
{
    (void)blocking_write;
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_bool, const size_t *, const size_t *, const size_t *,
                     size_t, size_t, size_t, size_t, const void *, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueWriteBufferRect,
                     (cl_command_queue, cl_mem, cl_bool, const size_t *, const size_t *, const size_t *,
                      size_t, size_t, size_t, size_t, const void *, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, buffer, blocking_write, buffer_origin, host_origin, region,
                       buffer_row_pitch, buffer_slice_pitch, host_row_pitch, host_slice_pitch,
                       ptr, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *m = VIMCLObjLookup(buffer, VIM_CL_OBJ_MEM);
    if (!m) return CL_INVALID_MEM_OBJECT;
    if (!buffer_origin || !host_origin || !region || !ptr) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLBufferRectWire r;
    memset(&r, 0, sizeof(r));
    for (int i = 0; i < 3; ++i) {
        r.buffer_origin[i] = buffer_origin[i];
        r.host_origin[i] = host_origin[i];
        r.region[i] = region[i];
    }
    r.buffer_row_pitch = buffer_row_pitch;
    r.buffer_slice_pitch = buffer_slice_pitch;
    r.host_row_pitch = host_row_pitch;
    r.host_slice_pitch = host_slice_pitch;

    size_t hdr = sizeof(r) + num_events_in_wait_list * 8;
    size_t tight = region[0] * region[1] * region[2];
    if (hdr + tight > VIM_CL_MAX_PAYLOAD) return CL_OUT_OF_HOST_MEMORY;
    unsigned char *inbuf = (unsigned char *)malloc(hdr + tight);
    if (!inbuf) return CL_OUT_OF_HOST_MEMORY;
    memcpy(inbuf, &r, sizeof(r));
    if (num_events_in_wait_list) memcpy(inbuf + sizeof(r), wids, num_events_in_wait_list * 8);

    size_t hrp = host_row_pitch ? host_row_pitch : region[0];
    size_t hsp = host_slice_pitch ? host_slice_pitch : (hrp * region[1]);
    const unsigned char *src = (const unsigned char *)ptr;
    unsigned char *dst = inbuf + hdr;
    for (size_t z = 0; z < region[2]; ++z) {
        for (size_t y = 0; y < region[1]; ++y) {
            memcpy(dst + (z * region[1] + y) * region[0],
                   src + (host_origin[2] + z) * hsp + (host_origin[1] + y) * hrp + host_origin[0],
                   region[0]);
        }
    }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_WRITE_BUFFER_RECT;
    req.args[0] = q->host_id;
    req.args[1] = m->host_id;
    req.args[2] = event != NULL;
    req.args[3] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(hdr + tight);
    struct VIMCLResp resp;
    VIMCLCall(&req, inbuf, &resp, NULL);
    free(inbuf);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_WRITE_BUFFER_RECT, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueCopyBufferRect(cl_command_queue command_queue, cl_mem src_buffer, cl_mem dst_buffer,
                                             const size_t *src_origin, const size_t *dst_origin, const size_t *region,
                                             size_t src_row_pitch, size_t src_slice_pitch,
                                             size_t dst_row_pitch, size_t dst_slice_pitch,
                                             cl_uint num_events_in_wait_list,
                                             const cl_event *event_wait_list, cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_mem, const size_t *, const size_t *, const size_t *,
                     size_t, size_t, size_t, size_t, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueCopyBufferRect,
                     (cl_command_queue, cl_mem, cl_mem, const size_t *, const size_t *, const size_t *,
                      size_t, size_t, size_t, size_t, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, src_buffer, dst_buffer, src_origin, dst_origin, region,
                       src_row_pitch, src_slice_pitch, dst_row_pitch, dst_slice_pitch,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *ms = VIMCLObjLookup(src_buffer, VIM_CL_OBJ_MEM);
    struct VIMCLObj *md = VIMCLObjLookup(dst_buffer, VIM_CL_OBJ_MEM);
    if (!ms || !md) return CL_INVALID_MEM_OBJECT;
    if (!src_origin || !dst_origin || !region) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLCopyBufferRectWire r;
    memset(&r, 0, sizeof(r));
    for (int i = 0; i < 3; ++i) {
        r.src_origin[i] = src_origin[i];
        r.dst_origin[i] = dst_origin[i];
        r.region[i] = region[i];
    }
    r.src_row_pitch = src_row_pitch;
    r.src_slice_pitch = src_slice_pitch;
    r.dst_row_pitch = dst_row_pitch;
    r.dst_slice_pitch = dst_slice_pitch;

    unsigned char inbuf[sizeof(r) + 64 * 8];
    memcpy(inbuf, &r, sizeof(r));
    if (num_events_in_wait_list) memcpy(inbuf + sizeof(r), wids, num_events_in_wait_list * 8);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_COPY_BUFFER_RECT;
    req.args[0] = q->host_id;
    req.args[1] = ms->host_id;
    req.args[2] = md->host_id;
    req.args[3] = event != NULL;
    req.args[4] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(sizeof(r) + num_events_in_wait_list * 8);
    struct VIMCLResp resp;
    VIMCLCall(&req, inbuf, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_COPY_BUFFER_RECT, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueFillBuffer(cl_command_queue command_queue, cl_mem buffer,
                                         const void *pattern, size_t pattern_size,
                                         size_t offset, size_t size,
                                         cl_uint num_events_in_wait_list,
                                         const cl_event *event_wait_list, cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, const void *, size_t, size_t, size_t,
                     cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueFillBuffer,
                     (cl_command_queue, cl_mem, const void *, size_t, size_t, size_t,
                      cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, buffer, pattern, pattern_size, offset, size,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *m = VIMCLObjLookup(buffer, VIM_CL_OBJ_MEM);
    if (!m) return CL_INVALID_MEM_OBJECT;
    if (!pattern || pattern_size == 0 || pattern_size > 128) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    unsigned char inbuf[64 * 8 + 128];
    size_t hdr = num_events_in_wait_list * 8;
    if (hdr) memcpy(inbuf, wids, hdr);
    memcpy(inbuf + hdr, pattern, pattern_size);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_FILL_BUFFER;
    req.args[0] = q->host_id;
    req.args[1] = m->host_id;
    req.args[2] = (uint64_t)pattern_size;
    req.args[3] = (uint64_t)offset;
    req.args[4] = (uint64_t)size;
    req.args[5] = event != NULL;
    req.args[6] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(hdr + pattern_size);
    struct VIMCLResp resp;
    VIMCLCall(&req, inbuf, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_FILL_BUFFER, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueReadImage(cl_command_queue command_queue, cl_mem image,
                                        cl_bool blocking_read, const size_t *origin, const size_t *region,
                                        size_t row_pitch, size_t slice_pitch, void *ptr,
                                        cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                        cl_event *event)
{
    (void)blocking_read;
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_bool, const size_t *, const size_t *,
                     size_t, size_t, void *, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueReadImage,
                     (cl_command_queue, cl_mem, cl_bool, const size_t *, const size_t *,
                      size_t, size_t, void *, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, image, blocking_read, origin, region, row_pitch, slice_pitch,
                       ptr, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *m = VIMCLObjLookup(image, VIM_CL_OBJ_MEM);
    if (!m) return CL_INVALID_MEM_OBJECT;
    if (!origin || !region || !ptr) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLImageTransferWire tr;
    memset(&tr, 0, sizeof(tr));
    for (int i = 0; i < 3; ++i) { tr.origin[i] = origin[i]; tr.region[i] = region[i]; }
    tr.row_pitch = row_pitch;
    tr.slice_pitch = slice_pitch;

    unsigned char inbuf[sizeof(tr) + 64 * 8];
    memcpy(inbuf, &tr, sizeof(tr));
    if (num_events_in_wait_list) memcpy(inbuf + sizeof(tr), wids, num_events_in_wait_list * 8);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_READ_IMAGE;
    req.args[0] = q->host_id;
    req.args[1] = m->host_id;
    req.args[2] = event != NULL;
    req.args[3] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(sizeof(tr) + num_events_in_wait_list * 8);

    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, inbuf, &resp, &payload);
    if (resp.status == CL_SUCCESS && payload) {
        size_t elem = resp.results[1] ? (size_t)resp.results[1] : (m->img_elem_bytes ? m->img_elem_bytes : 4);
        size_t tight_row = region[0] * elem;
        size_t tight_slice = tight_row * region[1];
        size_t dst_rp = row_pitch ? row_pitch : tight_row;
        size_t dst_sp = slice_pitch ? slice_pitch : (dst_rp * region[1]);
        const unsigned char *src = (const unsigned char *)payload;
        unsigned char *dst = (unsigned char *)ptr;
        for (size_t z = 0; z < region[2]; ++z) {
            for (size_t y = 0; y < region[1]; ++y) {
                memcpy(dst + z * dst_sp + y * dst_rp,
                       src + z * tight_slice + y * tight_row, tight_row);
            }
        }
        if (event) *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_READ_IMAGE, resp.results[0]);
    }
    free(payload);
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueWriteImage(cl_command_queue command_queue, cl_mem image,
                                         cl_bool blocking_write, const size_t *origin, const size_t *region,
                                         size_t input_row_pitch, size_t input_slice_pitch, const void *ptr,
                                         cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                         cl_event *event)
{
    (void)blocking_write;
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_bool, const size_t *, const size_t *,
                     size_t, size_t, const void *, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueWriteImage,
                     (cl_command_queue, cl_mem, cl_bool, const size_t *, const size_t *,
                      size_t, size_t, const void *, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, image, blocking_write, origin, region, input_row_pitch, input_slice_pitch,
                       ptr, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *m = VIMCLObjLookup(image, VIM_CL_OBJ_MEM);
    if (!m) return CL_INVALID_MEM_OBJECT;
    if (!origin || !region || !ptr) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    size_t elem = m->img_elem_bytes;
    if (!elem) {
        clGetImageInfo(image, CL_IMAGE_ELEMENT_SIZE, sizeof(elem), &elem, NULL);
        if (!elem) elem = 4;
        m->img_elem_bytes = elem;
    }
    size_t tight_row = region[0] * elem;
    size_t tight_slice = tight_row * region[1];
    size_t tight_total = tight_slice * region[2];

    struct VIMCLImageTransferWire tr;
    memset(&tr, 0, sizeof(tr));
    for (int i = 0; i < 3; ++i) { tr.origin[i] = origin[i]; tr.region[i] = region[i]; }
    tr.row_pitch = tight_row;
    tr.slice_pitch = region[2] > 1 ? tight_slice : 0;

    size_t hdr = sizeof(tr) + num_events_in_wait_list * 8;
    if (hdr + tight_total > VIM_CL_MAX_PAYLOAD) return CL_OUT_OF_HOST_MEMORY;
    unsigned char *inbuf = (unsigned char *)malloc(hdr + tight_total);
    if (!inbuf) return CL_OUT_OF_HOST_MEMORY;
    memcpy(inbuf, &tr, sizeof(tr));
    if (num_events_in_wait_list) memcpy(inbuf + sizeof(tr), wids, num_events_in_wait_list * 8);

    size_t src_rp = input_row_pitch ? input_row_pitch : tight_row;
    size_t src_sp = input_slice_pitch ? input_slice_pitch : (src_rp * region[1]);
    const unsigned char *src = (const unsigned char *)ptr;
    unsigned char *dst = inbuf + hdr;
    for (size_t z = 0; z < region[2]; ++z) {
        for (size_t y = 0; y < region[1]; ++y) {
            memcpy(dst + z * tight_slice + y * tight_row,
                   src + z * src_sp + y * src_rp, tight_row);
        }
    }

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_WRITE_IMAGE;
    req.args[0] = q->host_id;
    req.args[1] = m->host_id;
    req.args[2] = event != NULL;
    req.args[3] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(hdr + tight_total);
    struct VIMCLResp resp;
    VIMCLCall(&req, inbuf, &resp, NULL);
    free(inbuf);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_WRITE_IMAGE, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueCopyImage(cl_command_queue command_queue, cl_mem src_image, cl_mem dst_image,
                                        const size_t *src_origin, const size_t *dst_origin, const size_t *region,
                                        cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                        cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_mem, const size_t *, const size_t *, const size_t *,
                     cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueCopyImage,
                     (cl_command_queue, cl_mem, cl_mem, const size_t *, const size_t *, const size_t *,
                      cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, src_image, dst_image, src_origin, dst_origin, region,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *ms = VIMCLObjLookup(src_image, VIM_CL_OBJ_MEM);
    struct VIMCLObj *md = VIMCLObjLookup(dst_image, VIM_CL_OBJ_MEM);
    if (!ms || !md) return CL_INVALID_MEM_OBJECT;
    if (!src_origin || !dst_origin || !region) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLImageCopyWire cp;
    for (int i = 0; i < 3; ++i) {
        cp.src_origin[i] = src_origin[i];
        cp.dst_origin[i] = dst_origin[i];
        cp.region[i] = region[i];
    }
    unsigned char inbuf[sizeof(cp) + 64 * 8];
    memcpy(inbuf, &cp, sizeof(cp));
    if (num_events_in_wait_list) memcpy(inbuf + sizeof(cp), wids, num_events_in_wait_list * 8);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_COPY_IMAGE;
    req.args[0] = q->host_id;
    req.args[1] = ms->host_id;
    req.args[2] = md->host_id;
    req.args[3] = event != NULL;
    req.args[4] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(sizeof(cp) + num_events_in_wait_list * 8);
    struct VIMCLResp resp;
    VIMCLCall(&req, inbuf, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_COPY_IMAGE, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueCopyImageToBuffer(cl_command_queue command_queue, cl_mem src_image, cl_mem dst_buffer,
                                                const size_t *src_origin, const size_t *region, size_t dst_offset,
                                                cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                                cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_mem, const size_t *, const size_t *, size_t,
                     cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueCopyImageToBuffer,
                     (cl_command_queue, cl_mem, cl_mem, const size_t *, const size_t *, size_t,
                      cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, src_image, dst_buffer, src_origin, region, dst_offset,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *ms = VIMCLObjLookup(src_image, VIM_CL_OBJ_MEM);
    struct VIMCLObj *md = VIMCLObjLookup(dst_buffer, VIM_CL_OBJ_MEM);
    if (!ms || !md) return CL_INVALID_MEM_OBJECT;
    if (!src_origin || !region) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    uint64_t oreg[6] = { src_origin[0], src_origin[1], src_origin[2], region[0], region[1], region[2] };
    unsigned char inbuf[48 + 64 * 8];
    memcpy(inbuf, oreg, 48);
    if (num_events_in_wait_list) memcpy(inbuf + 48, wids, num_events_in_wait_list * 8);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_COPY_IMAGE_TO_BUFFER;
    req.args[0] = q->host_id;
    req.args[1] = ms->host_id;
    req.args[2] = md->host_id;
    req.args[3] = (uint64_t)dst_offset;
    req.args[4] = event != NULL;
    req.args[5] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(48 + num_events_in_wait_list * 8);
    struct VIMCLResp resp;
    VIMCLCall(&req, inbuf, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_COPY_IMAGE_TO_BUFFER, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueCopyBufferToImage(cl_command_queue command_queue, cl_mem src_buffer, cl_mem dst_image,
                                                size_t src_offset, const size_t *dst_origin, const size_t *region,
                                                cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                                cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, cl_mem, size_t, const size_t *, const size_t *,
                     cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueCopyBufferToImage,
                     (cl_command_queue, cl_mem, cl_mem, size_t, const size_t *, const size_t *,
                      cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, src_buffer, dst_image, src_offset, dst_origin, region,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *ms = VIMCLObjLookup(src_buffer, VIM_CL_OBJ_MEM);
    struct VIMCLObj *md = VIMCLObjLookup(dst_image, VIM_CL_OBJ_MEM);
    if (!ms || !md) return CL_INVALID_MEM_OBJECT;
    if (!dst_origin || !region) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    uint64_t oreg[6] = { dst_origin[0], dst_origin[1], dst_origin[2], region[0], region[1], region[2] };
    unsigned char inbuf[48 + 64 * 8];
    memcpy(inbuf, oreg, 48);
    if (num_events_in_wait_list) memcpy(inbuf + 48, wids, num_events_in_wait_list * 8);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_COPY_BUFFER_TO_IMAGE;
    req.args[0] = q->host_id;
    req.args[1] = ms->host_id;
    req.args[2] = md->host_id;
    req.args[3] = (uint64_t)src_offset;
    req.args[4] = event != NULL;
    req.args[5] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(48 + num_events_in_wait_list * 8);
    struct VIMCLResp resp;
    VIMCLCall(&req, inbuf, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_COPY_BUFFER_TO_IMAGE, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueFillImage(cl_command_queue command_queue, cl_mem image,
                                        const void *fill_color, const size_t *origin, const size_t *region,
                                        cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                        cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, const void *, const size_t *, const size_t *,
                     cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueFillImage,
                     (cl_command_queue, cl_mem, const void *, const size_t *, const size_t *,
                      cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, image, fill_color, origin, region,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *m = VIMCLObjLookup(image, VIM_CL_OBJ_MEM);
    if (!m) return CL_INVALID_MEM_OBJECT;
    if (!fill_color || !origin || !region) return CL_INVALID_VALUE;

    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    unsigned char inbuf[64 + 64 * 8];
    memcpy(inbuf, fill_color, 16);
    uint64_t oreg[6] = { origin[0], origin[1], origin[2], region[0], region[1], region[2] };
    memcpy(inbuf + 16, oreg, 48);
    if (num_events_in_wait_list) memcpy(inbuf + 64, wids, num_events_in_wait_list * 8);

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_FILL_IMAGE;
    req.args[0] = q->host_id;
    req.args[1] = m->host_id;
    req.args[2] = event != NULL;
    req.args[3] = num_events_in_wait_list;
    req.payload_bytes = (uint32_t)(64 + num_events_in_wait_list * 8);
    struct VIMCLResp resp;
    VIMCLCall(&req, inbuf, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_FILL_IMAGE, resp.results[0]);
    }
    return resp.status;
}

/* Map / Unmap (Full OpenCL 1.2 + CL_MEM_USE_HOST_PTR compliance) */
VIM_CL_EXPORT void *clEnqueueMapBuffer(cl_command_queue command_queue, cl_mem buffer,
                                       cl_bool blocking_map, cl_map_flags map_flags,
                                       size_t offset, size_t size,
                                       cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                       cl_event *event, cl_int *errcode_ret)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        void *(*fn)(cl_command_queue, cl_mem, cl_bool, cl_map_flags, size_t, size_t,
                    cl_uint, const cl_event *, cl_event *, cl_int *) =
            STOCK_FN(void *, clEnqueueMapBuffer,
                     (cl_command_queue, cl_mem, cl_bool, cl_map_flags, size_t, size_t,
                      cl_uint, const cl_event *, cl_event *, cl_int *));
        if (fn) return fn(command_queue, buffer, blocking_map, map_flags, offset, size,
                          num_events_in_wait_list, event_wait_list, event, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_COMMAND_QUEUE;
        return NULL;
    }
    struct VIMCLObj *m = VIMCLObjLookup(buffer, VIM_CL_OBJ_MEM);
    if (!m) { if (errcode_ret) *errcode_ret = CL_INVALID_MEM_OBJECT; return NULL; }
    if (offset + size > m->mem_size || size == 0) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }

    void *mapped = NULL;
    int owns_alloc = 0;
    if (m->host_ptr) {
        mapped = (unsigned char *)m->host_ptr + offset;
    } else {
        mapped = malloc(size);
        if (!mapped) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
        owns_alloc = 1;
    }

    cl_int err = CL_SUCCESS;
    int need_read = (map_flags & CL_MAP_READ) || !(map_flags & CL_MAP_WRITE_INVALIDATE_REGION);
    if (need_read) {
        err = clEnqueueReadBuffer(command_queue, buffer, CL_TRUE, offset, size, mapped,
                                  num_events_in_wait_list, event_wait_list, event);
    } else if (event || num_events_in_wait_list > 0) {
        err = clEnqueueMarkerWithWaitList(command_queue, num_events_in_wait_list, event_wait_list, event);
    }

    if (err != CL_SUCCESS) {
        if (owns_alloc) free(mapped);
        if (errcode_ret) *errcode_ret = err;
        return NULL;
    }

    struct VIMCLMapRec *rec = (struct VIMCLMapRec *)calloc(1, sizeof(*rec));
    if (!rec) {
        if (owns_alloc) free(mapped);
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    rec->mapped_ptr = mapped;
    rec->is_image = 0;
    rec->flags = map_flags;
    rec->offset = offset;
    rec->size = size;
    rec->owns_alloc = owns_alloc;
    pthread_mutex_lock(&vim_cl_obj_lock);
    rec->next = m->maps;
    m->maps = rec;
    m->map_count++;
    pthread_mutex_unlock(&vim_cl_obj_lock);

    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return mapped;
}

VIM_CL_EXPORT void *clEnqueueMapImage(cl_command_queue command_queue, cl_mem image,
                                      cl_bool blocking_map, cl_map_flags map_flags,
                                      const size_t *origin, const size_t *region,
                                      size_t *image_row_pitch, size_t *image_slice_pitch,
                                      cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                                      cl_event *event, cl_int *errcode_ret)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        void *(*fn)(cl_command_queue, cl_mem, cl_bool, cl_map_flags, const size_t *, const size_t *,
                    size_t *, size_t *, cl_uint, const cl_event *, cl_event *, cl_int *) =
            STOCK_FN(void *, clEnqueueMapImage,
                     (cl_command_queue, cl_mem, cl_bool, cl_map_flags, const size_t *, const size_t *,
                      size_t *, size_t *, cl_uint, const cl_event *, cl_event *, cl_int *));
        if (fn) return fn(command_queue, image, blocking_map, map_flags, origin, region,
                          image_row_pitch, image_slice_pitch, num_events_in_wait_list,
                          event_wait_list, event, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_COMMAND_QUEUE;
        return NULL;
    }
    struct VIMCLObj *m = VIMCLObjLookup(image, VIM_CL_OBJ_MEM);
    if (!m) { if (errcode_ret) *errcode_ret = CL_INVALID_MEM_OBJECT; return NULL; }
    if (!origin || !region || !image_row_pitch) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }

    size_t elem = m->img_elem_bytes ? m->img_elem_bytes : 4;
    size_t rp = region[0] * elem;
    size_t sp = rp * region[1];
    size_t total = sp * region[2];
    void *mapped = malloc(total ? total : 1);
    if (!mapped) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }

    cl_int err = CL_SUCCESS;
    int need_read = (map_flags & CL_MAP_READ) || !(map_flags & CL_MAP_WRITE_INVALIDATE_REGION);
    if (need_read) {
        err = clEnqueueReadImage(command_queue, image, CL_TRUE, origin, region, rp,
                                 region[2] > 1 ? sp : 0, mapped,
                                 num_events_in_wait_list, event_wait_list, event);
    } else if (event || num_events_in_wait_list > 0) {
        err = clEnqueueMarkerWithWaitList(command_queue, num_events_in_wait_list, event_wait_list, event);
    }
    if (err != CL_SUCCESS) {
        free(mapped);
        if (errcode_ret) *errcode_ret = err;
        return NULL;
    }

    *image_row_pitch = rp;
    if (image_slice_pitch) *image_slice_pitch = region[2] > 1 ? sp : 0;

    struct VIMCLMapRec *rec = (struct VIMCLMapRec *)calloc(1, sizeof(*rec));
    if (!rec) {
        free(mapped);
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    rec->mapped_ptr = mapped;
    rec->is_image = 1;
    rec->flags = map_flags;
    for (int i = 0; i < 3; ++i) { rec->origin[i] = origin[i]; rec->region[i] = region[i]; }
    rec->row_pitch = rp;
    rec->slice_pitch = region[2] > 1 ? sp : 0;
    rec->owns_alloc = 1;
    pthread_mutex_lock(&vim_cl_obj_lock);
    rec->next = m->maps;
    m->maps = rec;
    m->map_count++;
    pthread_mutex_unlock(&vim_cl_obj_lock);

    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return mapped;
}

VIM_CL_EXPORT cl_int clEnqueueUnmapMemObject(cl_command_queue command_queue, cl_mem memobj,
                                             void *mapped_ptr,
                                             cl_uint num_events_in_wait_list,
                                             const cl_event *event_wait_list, cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_mem, void *, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueUnmapMemObject,
                     (cl_command_queue, cl_mem, void *, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, memobj, mapped_ptr, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    struct VIMCLObj *m = VIMCLObjLookup(memobj, VIM_CL_OBJ_MEM);
    if (!m) return CL_INVALID_MEM_OBJECT;

    pthread_mutex_lock(&vim_cl_obj_lock);
    struct VIMCLMapRec **pp = &m->maps;
    struct VIMCLMapRec *found = NULL;
    while (*pp) {
        if ((*pp)->mapped_ptr == mapped_ptr) {
            found = *pp;
            *pp = found->next;
            if (m->map_count > 0) m->map_count--;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&vim_cl_obj_lock);

    if (!found) return CL_INVALID_VALUE;

    cl_int err = CL_SUCCESS;
    if (found->flags & (CL_MAP_WRITE | CL_MAP_WRITE_INVALIDATE_REGION)) {
        if (!found->is_image) {
            err = clEnqueueWriteBuffer(command_queue, memobj, CL_TRUE, found->offset, found->size,
                                       found->mapped_ptr, num_events_in_wait_list, event_wait_list, event);
        } else {
            err = clEnqueueWriteImage(command_queue, memobj, CL_TRUE, found->origin, found->region,
                                      found->row_pitch, found->slice_pitch, found->mapped_ptr,
                                      num_events_in_wait_list, event_wait_list, event);
        }
    } else if (event || num_events_in_wait_list > 0) {
        err = clEnqueueMarkerWithWaitList(command_queue, num_events_in_wait_list, event_wait_list, event);
    }

    if (found->owns_alloc) free(found->mapped_ptr);
    free(found);
    return err;
}

VIM_CL_EXPORT cl_int clEnqueueMigrateMemObjects(cl_command_queue command_queue, cl_uint num_mem_objects,
                                                const cl_mem *mem_objects, cl_mem_migration_flags flags,
                                                cl_uint num_events_in_wait_list,
                                                const cl_event *event_wait_list, cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_uint, const cl_mem *, cl_mem_migration_flags,
                     cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueMigrateMemObjects,
                     (cl_command_queue, cl_uint, const cl_mem *, cl_mem_migration_flags,
                      cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, num_mem_objects, mem_objects, flags,
                       num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    if (num_mem_objects == 0 || num_mem_objects > 64 || !mem_objects) return CL_INVALID_VALUE;

    uint64_t ids[128];
    for (cl_uint i = 0; i < num_mem_objects; ++i) {
        struct VIMCLObj *m = VIMCLObjLookup(mem_objects[i], VIM_CL_OBJ_MEM);
        if (!m) return CL_INVALID_MEM_OBJECT;
        ids[i] = m->host_id;
    }
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, ids + num_mem_objects))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_MIGRATE_MEM;
    req.args[0] = q->host_id;
    req.args[1] = num_mem_objects;
    req.args[2] = (uint64_t)flags;
    req.args[3] = event != NULL;
    req.args[4] = num_events_in_wait_list;
    req.payload_bytes = (num_mem_objects + num_events_in_wait_list) * 8;
    struct VIMCLResp resp;
    VIMCLCall(&req, ids, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_MIGRATE_MEM_OBJECTS, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueMarkerWithWaitList(cl_command_queue command_queue,
                                                 cl_uint num_events_in_wait_list,
                                                 const cl_event *event_wait_list, cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueMarkerWithWaitList,
                     (cl_command_queue, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_MARKER;
    req.args[0] = q->host_id;
    req.args[1] = event != NULL;
    req.args[2] = num_events_in_wait_list;
    req.payload_bytes = num_events_in_wait_list * 8;
    struct VIMCLResp resp;
    VIMCLCall(&req, num_events_in_wait_list ? wids : NULL, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_MARKER, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueBarrierWithWaitList(cl_command_queue command_queue,
                                                  cl_uint num_events_in_wait_list,
                                                  const cl_event *event_wait_list, cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        cl_int (*fn)(cl_command_queue, cl_uint, const cl_event *, cl_event *) =
            STOCK_FN(cl_int, clEnqueueBarrierWithWaitList,
                     (cl_command_queue, cl_uint, const cl_event *, cl_event *));
        return fn ? fn(command_queue, num_events_in_wait_list, event_wait_list, event) : CL_INVALID_COMMAND_QUEUE;
    }
    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, wids))
        return CL_INVALID_EVENT_WAIT_LIST;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_ENQUEUE_BARRIER;
    req.args[0] = q->host_id;
    req.args[1] = event != NULL;
    req.args[2] = num_events_in_wait_list;
    req.payload_bytes = num_events_in_wait_list * 8;
    struct VIMCLResp resp;
    VIMCLCall(&req, num_events_in_wait_list ? wids : NULL, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, CL_COMMAND_BARRIER, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueMarker(cl_command_queue command_queue, cl_event *event)
{
    if (!VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE)) {
        cl_int (*fn)(cl_command_queue, cl_event *) =
            STOCK_FN(cl_int, clEnqueueMarker, (cl_command_queue, cl_event *));
        if (fn) return fn(command_queue, event);
    }
    return clEnqueueMarkerWithWaitList(command_queue, 0, NULL, event);
}

VIM_CL_EXPORT cl_int clEnqueueBarrier(cl_command_queue command_queue)
{
    if (!VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE)) {
        cl_int (*fn)(cl_command_queue) =
            STOCK_FN(cl_int, clEnqueueBarrier, (cl_command_queue));
        if (fn) return fn(command_queue);
    }
    return clEnqueueBarrierWithWaitList(command_queue, 0, NULL, NULL);
}

VIM_CL_EXPORT cl_int clEnqueueWaitForEvents(cl_command_queue command_queue,
                                            cl_uint num_events, const cl_event *event_list)
{
    if (num_events == 0 || !event_list) return CL_INVALID_VALUE;
    if (!VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE)) {
        cl_int (*fn)(cl_command_queue, cl_uint, const cl_event *) =
            STOCK_FN(cl_int, clEnqueueWaitForEvents, (cl_command_queue, cl_uint, const cl_event *));
        if (fn) return fn(command_queue, num_events, event_list);
    }
    return clEnqueueBarrierWithWaitList(command_queue, num_events, event_list, NULL);
}

/* =========================================================================
 * Event & Profiling APIs
 * ========================================================================= */
VIM_CL_EXPORT cl_int clWaitForEvents(cl_uint num_events, const cl_event *event_list)
{
    if (num_events == 0 || !event_list) return CL_INVALID_VALUE;
    if (!VIMCLObjLookup(event_list[0], VIM_CL_OBJ_EVENT)) {
        cl_int (*fn)(cl_uint, const cl_event *) = STOCK_FN(cl_int, clWaitForEvents, (cl_uint, const cl_event *));
        return fn ? fn(num_events, event_list) : CL_INVALID_EVENT;
    }
    uint64_t wids[64];
    if (VIMCLCollectWaitEvents(num_events, event_list, wids)) return CL_INVALID_EVENT;

    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_WAIT_FOR_EVENTS;
    req.args[0] = num_events;
    req.payload_bytes = num_events * 8;
    struct VIMCLResp resp;
    VIMCLCall(&req, wids, &resp, NULL);
    return resp.status;
}

VIM_CL_EXPORT cl_int clGetEventInfo(cl_event event, cl_event_info param_name,
                                    size_t param_value_size, void *param_value,
                                    size_t *param_value_size_ret)
{
    struct VIMCLObj *e = VIMCLObjLookup(event, VIM_CL_OBJ_EVENT);
    if (!e) {
        cl_int (*fn)(cl_event, cl_event_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetEventInfo, (cl_event, cl_event_info, size_t, void *, size_t *));
        return fn ? fn(event, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_EVENT;
    }
    switch (param_name) {
    case CL_EVENT_COMMAND_QUEUE:
        return VIMCLReturnBytes(&e->queue, sizeof(e->queue), param_value_size, param_value, param_value_size_ret);
    case CL_EVENT_CONTEXT:
        return VIMCLReturnBytes(&e->ctx, sizeof(e->ctx), param_value_size, param_value, param_value_size_ret);
    case CL_EVENT_REFERENCE_COUNT: {
        cl_uint rc = (cl_uint)e->refs;
        return VIMCLReturnBytes(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
    }
    default: {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_GET_EVENT_INFO;
        req.args[0] = e->host_id;
        req.args[1] = (uint64_t)param_name;
        struct VIMCLResp resp;
        void *payload = NULL;
        VIMCLCall(&req, NULL, &resp, &payload);
        if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
        cl_int r = VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
        free(payload);
        return r;
    }
    }
}

VIM_CL_EXPORT cl_int clGetEventProfilingInfo(cl_event event, cl_profiling_info param_name,
                                             size_t param_value_size, void *param_value,
                                             size_t *param_value_size_ret)
{
    struct VIMCLObj *e = VIMCLObjLookup(event, VIM_CL_OBJ_EVENT);
    if (!e) {
        cl_int (*fn)(cl_event, cl_profiling_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetEventProfilingInfo, (cl_event, cl_profiling_info, size_t, void *, size_t *));
        return fn ? fn(event, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_EVENT;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_EVENT_PROFILING_INFO;
    req.args[0] = e->host_id;
    req.args[1] = (uint64_t)param_name;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    if (resp.status != CL_SUCCESS) return resp.status;
    cl_ulong ts = (cl_ulong)resp.results[0];
    return VIMCLReturnBytes(&ts, sizeof(ts), param_value_size, param_value, param_value_size_ret);
}

VIM_CL_EXPORT cl_event clCreateUserEvent(cl_context context, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_event (*fn)(cl_context, cl_int *) = STOCK_FN(cl_event, clCreateUserEvent, (cl_context, cl_int *));
        if (fn) return fn(context, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_USER_EVENT;
    req.args[0] = c->host_id;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;
    return VIMCLWrapEvent(context, NULL, CL_COMMAND_USER, resp.results[0]);
}

VIM_CL_EXPORT cl_int clSetUserEventStatus(cl_event event, cl_int execution_status)
{
    struct VIMCLObj *e = VIMCLObjLookup(event, VIM_CL_OBJ_EVENT);
    if (!e) {
        cl_int (*fn)(cl_event, cl_int) = STOCK_FN(cl_int, clSetUserEventStatus, (cl_event, cl_int));
        return fn ? fn(event, execution_status) : CL_INVALID_EVENT;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_SET_USER_EVENT_STATUS;
    req.args[0] = e->host_id;
    req.args[1] = (uint64_t)(int64_t)execution_status;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    return resp.status;
}

struct VIMCLEventCBArgs {
    cl_event ev;
    cl_int type;
    void (CL_CALLBACK *fn)(cl_event, cl_int, void *);
    void *user_data;
};

static void *VIMCLEventCBThread(void *arg)
{
    struct VIMCLEventCBArgs *a = (struct VIMCLEventCBArgs *)arg;
    clWaitForEvents(1, &a->ev);
    cl_int st = a->type;
    clGetEventInfo(a->ev, CL_EVENT_COMMAND_EXECUTION_STATUS, sizeof(st), &st, NULL);
    a->fn(a->ev, st, a->user_data);
    clReleaseEvent(a->ev);
    free(a);
    return NULL;
}

VIM_CL_EXPORT cl_int clSetEventCallback(cl_event event, cl_int command_exec_callback_type,
                                        void (CL_CALLBACK *pfn_notify)(cl_event, cl_int, void *),
                                        void *user_data)
{
    struct VIMCLObj *e = VIMCLObjLookup(event, VIM_CL_OBJ_EVENT);
    if (!e) {
        cl_int (*fn)(cl_event, cl_int, void (CL_CALLBACK *)(cl_event, cl_int, void *), void *) =
            STOCK_FN(cl_int, clSetEventCallback,
                     (cl_event, cl_int, void (CL_CALLBACK *)(cl_event, cl_int, void *), void *));
        return fn ? fn(event, command_exec_callback_type, pfn_notify, user_data) : CL_INVALID_EVENT;
    }
    if (!pfn_notify) return CL_INVALID_VALUE;
    struct VIMCLEventCBArgs *a = (struct VIMCLEventCBArgs *)malloc(sizeof(*a));
    if (!a) return CL_OUT_OF_HOST_MEMORY;
    clRetainEvent(event);
    a->ev = event;
    a->type = command_exec_callback_type;
    a->fn = pfn_notify;
    a->user_data = user_data;
    pthread_t th;
    if (pthread_create(&th, NULL, VIMCLEventCBThread, a) != 0) {
        clReleaseEvent(event);
        free(a);
        return CL_OUT_OF_HOST_MEMORY;
    }
    pthread_detach(th);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clRetainEvent(cl_event event)
{
    struct VIMCLObj *e = VIMCLObjLookup(event, VIM_CL_OBJ_EVENT);
    if (!e) {
        cl_int (*fn)(cl_event) = STOCK_FN(cl_int, clRetainEvent, (cl_event));
        return fn ? fn(event) : CL_INVALID_EVENT;
    }
    __sync_add_and_fetch(&e->refs, 1);
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clReleaseEvent(cl_event event)
{
    struct VIMCLObj *e = VIMCLObjLookup(event, VIM_CL_OBJ_EVENT);
    if (!e) {
        cl_int (*fn)(cl_event) = STOCK_FN(cl_int, clReleaseEvent, (cl_event));
        return fn ? fn(event) : CL_INVALID_EVENT;
    }
    if (__sync_sub_and_fetch(&e->refs, 1) == 0) {
        struct VIMCLReq req;
        memset(&req, 0, sizeof(req));
        req.op = VIM_CL_OP_RELEASE_EVENT;
        req.args[0] = e->host_id;
        struct VIMCLResp resp;
        VIMCLCall(&req, NULL, &resp, NULL);
        VIMCLObjUnregister(e);
        free(e);
        return resp.status;
    }
    return CL_SUCCESS;
}

/* =========================================================================
 * OpenGL Interop (cl_APPLE_gl_sharing + cl_khr_gl_event)
 * ========================================================================= */
VIM_CL_EXPORT cl_int clGetGLContextInfoAPPLE(cl_context context, void *platform_gl_ctx,
                                             cl_gl_platform_info param_name,
                                             size_t param_value_size, void *param_value,
                                             size_t *param_value_size_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_int (*fn)(cl_context, void *, cl_gl_platform_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetGLContextInfoAPPLE,
                     (cl_context, void *, cl_gl_platform_info, size_t, void *, size_t *));
        return fn ? fn(context, platform_gl_ctx, param_name, param_value_size, param_value, param_value_size_ret)
                  : CL_INVALID_CONTEXT;
    }
    (void)platform_gl_ctx;
    if (param_name == CL_CGL_DEVICE_FOR_CURRENT_VIRTUAL_SCREEN_APPLE) {
        if (c->num_devs == 0) return CL_INVALID_GL_CONTEXT_APPLE;
        return VIMCLReturnBytes(&c->devs[0], sizeof(cl_device_id), param_value_size, param_value, param_value_size_ret);
    }
    if (param_name == CL_CGL_DEVICES_FOR_SUPPORTED_VIRTUAL_SCREENS_APPLE) {
        return VIMCLReturnBytes(c->devs, c->num_devs * sizeof(cl_device_id),
                                param_value_size, param_value, param_value_size_ret);
    }
    return CL_INVALID_VALUE;
}

VIM_CL_EXPORT cl_mem clCreateFromGLBuffer(cl_context context, cl_mem_flags flags,
                                          cl_GLuint bufobj, int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_mem (*fn)(cl_context, cl_mem_flags, cl_GLuint, int *) =
            STOCK_FN(cl_mem, clCreateFromGLBuffer, (cl_context, cl_mem_flags, cl_GLuint, int *));
        if (fn) return fn(context, flags, bufobj, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    VIMCLFlushCurrentGL(1);
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_FROM_GL_BUFFER;
    req.args[0] = c->host_id;
    req.args[1] = (uint64_t)flags;
    req.args[2] = (uint64_t)bufobj;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;
    struct VIMCLObj *mo = VIMCLObjAlloc(VIM_CL_OBJ_MEM, resp.results[0]);
    if (!mo) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    mo->ctx = context;
    mo->mem_flags = flags;
    mo->mem_type = CL_MEM_OBJECT_BUFFER;
    clRetainContext(context);
    return (cl_mem)mo;
}

VIM_CL_EXPORT cl_mem clCreateFromGLTexture(cl_context context, cl_mem_flags flags,
                                           cl_GLenum target, cl_GLint miplevel,
                                           cl_GLuint texture, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_mem (*fn)(cl_context, cl_mem_flags, cl_GLenum, cl_GLint, cl_GLuint, cl_int *) =
            STOCK_FN(cl_mem, clCreateFromGLTexture, (cl_context, cl_mem_flags, cl_GLenum, cl_GLint, cl_GLuint, cl_int *));
        if (fn) return fn(context, flags, target, miplevel, texture, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    VIMCLFlushCurrentGL(1);
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_FROM_GL_TEXTURE;
    req.args[0] = c->host_id;
    req.args[1] = (uint64_t)flags;
    req.args[2] = (uint64_t)target;
    req.args[3] = (uint64_t)(int64_t)miplevel;
    req.args[4] = (uint64_t)texture;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;
    struct VIMCLObj *mo = VIMCLObjAlloc(VIM_CL_OBJ_MEM, resp.results[0]);
    if (!mo) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    mo->ctx = context;
    mo->mem_flags = flags;
    mo->mem_type = CL_MEM_OBJECT_IMAGE2D;
    clRetainContext(context);
    return (cl_mem)mo;
}

VIM_CL_EXPORT cl_mem clCreateFromGLTexture2D(cl_context context, cl_mem_flags flags,
                                             cl_GLenum target, cl_GLint miplevel,
                                             cl_GLuint texture, cl_int *errcode_ret)
{
    if (!VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT)) {
        cl_mem (*fn)(cl_context, cl_mem_flags, cl_GLenum, cl_GLint, cl_GLuint, cl_int *) =
            STOCK_FN(cl_mem, clCreateFromGLTexture2D, (cl_context, cl_mem_flags, cl_GLenum, cl_GLint, cl_GLuint, cl_int *));
        if (fn) return fn(context, flags, target, miplevel, texture, errcode_ret);
    }
    return clCreateFromGLTexture(context, flags, target, miplevel, texture, errcode_ret);
}

VIM_CL_EXPORT cl_mem clCreateFromGLTexture3D(cl_context context, cl_mem_flags flags,
                                             cl_GLenum target, cl_GLint miplevel,
                                             cl_GLuint texture, cl_int *errcode_ret)
{
    if (!VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT)) {
        cl_mem (*fn)(cl_context, cl_mem_flags, cl_GLenum, cl_GLint, cl_GLuint, cl_int *) =
            STOCK_FN(cl_mem, clCreateFromGLTexture3D, (cl_context, cl_mem_flags, cl_GLenum, cl_GLint, cl_GLuint, cl_int *));
        if (fn) return fn(context, flags, target, miplevel, texture, errcode_ret);
    }
    return clCreateFromGLTexture(context, flags, target, miplevel, texture, errcode_ret);
}

VIM_CL_EXPORT cl_mem clCreateFromGLRenderbuffer(cl_context context, cl_mem_flags flags,
                                                cl_GLuint renderbuffer, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_mem (*fn)(cl_context, cl_mem_flags, cl_GLuint, cl_int *) =
            STOCK_FN(cl_mem, clCreateFromGLRenderbuffer, (cl_context, cl_mem_flags, cl_GLuint, cl_int *));
        if (fn) return fn(context, flags, renderbuffer, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    VIMCLFlushCurrentGL(1);
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_CREATE_FROM_GL_RENDERBUFFER;
    req.args[0] = c->host_id;
    req.args[1] = (uint64_t)flags;
    req.args[2] = (uint64_t)renderbuffer;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    if (errcode_ret) *errcode_ret = resp.status;
    if (resp.status != CL_SUCCESS || !resp.results[0]) return NULL;
    struct VIMCLObj *mo = VIMCLObjAlloc(VIM_CL_OBJ_MEM, resp.results[0]);
    if (!mo) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return NULL; }
    mo->ctx = context;
    mo->mem_flags = flags;
    mo->mem_type = CL_MEM_OBJECT_IMAGE2D;
    clRetainContext(context);
    return (cl_mem)mo;
}

VIM_CL_EXPORT cl_int clGetGLObjectInfo(cl_mem memobj, cl_gl_object_type *gl_object_type,
                                       cl_GLuint *gl_object_name)
{
    struct VIMCLObj *m = VIMCLObjLookup(memobj, VIM_CL_OBJ_MEM);
    if (!m) {
        cl_int (*fn)(cl_mem, cl_gl_object_type *, cl_GLuint *) =
            STOCK_FN(cl_int, clGetGLObjectInfo, (cl_mem, cl_gl_object_type *, cl_GLuint *));
        return fn ? fn(memobj, gl_object_type, gl_object_name) : CL_INVALID_MEM_OBJECT;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_GL_OBJECT_INFO;
    req.args[0] = m->host_id;
    struct VIMCLResp resp;
    VIMCLCall(&req, NULL, &resp, NULL);
    if (resp.status == CL_SUCCESS) {
        if (gl_object_type) *gl_object_type = (cl_gl_object_type)resp.results[0];
        if (gl_object_name) *gl_object_name = (cl_GLuint)resp.results[1];
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clGetGLTextureInfo(cl_mem memobj, cl_gl_texture_info param_name,
                                        size_t param_value_size, void *param_value,
                                        size_t *param_value_size_ret)
{
    struct VIMCLObj *m = VIMCLObjLookup(memobj, VIM_CL_OBJ_MEM);
    if (!m) {
        cl_int (*fn)(cl_mem, cl_gl_texture_info, size_t, void *, size_t *) =
            STOCK_FN(cl_int, clGetGLTextureInfo, (cl_mem, cl_gl_texture_info, size_t, void *, size_t *));
        return fn ? fn(memobj, param_name, param_value_size, param_value, param_value_size_ret) : CL_INVALID_MEM_OBJECT;
    }
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = VIM_CL_OP_GET_GL_TEXTURE_INFO;
    req.args[0] = m->host_id;
    req.args[1] = (uint64_t)param_name;
    struct VIMCLResp resp;
    void *payload = NULL;
    VIMCLCall(&req, NULL, &resp, &payload);
    if (resp.status != CL_SUCCESS) { free(payload); return resp.status; }
    cl_int r = VIMCLReturnBytes(payload, resp.payload_bytes, param_value_size, param_value, param_value_size_ret);
    free(payload);
    return r;
}

static cl_int VIMCLEnqueueGLSync(uint32_t op, cl_command_type ctype,
                                 cl_command_queue command_queue, cl_uint num_objects,
                                 const cl_mem *mem_objects, cl_uint num_events_in_wait_list,
                                 const cl_event *event_wait_list, cl_event *event)
{
    struct VIMCLObj *q = VIMCLObjLookup(command_queue, VIM_CL_OBJ_QUEUE);
    if (!q) {
        if (op == VIM_CL_OP_ENQUEUE_ACQUIRE_GL) {
            cl_int (*fn)(cl_command_queue, cl_uint, const cl_mem *, cl_uint, const cl_event *, cl_event *) =
                STOCK_FN(cl_int, clEnqueueAcquireGLObjects,
                         (cl_command_queue, cl_uint, const cl_mem *, cl_uint, const cl_event *, cl_event *));
            return fn ? fn(command_queue, num_objects, mem_objects, num_events_in_wait_list, event_wait_list, event)
                      : CL_INVALID_COMMAND_QUEUE;
        } else {
            cl_int (*fn)(cl_command_queue, cl_uint, const cl_mem *, cl_uint, const cl_event *, cl_event *) =
                STOCK_FN(cl_int, clEnqueueReleaseGLObjects,
                         (cl_command_queue, cl_uint, const cl_mem *, cl_uint, const cl_event *, cl_event *));
            return fn ? fn(command_queue, num_objects, mem_objects, num_events_in_wait_list, event_wait_list, event)
                      : CL_INVALID_COMMAND_QUEUE;
        }
    }
    if (num_objects == 0 || num_objects > 64 || !mem_objects) return CL_INVALID_VALUE;

    uint64_t ids[128];
    for (cl_uint i = 0; i < num_objects; ++i) {
        struct VIMCLObj *m = VIMCLObjLookup(mem_objects[i], VIM_CL_OBJ_MEM);
        if (!m) return CL_INVALID_MEM_OBJECT;
        ids[i] = m->host_id;
    }
    if (VIMCLCollectWaitEvents(num_events_in_wait_list, event_wait_list, ids + num_objects))
        return CL_INVALID_EVENT_WAIT_LIST;

    if (op == VIM_CL_OP_ENQUEUE_ACQUIRE_GL) VIMCLFlushCurrentGL(0);
    struct VIMCLReq req;
    memset(&req, 0, sizeof(req));
    req.op = op;
    req.args[0] = q->host_id;
    req.args[1] = num_objects;
    req.args[2] = event != NULL;
    req.args[3] = num_events_in_wait_list;
    req.payload_bytes = (num_objects + num_events_in_wait_list) * 8;
    struct VIMCLResp resp;
    VIMCLCall(&req, ids, &resp, NULL);
    if (resp.status == CL_SUCCESS && event) {
        *event = VIMCLWrapEvent(q->ctx, command_queue, ctype, resp.results[0]);
    }
    return resp.status;
}

VIM_CL_EXPORT cl_int clEnqueueAcquireGLObjects(cl_command_queue command_queue, cl_uint num_objects,
                                               const cl_mem *mem_objects, cl_uint num_events_in_wait_list,
                                               const cl_event *event_wait_list, cl_event *event)
{
    return VIMCLEnqueueGLSync(VIM_CL_OP_ENQUEUE_ACQUIRE_GL, CL_COMMAND_ACQUIRE_GL_OBJECTS,
                              command_queue, num_objects, mem_objects,
                              num_events_in_wait_list, event_wait_list, event);
}

VIM_CL_EXPORT cl_int clEnqueueReleaseGLObjects(cl_command_queue command_queue, cl_uint num_objects,
                                               const cl_mem *mem_objects, cl_uint num_events_in_wait_list,
                                               const cl_event *event_wait_list, cl_event *event)
{
    return VIMCLEnqueueGLSync(VIM_CL_OP_ENQUEUE_RELEASE_GL, CL_COMMAND_RELEASE_GL_OBJECTS,
                              command_queue, num_objects, mem_objects,
                              num_events_in_wait_list, event_wait_list, event);
}

VIM_CL_EXPORT cl_event clCreateEventFromGLsyncKHR(cl_context context, cl_GLsync sync, cl_int *errcode_ret)
{
    struct VIMCLObj *c = VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT);
    if (!c) {
        cl_event (*fn)(cl_context, cl_GLsync, cl_int *) =
            STOCK_FN(cl_event, clCreateEventFromGLsyncKHR, (cl_context, cl_GLsync, cl_int *));
        if (fn) return fn(context, sync, errcode_ret);
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    (void)sync;
    cl_event ev = clCreateUserEvent(context, errcode_ret);
    if (ev) clSetUserEventStatus(ev, CL_COMPLETE);
    return ev;
}

/* =========================================================================
 * Apple Extension & Logging Helpers
 * ========================================================================= */
VIM_CL_EXPORT void clLogMessagesToSystemLogAPPLE(const char *errstr, const void *private_info,
                                                 size_t cb, void *user_data)
{
    (void)private_info; (void)cb; (void)user_data;
    if (errstr) syslog(LOG_ERR, "OpenCL: %s", errstr);
}

VIM_CL_EXPORT void clLogMessagesToStdoutAPPLE(const char *errstr, const void *private_info,
                                              size_t cb, void *user_data)
{
    (void)private_info; (void)cb; (void)user_data;
    if (errstr) fprintf(stdout, "%s\n", errstr);
}

VIM_CL_EXPORT void clLogMessagesToStderrAPPLE(const char *errstr, const void *private_info,
                                              size_t cb, void *user_data)
{
    (void)private_info; (void)cb; (void)user_data;
    if (errstr) fprintf(stderr, "%s\n", errstr);
}

VIM_CL_EXPORT cl_int clCreateContextAndCommandQueueAPPLE(const cl_context_properties *properties,
                                                         cl_uint num_devices, const cl_device_id *devices,
                                                         void (*pfn_notify)(const char *, const void *, size_t, void *),
                                                         void *user_data, cl_command_queue_properties qprops,
                                                         cl_context *out_ctx, cl_command_queue *out_q)
{
    cl_int err = CL_SUCCESS;
    cl_context ctx = clCreateContext(properties, num_devices, devices, pfn_notify, user_data, &err);
    if (err != CL_SUCCESS || !ctx) return err ? err : CL_OUT_OF_HOST_MEMORY;
    cl_device_id dev = (num_devices > 0 && devices) ? devices[0] : NULL;
    if (!dev) clGetContextInfo(ctx, CL_CONTEXT_DEVICES, sizeof(dev), &dev, NULL);
    cl_command_queue q = clCreateCommandQueue(ctx, dev, qprops, &err);
    if (err != CL_SUCCESS || !q) {
        clReleaseContext(ctx);
        return err ? err : CL_OUT_OF_HOST_MEMORY;
    }
    if (out_ctx) *out_ctx = ctx;
    if (out_q) *out_q = q;
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clCreateProgramAndKernelsWithSourceAPPLE(cl_context context, cl_uint count,
                                                              const char **strings, const size_t *lengths,
                                                              cl_uint num_devices, const cl_device_id *device_list,
                                                              const char *options, cl_uint num_kernels,
                                                              const char **kernel_names,
                                                              cl_program *out_program, cl_kernel *out_kernels)
{
    cl_int err = CL_SUCCESS;
    cl_program p = clCreateProgramWithSource(context, count, strings, lengths, &err);
    if (err != CL_SUCCESS || !p) return err;
    err = clBuildProgram(p, num_devices, device_list, options, NULL, NULL);
    if (err != CL_SUCCESS) { clReleaseProgram(p); return err; }
    for (cl_uint i = 0; i < num_kernels; ++i) {
        out_kernels[i] = clCreateKernel(p, kernel_names[i], &err);
        if (err != CL_SUCCESS) {
            for (cl_uint j = 0; j < i; ++j) clReleaseKernel(out_kernels[j]);
            clReleaseProgram(p);
            return err;
        }
    }
    if (out_program) *out_program = p;
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clSetKernelArgsVaListAPPLE(cl_kernel kernel, cl_uint num_args, va_list ap)
{
    for (cl_uint i = 0; i < num_args; ++i) {
        size_t sz = va_arg(ap, size_t);
        const void *val = va_arg(ap, const void *);
        cl_int err = clSetKernelArg(kernel, i, sz, val);
        if (err != CL_SUCCESS) return err;
    }
    return CL_SUCCESS;
}

VIM_CL_EXPORT cl_int clSetKernelArgsListAPPLE(cl_kernel kernel, cl_uint num_args, ...)
{
    va_list ap;
    va_start(ap, num_args);
    cl_int err = clSetKernelArgsVaListAPPLE(kernel, num_args, ap);
    va_end(ap);
    return err;
}

VIM_CL_EXPORT cl_int clSetKernelArgByNameAPPLE(cl_kernel kernel, const char *arg_name,
                                               size_t arg_size, const void *arg_value)
{
    if (!arg_name) return CL_INVALID_VALUE;
    cl_uint nargs = 0;
    cl_int err = clGetKernelInfo(kernel, CL_KERNEL_NUM_ARGS, sizeof(nargs), &nargs, NULL);
    if (err != CL_SUCCESS) return err;
    for (cl_uint i = 0; i < nargs; ++i) {
        char name[256] = {0};
        if (clGetKernelArgInfo(kernel, i, CL_KERNEL_ARG_NAME, sizeof(name) - 1, name, NULL) == CL_SUCCESS &&
            strcmp(name, arg_name) == 0) {
            return clSetKernelArg(kernel, i, arg_size, arg_value);
        }
    }
    return CL_INVALID_ARG_INDEX;
}

VIM_CL_EXPORT cl_program clCreateProgramPortableBinaryAPPLE(cl_context context, cl_uint num_devices,
                                                            const cl_device_id *device_list,
                                                            const size_t *lengths,
                                                            const unsigned char **binaries,
                                                            cl_int *binary_status, cl_int *errcode_ret)
{
    if (!VIMCLObjLookup(context, VIM_CL_OBJ_CONTEXT)) {
        cl_program (*fn)(cl_context, cl_uint, const cl_device_id *, const size_t *, const unsigned char **, cl_int *, cl_int *) =
            STOCK_FN(cl_program, clCreateProgramPortableBinaryAPPLE,
                     (cl_context, cl_uint, const cl_device_id *, const size_t *, const unsigned char **, cl_int *, cl_int *));
        if (fn) return fn(context, num_devices, device_list, lengths, binaries, binary_status, errcode_ret);
    }
    return clCreateProgramWithBinary(context, num_devices, device_list, lengths, binaries, binary_status, errcode_ret);
}

VIM_CL_EXPORT cl_int clGetMemoryAnnotationListAPPLE(cl_device_id device, cl_uint num_entries,
                                                    void *annotations, cl_uint *num_annotations)
{
    (void)device; (void)num_entries; (void)annotations;
    if (num_annotations) *num_annotations = 0;
    return CL_SUCCESS;
}

VIM_CL_EXPORT void *clGetExtensionFunctionAddressForPlatform(cl_platform_id platform, const char *func_name)
{
    (void)platform;
    if (!func_name) return NULL;
    if (strcmp(func_name, "clGetGLContextInfoAPPLE") == 0) return (void *)clGetGLContextInfoAPPLE;
    if (strcmp(func_name, "clSetMemObjectDestructorAPPLE") == 0) return (void *)clSetMemObjectDestructorAPPLE;
    if (strcmp(func_name, "clLogMessagesToSystemLogAPPLE") == 0) return (void *)clLogMessagesToSystemLogAPPLE;
    if (strcmp(func_name, "clLogMessagesToStdoutAPPLE") == 0) return (void *)clLogMessagesToStdoutAPPLE;
    if (strcmp(func_name, "clLogMessagesToStderrAPPLE") == 0) return (void *)clLogMessagesToStderrAPPLE;
    if (strcmp(func_name, "clCreateImageFromIOSurface2DAPPLE") == 0) return (void *)clCreateImageFromIOSurface2DAPPLE;
    if (strcmp(func_name, "clCreateImageFromIOSurfaceWithPropertiesAPPLE") == 0) return (void *)clCreateImageFromIOSurfaceWithPropertiesAPPLE;
    if (strcmp(func_name, "clCreateEventFromGLsyncKHR") == 0) return (void *)clCreateEventFromGLsyncKHR;
    if (strcmp(func_name, "clCreateCommandQueueWithPropertiesAPPLE") == 0) return (void *)clCreateCommandQueueWithPropertiesAPPLE;
    if (strcmp(func_name, "clCreateContextAndCommandQueueAPPLE") == 0) return (void *)clCreateContextAndCommandQueueAPPLE;
    if (strcmp(func_name, "clCreateProgramAndKernelsWithSourceAPPLE") == 0) return (void *)clCreateProgramAndKernelsWithSourceAPPLE;
    if (strcmp(func_name, "clSetKernelArgsListAPPLE") == 0) return (void *)clSetKernelArgsListAPPLE;
    if (strcmp(func_name, "clSetKernelArgsVaListAPPLE") == 0) return (void *)clSetKernelArgsVaListAPPLE;
    if (strcmp(func_name, "clSetKernelArgByNameAPPLE") == 0) return (void *)clSetKernelArgByNameAPPLE;
    if (strcmp(func_name, "clCreateProgramPortableBinaryAPPLE") == 0) return (void *)clCreateProgramPortableBinaryAPPLE;
    if (strcmp(func_name, "clGetMemoryAnnotationListAPPLE") == 0) return (void *)clGetMemoryAnnotationListAPPLE;
    return dlsym(RTLD_DEFAULT, func_name);
}

VIM_CL_EXPORT void *clGetExtensionFunctionAddress(const char *func_name)
{
    return clGetExtensionFunctionAddressForPlatform(NULL, func_name);
}
