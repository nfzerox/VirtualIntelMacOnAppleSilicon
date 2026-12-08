/* Host-side PassthroughOpenCL executor.
 * Included by passthrough-opengl-host.c and executed in-process inside
 * libVIMPassthroughOpenGLHost.dylib on the real host macOS OpenCL 1.2 GPU
 * (Apple Silicon Apple M* GPU or Intel Mac discrete/integrated GPU). */
#include <OpenCL/opencl.h>
#include <OpenCL/cl_gl_ext.h>
#include "../PassthroughOpenCL/passthrough-opencl-wire.h"
_Static_assert(sizeof(struct VIMCLHelloHeader) == sizeof(struct DGMessage),
               "VIMCLHelloHeader must match DGMessage layout");

/* Optional GL sharegroup registry shared with PassthroughOpenGL host. */
static pthread_mutex_t vim_cl_gl_sg_lock = PTHREAD_MUTEX_INITIALIZER;
struct VIMCLGLShareEntry {
    uint64_t token;
    CGLShareGroupObj sharegroup;
    uint32_t refs;
};
static struct VIMCLGLShareEntry *vim_cl_gl_sgs = NULL;
static size_t vim_cl_gl_sg_count = 0, vim_cl_gl_sg_cap = 0;
static uint64_t vim_cl_gl_sg_next = 1;

static uint64_t VIMCLRegisterShareGroup(CGLShareGroupObj sg)
{
    if (!sg) return 0;
    pthread_mutex_lock(&vim_cl_gl_sg_lock);
    for (size_t i = 0; i < vim_cl_gl_sg_count; ++i) {
        if (vim_cl_gl_sgs[i].sharegroup == sg) {
            vim_cl_gl_sgs[i].refs++;
            uint64_t tok = vim_cl_gl_sgs[i].token;
            pthread_mutex_unlock(&vim_cl_gl_sg_lock);
            return tok;
        }
    }
    if (vim_cl_gl_sg_count == vim_cl_gl_sg_cap) {
        size_t ncap = vim_cl_gl_sg_cap ? vim_cl_gl_sg_cap * 2 : 16;
        struct VIMCLGLShareEntry *p = realloc(vim_cl_gl_sgs, ncap * sizeof(*p));
        if (!p) { pthread_mutex_unlock(&vim_cl_gl_sg_lock); return 0; }
        vim_cl_gl_sgs = p; vim_cl_gl_sg_cap = ncap;
    }
    uint64_t tok = vim_cl_gl_sg_next++;
    vim_cl_gl_sgs[vim_cl_gl_sg_count++] = (struct VIMCLGLShareEntry){ tok, sg, 1 };
    pthread_mutex_unlock(&vim_cl_gl_sg_lock);
    return tok;
}

static void VIMCLUnregisterShareGroup(CGLShareGroupObj sg)
{
    if (!sg) return;
    pthread_mutex_lock(&vim_cl_gl_sg_lock);
    for (size_t i = 0; i < vim_cl_gl_sg_count; ++i) {
        if (vim_cl_gl_sgs[i].sharegroup == sg) {
            if (--vim_cl_gl_sgs[i].refs == 0) {
                vim_cl_gl_sgs[i] = vim_cl_gl_sgs[--vim_cl_gl_sg_count];
            }
            break;
        }
    }
    pthread_mutex_unlock(&vim_cl_gl_sg_lock);
}

static CGLShareGroupObj VIMCLLookupShareGroup(uint64_t token)
{
    if (!token) return NULL;
    pthread_mutex_lock(&vim_cl_gl_sg_lock);
    CGLShareGroupObj sg = NULL;
    for (size_t i = 0; i < vim_cl_gl_sg_count; ++i) {
        if (vim_cl_gl_sgs[i].token == token) { sg = vim_cl_gl_sgs[i].sharegroup; break; }
    }
    pthread_mutex_unlock(&vim_cl_gl_sg_lock);
    return sg;
}

/* Per-stream object table mapping opaque uint64_t IDs -> real host cl_* handles */
enum VIMCLHostKind {
    VIM_CL_HK_NONE = 0,
    VIM_CL_HK_DEVICE,
    VIM_CL_HK_CONTEXT,
    VIM_CL_HK_QUEUE,
    VIM_CL_HK_MEM,
    VIM_CL_HK_SAMPLER,
    VIM_CL_HK_PROGRAM,
    VIM_CL_HK_KERNEL,
    VIM_CL_HK_EVENT,
};

struct VIMCLHostSlot {
    uint64_t id;
    enum VIMCLHostKind kind;
    void *ptr;
};

struct VIMCLHostState {
    uint32_t guest_ptr_size;
    uint64_t next_id;
    struct VIMCLHostSlot *slots;
    size_t count, cap;
    cl_device_id gpu_devices[8];
    cl_uint gpu_count;
};

static uint64_t VIMCLSlotAdd(struct VIMCLHostState *st, enum VIMCLHostKind kind, void *ptr)
{
    if (!ptr) return 0;
    if (st->count == st->cap) {
        size_t ncap = st->cap ? st->cap * 2 : 64;
        struct VIMCLHostSlot *p = realloc(st->slots, ncap * sizeof(*p));
        if (!p) return 0;
        st->slots = p; st->cap = ncap;
    }
    uint64_t id = st->next_id++;
    st->slots[st->count++] = (struct VIMCLHostSlot){ id, kind, ptr };
    return id;
}

static void *VIMCLSlotGet(struct VIMCLHostState *st, enum VIMCLHostKind kind, uint64_t id)
{
    if (!id) return NULL;
    for (size_t i = 0; i < st->count; ++i) {
        if (st->slots[i].id == id && st->slots[i].kind == kind)
            return st->slots[i].ptr;
    }
    return NULL;
}

static void *VIMCLSlotTake(struct VIMCLHostState *st, enum VIMCLHostKind kind, uint64_t id)
{
    if (!id) return NULL;
    for (size_t i = 0; i < st->count; ++i) {
        if (st->slots[i].id == id && st->slots[i].kind == kind) {
            void *ptr = st->slots[i].ptr;
            st->slots[i] = st->slots[--st->count];
            return ptr;
        }
    }
    return NULL;
}

static void VIMCLHostCleanup(struct VIMCLHostState *st)
{
    /* Drain queues first, then release in dependency order:
     * events -> kernels -> programs -> samplers -> mems -> queues -> contexts -> sub-devices */
    for (size_t i = 0; i < st->count; ++i)
        if (st->slots[i].kind == VIM_CL_HK_QUEUE)
            clFinish((cl_command_queue)st->slots[i].ptr);
    const enum VIMCLHostKind order[] = {
        VIM_CL_HK_EVENT, VIM_CL_HK_KERNEL, VIM_CL_HK_PROGRAM,
        VIM_CL_HK_SAMPLER, VIM_CL_HK_MEM, VIM_CL_HK_QUEUE,
        VIM_CL_HK_CONTEXT, VIM_CL_HK_DEVICE
    };
    for (size_t k = 0; k < sizeof(order)/sizeof(order[0]); ++k) {
        for (size_t i = 0; i < st->count; ++i) {
            if (st->slots[i].kind != order[k] || !st->slots[i].ptr) continue;
            switch (order[k]) {
            case VIM_CL_HK_EVENT: clReleaseEvent((cl_event)st->slots[i].ptr); break;
            case VIM_CL_HK_KERNEL: clReleaseKernel((cl_kernel)st->slots[i].ptr); break;
            case VIM_CL_HK_PROGRAM: clReleaseProgram((cl_program)st->slots[i].ptr); break;
            case VIM_CL_HK_SAMPLER: clReleaseSampler((cl_sampler)st->slots[i].ptr); break;
            case VIM_CL_HK_MEM: clReleaseMemObject((cl_mem)st->slots[i].ptr); break;
            case VIM_CL_HK_QUEUE: clReleaseCommandQueue((cl_command_queue)st->slots[i].ptr); break;
            case VIM_CL_HK_CONTEXT: clReleaseContext((cl_context)st->slots[i].ptr); break;
            case VIM_CL_HK_DEVICE: {
                /* Do not release root devices, only sub-devices */
                int is_root = 0;
                for (cl_uint d = 0; d < st->gpu_count; ++d)
                    if (st->gpu_devices[d] == (cl_device_id)st->slots[i].ptr) is_root = 1;
                if (!is_root) clReleaseDevice((cl_device_id)st->slots[i].ptr);
                break;
            }
            default: break;
            }
            st->slots[i].ptr = NULL;
        }
    }
    free(st->slots);
    st->slots = NULL;
    st->count = st->cap = 0;
}

static int VIMCLReadWaitList(struct VIMCLHostState *st, const uint64_t *ids, uint32_t n,
                             cl_event *out_events, uint32_t cap)
{
    if (n > cap) return -1;
    for (uint32_t i = 0; i < n; ++i) {
        out_events[i] = (cl_event)VIMCLSlotGet(st, VIM_CL_HK_EVENT, ids[i]);
        if (!out_events[i]) return -1;
    }
    return 0;
}

static size_t VIMCLImageElementBytes(const cl_image_format *fmt)
{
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

static int VIMCLSendResp(int fd, const struct VIMCLResp *resp, const void *payload)
{
    if (DGTransfer(fd, (void *)resp, sizeof(*resp), 1)) return -1;
    if (resp->payload_bytes && payload) {
        if (DGTransfer(fd, (void *)payload, resp->payload_bytes, 1)) return -1;
    }
    return 0;
}

static void VIMCLHostHandle(struct VIMCLHostState *st, int fd, const struct VIMCLReq *req,
                            const unsigned char *in)
{
    struct VIMCLResp resp = { .status = CL_SUCCESS, .payload_bytes = 0, .results = {0,0,0,0} };
    void *out_buf = NULL;
    cl_int err = CL_SUCCESS;
    cl_event wait_stack[64];

    switch (req->op) {
    case VIM_CL_OP_GET_DEVICES: {
        uint64_t ids[8] = {0};
        uint32_t count = st->gpu_count;
        for (uint32_t i = 0; i < count; ++i) {
            /* Return existing slot ID if already registered */
            uint64_t existing = 0;
            for (size_t s = 0; s < st->count; ++s) {
                if (st->slots[s].kind == VIM_CL_HK_DEVICE &&
                    st->slots[s].ptr == st->gpu_devices[i]) { existing = st->slots[s].id; break; }
            }
            ids[i] = existing ? existing : VIMCLSlotAdd(st, VIM_CL_HK_DEVICE, st->gpu_devices[i]);
        }
        resp.results[0] = count;
        resp.payload_bytes = count * sizeof(uint64_t);
        out_buf = malloc(resp.payload_bytes ? resp.payload_bytes : 1);
        if (out_buf && resp.payload_bytes) memcpy(out_buf, ids, resp.payload_bytes);
        break;
    }

    case VIM_CL_OP_GET_DEVICE_INFO: {
        cl_device_id dev = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, req->args[0]);
        cl_device_info param = (cl_device_info)req->args[1];
        if (!dev) { resp.status = CL_INVALID_DEVICE; break; }
        size_t sz = 0;
        err = clGetDeviceInfo(dev, param, 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        if (sz > 65536) { resp.status = CL_OUT_OF_HOST_MEMORY; break; }
        out_buf = calloc(1, sz ? sz : 1);
        if (!out_buf) { resp.status = CL_OUT_OF_HOST_MEMORY; break; }
        err = clGetDeviceInfo(dev, param, sz, out_buf, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        /* For 32-bit guests, clamp CL_DEVICE_ADDRESS_BITS/global/alloc sizes safely if needed */
        if (st->guest_ptr_size == 4) {
            if (param == CL_DEVICE_ADDRESS_BITS && sz == sizeof(cl_uint)) {
                *(cl_uint *)out_buf = 32;
            } else if (param == CL_DEVICE_MAX_MEM_ALLOC_SIZE && sz == sizeof(cl_ulong)) {
                cl_ulong v = *(cl_ulong *)out_buf;
                if (v > 512ULL * 1024ULL * 1024ULL) *(cl_ulong *)out_buf = 512ULL * 1024ULL * 1024ULL;
            } else if (param == CL_DEVICE_GLOBAL_MEM_SIZE && sz == sizeof(cl_ulong)) {
                cl_ulong v = *(cl_ulong *)out_buf;
                if (v > 1024ULL * 1024ULL * 1024ULL) *(cl_ulong *)out_buf = 1024ULL * 1024ULL * 1024ULL;
            }
        }
        /* Keep native host GPU device name unmodified for full app compatibility */
        resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_CREATE_SUB_DEVICES: {
        cl_device_id dev = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, req->args[0]);
        if (!dev) { resp.status = CL_INVALID_DEVICE; break; }
        uint32_t prop_count = req->payload_bytes / sizeof(uint64_t);
        cl_device_partition_property *props = calloc(prop_count + 1, sizeof(*props));
        const uint64_t *raw = (const uint64_t *)in;
        for (uint32_t i = 0; i < prop_count; ++i) props[i] = (cl_device_partition_property)raw[i];
        cl_uint num = 0;
        err = clCreateSubDevices(dev, props, 0, NULL, &num);
        if (err == CL_SUCCESS && num > 0 && req->args[1]) {
            cl_device_id *subs = calloc(num, sizeof(*subs));
            err = clCreateSubDevices(dev, props, num, subs, &num);
            if (err == CL_SUCCESS) {
                uint64_t *ids = calloc(num, sizeof(uint64_t));
                for (cl_uint i = 0; i < num; ++i) ids[i] = VIMCLSlotAdd(st, VIM_CL_HK_DEVICE, subs[i]);
                out_buf = ids;
                resp.payload_bytes = num * sizeof(uint64_t);
            }
            free(subs);
        }
        free(props);
        resp.status = err;
        resp.results[0] = num;
        break;
    }

    case VIM_CL_OP_RELEASE_DEVICE: {
        cl_device_id dev = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, req->args[0]);
        if (!dev) { resp.status = CL_INVALID_DEVICE; break; }
        int is_root = 0;
        for (cl_uint d = 0; d < st->gpu_count; ++d)
            if (st->gpu_devices[d] == dev) is_root = 1;
        if (!is_root) {
            VIMCLSlotTake(st, VIM_CL_HK_DEVICE, req->args[0]);
            resp.status = clReleaseDevice(dev);
        }
        break;
    }

    case VIM_CL_OP_CREATE_CONTEXT: {
        uint32_t num_devs = (uint32_t)req->args[0];
        uint64_t gl_sg_token = req->args[1];
        CGLShareGroupObj sg = VIMCLLookupShareGroup(gl_sg_token);
        if (num_devs > 8 || req->payload_bytes < num_devs * sizeof(uint64_t) ||
            (num_devs == 0 && !sg)) {
            resp.status = CL_INVALID_VALUE; break;
        }
        cl_device_id devs[8];
        const uint64_t *dids = (const uint64_t *)in;
        for (uint32_t i = 0; i < num_devs; ++i) {
            devs[i] = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, dids[i]);
            if (!devs[i]) { resp.status = CL_INVALID_DEVICE; break; }
        }
        if (resp.status != CL_SUCCESS) break;
        cl_context_properties props[5] = {0};
        if (sg) {
            props[0] = CL_CONTEXT_PROPERTY_USE_CGL_SHAREGROUP_APPLE;
            props[1] = (cl_context_properties)sg;
            props[2] = 0;
        }
        cl_context ctx = clCreateContext(sg ? props : NULL, num_devs, num_devs ? devs : NULL, NULL, NULL, &err);
        resp.status = err;
        if (err == CL_SUCCESS && ctx) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_CONTEXT, ctx);
        break;
    }

    case VIM_CL_OP_GET_CONTEXT_INFO: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        cl_context_info param = (cl_context_info)req->args[1];
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        size_t sz = 0;
        err = clGetContextInfo(ctx, param, 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetContextInfo(ctx, param, sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_GET_SUPPORTED_IMAGE_FORMATS: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        cl_mem_flags flags = (cl_mem_flags)req->args[1];
        cl_mem_object_type type = (cl_mem_object_type)req->args[2];
        cl_uint num = 0;
        err = clGetSupportedImageFormats(ctx, flags, type, 0, NULL, &num);
        if (err == CL_SUCCESS && num > 0) {
            cl_image_format *fmts = calloc(num, sizeof(*fmts));
            err = clGetSupportedImageFormats(ctx, flags, type, num, fmts, &num);
            if (err == CL_SUCCESS) {
                struct VIMCLImageFormatWire *w = calloc(num, sizeof(*w));
                for (cl_uint i = 0; i < num; ++i) {
                    w[i].channel_order = fmts[i].image_channel_order;
                    w[i].channel_data_type = fmts[i].image_channel_data_type;
                }
                out_buf = w;
                resp.payload_bytes = num * sizeof(*w);
            }
            free(fmts);
        }
        resp.status = err;
        resp.results[0] = num;
        break;
    }

    case VIM_CL_OP_RELEASE_CONTEXT: {
        cl_context ctx = (cl_context)VIMCLSlotTake(st, VIM_CL_HK_CONTEXT, req->args[0]);
        resp.status = ctx ? clReleaseContext(ctx) : CL_INVALID_CONTEXT;
        break;
    }

    case VIM_CL_OP_CREATE_QUEUE: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        cl_device_id dev = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, req->args[1]);
        cl_command_queue_properties props = (cl_command_queue_properties)req->args[2];
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        if (!dev) { resp.status = CL_INVALID_DEVICE; break; }
        cl_command_queue q = clCreateCommandQueue(ctx, dev, props, &err);
        resp.status = err;
        if (err == CL_SUCCESS && q) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_QUEUE, q);
        break;
    }

    case VIM_CL_OP_GET_QUEUE_INFO: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_command_queue_info param = (cl_command_queue_info)req->args[1];
        if (!q) { resp.status = CL_INVALID_COMMAND_QUEUE; break; }
        size_t sz = 0;
        err = clGetCommandQueueInfo(q, param, 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetCommandQueueInfo(q, param, sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_FLUSH: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        resp.status = q ? clFlush(q) : CL_INVALID_COMMAND_QUEUE;
        break;
    }

    case VIM_CL_OP_FINISH: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        resp.status = q ? clFinish(q) : CL_INVALID_COMMAND_QUEUE;
        break;
    }

    case VIM_CL_OP_RELEASE_QUEUE: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotTake(st, VIM_CL_HK_QUEUE, req->args[0]);
        if (q) { clFinish(q); resp.status = clReleaseCommandQueue(q); }
        else resp.status = CL_INVALID_COMMAND_QUEUE;
        break;
    }

    case VIM_CL_OP_CREATE_BUFFER: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        cl_mem_flags flags = (cl_mem_flags)req->args[1];
        size_t size = (size_t)req->args[2];
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        /* Guest sends initial bytes if COPY_HOST_PTR or USE_HOST_PTR was passed */
        cl_mem_flags host_flags = flags & ~(CL_MEM_USE_HOST_PTR | CL_MEM_COPY_HOST_PTR);
        void *init_ptr = NULL;
        if (req->payload_bytes) {
            if (req->payload_bytes != size) { resp.status = CL_INVALID_VALUE; break; }
            host_flags |= CL_MEM_COPY_HOST_PTR;
            init_ptr = (void *)in;
        }
        cl_mem mem = clCreateBuffer(ctx, host_flags, size, init_ptr, &err);
        resp.status = err;
        if (err == CL_SUCCESS && mem) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_MEM, mem);
        break;
    }

    case VIM_CL_OP_CREATE_SUB_BUFFER: {
        cl_mem parent = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[0]);
        if (!parent) { resp.status = CL_INVALID_MEM_OBJECT; break; }
        cl_mem_flags flags = (cl_mem_flags)req->args[1];
        cl_buffer_create_type btype = (cl_buffer_create_type)req->args[2];
        cl_buffer_region reg = { (size_t)req->args[3], (size_t)req->args[4] };
        cl_mem sub = clCreateSubBuffer(parent, flags, btype, &reg, &err);
        resp.status = err;
        if (err == CL_SUCCESS && sub) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_MEM, sub);
        break;
    }

    case VIM_CL_OP_CREATE_IMAGE: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        cl_mem_flags flags = (cl_mem_flags)req->args[1];
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        if (req->payload_bytes < sizeof(struct VIMCLImageFormatWire) + sizeof(struct VIMCLImageDescWire)) {
            resp.status = CL_INVALID_VALUE; break;
        }
        struct VIMCLImageFormatWire fw;
        struct VIMCLImageDescWire dw;
        memcpy(&fw, in, sizeof(fw));
        memcpy(&dw, in + sizeof(fw), sizeof(dw));
        cl_image_format fmt = { fw.channel_order, fw.channel_data_type };
        cl_image_desc desc;
        memset(&desc, 0, sizeof(desc));
        desc.image_type = dw.image_type;
        desc.image_width = (size_t)dw.image_width;
        desc.image_height = (size_t)dw.image_height;
        desc.image_depth = (size_t)dw.image_depth;
        desc.image_array_size = (size_t)dw.image_array_size;
        desc.image_row_pitch = (size_t)dw.image_row_pitch;
        desc.image_slice_pitch = (size_t)dw.image_slice_pitch;
        desc.num_mip_levels = dw.num_mip_levels;
        desc.num_samples = dw.num_samples;
        if (dw.buffer_id) {
            desc.buffer = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, dw.buffer_id);
            if (!desc.buffer) { resp.status = CL_INVALID_MEM_OBJECT; break; }
        }
        size_t hdr_sz = sizeof(fw) + sizeof(dw);
        size_t data_sz = req->payload_bytes - hdr_sz;
        cl_mem_flags host_flags = flags & ~(CL_MEM_USE_HOST_PTR | CL_MEM_COPY_HOST_PTR);
        void *init_ptr = NULL;
        if (data_sz > 0) {
            host_flags |= CL_MEM_COPY_HOST_PTR;
            init_ptr = (void *)(in + hdr_sz);
        } else {
            desc.image_row_pitch = 0;
            desc.image_slice_pitch = 0;
        }
        cl_mem img = clCreateImage(ctx, host_flags, &fmt, &desc, init_ptr, &err);
        resp.status = err;
        if (err == CL_SUCCESS && img) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_MEM, img);
        break;
    }

    case VIM_CL_OP_GET_MEM_INFO: {
        cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[0]);
        cl_mem_info param = (cl_mem_info)req->args[1];
        if (!mem) { resp.status = CL_INVALID_MEM_OBJECT; break; }
        size_t sz = 0;
        err = clGetMemObjectInfo(mem, param, 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetMemObjectInfo(mem, param, sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_GET_IMAGE_INFO: {
        cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[0]);
        cl_image_info param = (cl_image_info)req->args[1];
        if (!mem) { resp.status = CL_INVALID_MEM_OBJECT; break; }
        size_t sz = 0;
        err = clGetImageInfo(mem, param, 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetImageInfo(mem, param, sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_RELEASE_MEM: {
        cl_mem mem = (cl_mem)VIMCLSlotTake(st, VIM_CL_HK_MEM, req->args[0]);
        resp.status = mem ? clReleaseMemObject(mem) : CL_INVALID_MEM_OBJECT;
        break;
    }

    case VIM_CL_OP_CREATE_SAMPLER: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        cl_sampler smp = clCreateSampler(ctx, (cl_bool)req->args[1],
            (cl_addressing_mode)req->args[2], (cl_filter_mode)req->args[3], &err);
        resp.status = err;
        if (err == CL_SUCCESS && smp) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_SAMPLER, smp);
        break;
    }

    case VIM_CL_OP_GET_SAMPLER_INFO: {
        cl_sampler smp = (cl_sampler)VIMCLSlotGet(st, VIM_CL_HK_SAMPLER, req->args[0]);
        if (!smp) { resp.status = CL_INVALID_SAMPLER; break; }
        size_t sz = 0;
        err = clGetSamplerInfo(smp, (cl_sampler_info)req->args[1], 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetSamplerInfo(smp, (cl_sampler_info)req->args[1], sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_RELEASE_SAMPLER: {
        cl_sampler smp = (cl_sampler)VIMCLSlotTake(st, VIM_CL_HK_SAMPLER, req->args[0]);
        resp.status = smp ? clReleaseSampler(smp) : CL_INVALID_SAMPLER;
        break;
    }

    case VIM_CL_OP_CREATE_PROGRAM_SOURCE: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        const char *src = (const char *)in;
        size_t len = req->payload_bytes;
        cl_program prog = clCreateProgramWithSource(ctx, 1, &src, &len, &err);
        resp.status = err;
        if (err == CL_SUCCESS && prog) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_PROGRAM, prog);
        break;
    }

    case VIM_CL_OP_CREATE_PROGRAM_BINARY: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        cl_device_id dev = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, req->args[1]);
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        if (!dev) { resp.status = CL_INVALID_DEVICE; break; }
        size_t len = req->payload_bytes;
        const unsigned char *bin = in;
        cl_int bin_status = CL_SUCCESS;
        cl_program prog = clCreateProgramWithBinary(ctx, 1, &dev, &len, &bin, &bin_status, &err);
        resp.status = err;
        resp.results[1] = (uint64_t)(int64_t)bin_status;
        if (err == CL_SUCCESS && prog) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_PROGRAM, prog);
        break;
    }

    case VIM_CL_OP_CREATE_PROGRAM_BUILTINS: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        cl_device_id dev = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, req->args[1]);
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        if (!dev) { resp.status = CL_INVALID_DEVICE; break; }
        char *names = calloc(1, req->payload_bytes + 1);
        if (req->payload_bytes) memcpy(names, in, req->payload_bytes);
        cl_program prog = clCreateProgramWithBuiltInKernels(ctx, 1, &dev, names, &err);
        free(names);
        resp.status = err;
        if (err == CL_SUCCESS && prog) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_PROGRAM, prog);
        break;
    }

    case VIM_CL_OP_BUILD_PROGRAM: {
        cl_program prog = (cl_program)VIMCLSlotGet(st, VIM_CL_HK_PROGRAM, req->args[0]);
        uint32_t num_devs = (uint32_t)req->args[1];
        if (!prog) { resp.status = CL_INVALID_PROGRAM; break; }
        cl_device_id devs[8];
        if (num_devs > 8 || req->payload_bytes < num_devs * sizeof(uint64_t)) {
            resp.status = CL_INVALID_VALUE; break;
        }
        const uint64_t *dids = (const uint64_t *)in;
        for (uint32_t i = 0; i < num_devs; ++i) {
            devs[i] = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, dids[i]);
            if (!devs[i]) { resp.status = CL_INVALID_DEVICE; break; }
        }
        if (resp.status != CL_SUCCESS) break;
        size_t off = num_devs * sizeof(uint64_t);
        size_t opt_len = req->payload_bytes - off;
        char *opts = NULL;
        if (opt_len > 0) {
            opts = calloc(1, opt_len + 1);
            memcpy(opts, in + off, opt_len);
        }
        resp.status = clBuildProgram(prog, num_devs, num_devs ? devs : NULL, opts, NULL, NULL);
        free(opts);
        break;
    }

    case VIM_CL_OP_COMPILE_PROGRAM: {
        cl_program prog = (cl_program)VIMCLSlotGet(st, VIM_CL_HK_PROGRAM, req->args[0]);
        uint32_t num_devs = (uint32_t)req->args[1];
        uint32_t num_hdrs = (uint32_t)req->args[2];
        uint32_t opt_len = (uint32_t)req->args[3];
        if (!prog) { resp.status = CL_INVALID_PROGRAM; break; }
        if (num_devs > 8 || num_hdrs > 64) { resp.status = CL_INVALID_VALUE; break; }
        size_t pos = 0;
        cl_device_id devs[8];
        if (pos + num_devs * sizeof(uint64_t) > req->payload_bytes) { resp.status = CL_INVALID_VALUE; break; }
        for (uint32_t i = 0; i < num_devs; ++i) {
            uint64_t did; memcpy(&did, in + pos, 8); pos += 8;
            devs[i] = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, did);
            if (!devs[i]) { resp.status = CL_INVALID_DEVICE; break; }
        }
        if (resp.status != CL_SUCCESS) break;
        char *opts = NULL;
        if (opt_len) {
            if (pos + opt_len > req->payload_bytes) { resp.status = CL_INVALID_VALUE; break; }
            opts = calloc(1, opt_len + 1);
            memcpy(opts, in + pos, opt_len); pos += opt_len;
        }
        cl_program hdr_progs[64];
        const char *hdr_names[64];
        char *hdr_name_bufs[64] = {0};
        for (uint32_t i = 0; i < num_hdrs; ++i) {
            if (pos + 12 > req->payload_bytes) { resp.status = CL_INVALID_VALUE; break; }
            uint64_t pid; uint32_t nlen;
            memcpy(&pid, in + pos, 8); pos += 8;
            memcpy(&nlen, in + pos, 4); pos += 4;
            if (pos + nlen > req->payload_bytes) { resp.status = CL_INVALID_VALUE; break; }
            hdr_progs[i] = (cl_program)VIMCLSlotGet(st, VIM_CL_HK_PROGRAM, pid);
            if (!hdr_progs[i]) { resp.status = CL_INVALID_PROGRAM; break; }
            hdr_name_bufs[i] = calloc(1, nlen + 1);
            memcpy(hdr_name_bufs[i], in + pos, nlen); pos += nlen;
            hdr_names[i] = hdr_name_bufs[i];
        }
        if (resp.status == CL_SUCCESS) {
            resp.status = clCompileProgram(prog, num_devs, num_devs ? devs : NULL, opts,
                num_hdrs, num_hdrs ? hdr_progs : NULL, num_hdrs ? hdr_names : NULL, NULL, NULL);
        }
        free(opts);
        for (uint32_t i = 0; i < num_hdrs; ++i) free(hdr_name_bufs[i]);
        break;
    }

    case VIM_CL_OP_LINK_PROGRAM: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        uint32_t num_devs = (uint32_t)req->args[1];
        uint32_t num_progs = (uint32_t)req->args[2];
        uint32_t opt_len = (uint32_t)req->args[3];
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        if (num_devs > 8 || num_progs == 0 || num_progs > 64) { resp.status = CL_INVALID_VALUE; break; }
        size_t pos = 0;
        if (pos + (num_devs + num_progs) * 8 + opt_len > req->payload_bytes) {
            resp.status = CL_INVALID_VALUE; break;
        }
        cl_device_id devs[8];
        for (uint32_t i = 0; i < num_devs; ++i) {
            uint64_t did; memcpy(&did, in + pos, 8); pos += 8;
            devs[i] = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, did);
            if (!devs[i]) { resp.status = CL_INVALID_DEVICE; break; }
        }
        cl_program progs[64];
        for (uint32_t i = 0; i < num_progs && resp.status == CL_SUCCESS; ++i) {
            uint64_t pid; memcpy(&pid, in + pos, 8); pos += 8;
            progs[i] = (cl_program)VIMCLSlotGet(st, VIM_CL_HK_PROGRAM, pid);
            if (!progs[i]) { resp.status = CL_INVALID_PROGRAM; break; }
        }
        if (resp.status != CL_SUCCESS) break;
        char *opts = NULL;
        if (opt_len) {
            opts = calloc(1, opt_len + 1);
            memcpy(opts, in + pos, opt_len);
        }
        cl_program outp = clLinkProgram(ctx, num_devs, num_devs ? devs : NULL, opts,
            num_progs, progs, NULL, NULL, &err);
        free(opts);
        resp.status = err;
        if (err == CL_SUCCESS && outp) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_PROGRAM, outp);
        break;
    }

    case VIM_CL_OP_GET_PROGRAM_INFO: {
        cl_program prog = (cl_program)VIMCLSlotGet(st, VIM_CL_HK_PROGRAM, req->args[0]);
        cl_program_info param = (cl_program_info)req->args[1];
        if (!prog) { resp.status = CL_INVALID_PROGRAM; break; }
        if (param == CL_PROGRAM_BINARIES) {
            /* Return first device's binary directly */
            size_t bsz[8] = {0};
            cl_uint nd = 0;
            err = clGetProgramInfo(prog, CL_PROGRAM_NUM_DEVICES, sizeof(nd), &nd, NULL);
            if (err != CL_SUCCESS || nd == 0 || nd > 8) { resp.status = err ? err : CL_INVALID_PROGRAM; break; }
            err = clGetProgramInfo(prog, CL_PROGRAM_BINARY_SIZES, nd * sizeof(size_t), bsz, NULL);
            if (err != CL_SUCCESS) { resp.status = err; break; }
            unsigned char *ptrs[8] = {0};
            size_t total = bsz[0];
            out_buf = calloc(1, total ? total : 1);
            ptrs[0] = (unsigned char *)out_buf;
            for (cl_uint i = 1; i < nd; ++i) ptrs[i] = bsz[i] ? calloc(1, bsz[i]) : NULL;
            err = clGetProgramInfo(prog, CL_PROGRAM_BINARIES, nd * sizeof(unsigned char *), ptrs, NULL);
            for (cl_uint i = 1; i < nd; ++i) free(ptrs[i]);
            resp.status = err;
            if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)total;
            break;
        }
        size_t sz = 0;
        err = clGetProgramInfo(prog, param, 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetProgramInfo(prog, param, sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_GET_PROGRAM_BUILD_INFO: {
        cl_program prog = (cl_program)VIMCLSlotGet(st, VIM_CL_HK_PROGRAM, req->args[0]);
        cl_device_id dev = (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, req->args[1]);
        cl_program_build_info param = (cl_program_build_info)req->args[2];
        if (!prog) { resp.status = CL_INVALID_PROGRAM; break; }
        if (!dev) { resp.status = CL_INVALID_DEVICE; break; }
        size_t sz = 0;
        err = clGetProgramBuildInfo(prog, dev, param, 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetProgramBuildInfo(prog, dev, param, sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_RELEASE_PROGRAM: {
        cl_program prog = (cl_program)VIMCLSlotTake(st, VIM_CL_HK_PROGRAM, req->args[0]);
        resp.status = prog ? clReleaseProgram(prog) : CL_INVALID_PROGRAM;
        break;
    }

    case VIM_CL_OP_CREATE_KERNEL: {
        cl_program prog = (cl_program)VIMCLSlotGet(st, VIM_CL_HK_PROGRAM, req->args[0]);
        if (!prog) { resp.status = CL_INVALID_PROGRAM; break; }
        char *name = calloc(1, req->payload_bytes + 1);
        if (req->payload_bytes) memcpy(name, in, req->payload_bytes);
        cl_kernel kern = clCreateKernel(prog, name, &err);
        free(name);
        resp.status = err;
        if (err == CL_SUCCESS && kern) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_KERNEL, kern);
        break;
    }

    case VIM_CL_OP_CREATE_KERNELS_IN_PROGRAM: {
        cl_program prog = (cl_program)VIMCLSlotGet(st, VIM_CL_HK_PROGRAM, req->args[0]);
        if (!prog) { resp.status = CL_INVALID_PROGRAM; break; }
        cl_uint num = 0;
        err = clCreateKernelsInProgram(prog, 0, NULL, &num);
        if (err == CL_SUCCESS && num > 0 && req->args[1]) {
            cl_kernel *ks = calloc(num, sizeof(*ks));
            err = clCreateKernelsInProgram(prog, num, ks, &num);
            if (err == CL_SUCCESS) {
                uint64_t *ids = calloc(num, sizeof(uint64_t));
                for (cl_uint i = 0; i < num; ++i) ids[i] = VIMCLSlotAdd(st, VIM_CL_HK_KERNEL, ks[i]);
                out_buf = ids;
                resp.payload_bytes = num * sizeof(uint64_t);
            }
            free(ks);
        }
        resp.status = err;
        resp.results[0] = num;
        break;
    }

    case VIM_CL_OP_SET_KERNEL_ARG: {
        cl_kernel kern = (cl_kernel)VIMCLSlotGet(st, VIM_CL_HK_KERNEL, req->args[0]);
        cl_uint idx = (cl_uint)req->args[1];
        uint32_t kind = (uint32_t)req->args[2];
        size_t arg_size = (size_t)req->args[3];
        if (!kern) { resp.status = CL_INVALID_KERNEL; break; }
        if (kind == VIM_CL_ARG_LOCAL) {
            resp.status = clSetKernelArg(kern, idx, arg_size, NULL);
        } else if (kind == VIM_CL_ARG_NULL_MEM) {
            cl_mem null_mem = NULL;
            resp.status = clSetKernelArg(kern, idx, sizeof(cl_mem), &null_mem);
        } else if (kind == VIM_CL_ARG_MEM) {
            cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[4]);
            if (!mem) { resp.status = CL_INVALID_MEM_OBJECT; break; }
            resp.status = clSetKernelArg(kern, idx, sizeof(cl_mem), &mem);
        } else if (kind == VIM_CL_ARG_SAMPLER) {
            cl_sampler smp = (cl_sampler)VIMCLSlotGet(st, VIM_CL_HK_SAMPLER, req->args[4]);
            if (!smp) { resp.status = CL_INVALID_SAMPLER; break; }
            resp.status = clSetKernelArg(kern, idx, sizeof(cl_sampler), &smp);
        } else {
            if (req->payload_bytes != arg_size) { resp.status = CL_INVALID_ARG_SIZE; break; }
            resp.status = clSetKernelArg(kern, idx, arg_size, req->payload_bytes ? in : NULL);
            if (resp.status == CL_INVALID_ARG_SIZE && st->guest_ptr_size == 4 && arg_size == 4 &&
                in && *(const uint32_t *)in == 0) {
                cl_mem null_mem = NULL;
                resp.status = clSetKernelArg(kern, idx, sizeof(cl_mem), &null_mem);
            }
        }
        break;
    }

    case VIM_CL_OP_GET_KERNEL_INFO: {
        cl_kernel kern = (cl_kernel)VIMCLSlotGet(st, VIM_CL_HK_KERNEL, req->args[0]);
        if (!kern) { resp.status = CL_INVALID_KERNEL; break; }
        size_t sz = 0;
        err = clGetKernelInfo(kern, (cl_kernel_info)req->args[1], 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetKernelInfo(kern, (cl_kernel_info)req->args[1], sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_GET_KERNEL_ARG_INFO: {
        cl_kernel kern = (cl_kernel)VIMCLSlotGet(st, VIM_CL_HK_KERNEL, req->args[0]);
        if (!kern) { resp.status = CL_INVALID_KERNEL; break; }
        size_t sz = 0;
        err = clGetKernelArgInfo(kern, (cl_uint)req->args[1], (cl_kernel_arg_info)req->args[2], 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetKernelArgInfo(kern, (cl_uint)req->args[1], (cl_kernel_arg_info)req->args[2], sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_GET_KERNEL_WG_INFO: {
        cl_kernel kern = (cl_kernel)VIMCLSlotGet(st, VIM_CL_HK_KERNEL, req->args[0]);
        cl_device_id dev = req->args[1] ? (cl_device_id)VIMCLSlotGet(st, VIM_CL_HK_DEVICE, req->args[1]) : NULL;
        if (!kern) { resp.status = CL_INVALID_KERNEL; break; }
        size_t sz = 0;
        err = clGetKernelWorkGroupInfo(kern, dev, (cl_kernel_work_group_info)req->args[2], 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetKernelWorkGroupInfo(kern, dev, (cl_kernel_work_group_info)req->args[2], sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_RELEASE_KERNEL: {
        cl_kernel kern = (cl_kernel)VIMCLSlotTake(st, VIM_CL_HK_KERNEL, req->args[0]);
        resp.status = kern ? clReleaseKernel(kern) : CL_INVALID_KERNEL;
        break;
    }

    case VIM_CL_OP_ENQUEUE_NDRANGE: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_kernel kern = (cl_kernel)VIMCLSlotGet(st, VIM_CL_HK_KERNEL, req->args[1]);
        int want_ev = (int)req->args[2];
        if (!q) { resp.status = CL_INVALID_COMMAND_QUEUE; break; }
        if (!kern) { resp.status = CL_INVALID_KERNEL; break; }
        if (req->payload_bytes < sizeof(struct VIMCLNDRangeWire)) { resp.status = CL_INVALID_VALUE; break; }
        struct VIMCLNDRangeWire nd;
        memcpy(&nd, in, sizeof(nd));
        if (req->payload_bytes < sizeof(nd) + nd.num_wait_events * sizeof(uint64_t)) {
            resp.status = CL_INVALID_VALUE; break;
        }
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + sizeof(nd)), nd.num_wait_events, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        size_t goff[3] = { (size_t)nd.global_offset[0], (size_t)nd.global_offset[1], (size_t)nd.global_offset[2] };
        size_t gsz[3] = { (size_t)nd.global_size[0], (size_t)nd.global_size[1], (size_t)nd.global_size[2] };
        size_t lsz[3] = { (size_t)nd.local_size[0], (size_t)nd.local_size[1], (size_t)nd.local_size[2] };
        cl_event ev = NULL;
        resp.status = clEnqueueNDRangeKernel(q, kern, nd.work_dim,
            nd.has_offset ? goff : NULL, gsz, nd.has_local ? lsz : NULL,
            nd.num_wait_events, nd.num_wait_events ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_TASK: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_kernel kern = (cl_kernel)VIMCLSlotGet(st, VIM_CL_HK_KERNEL, req->args[1]);
        int want_ev = (int)req->args[2];
        uint32_t nw = (uint32_t)req->args[3];
        if (!q || !kern) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_KERNEL; break; }
        if (req->payload_bytes < nw * 8 || VIMCLReadWaitList(st, (const uint64_t *)in, nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        cl_event ev = NULL;
        resp.status = clEnqueueTask(q, kern, nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_READ_BUFFER: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        size_t offset = (size_t)req->args[2], size = (size_t)req->args[3];
        int want_ev = (int)req->args[4];
        uint32_t nw = (uint32_t)req->args[5];
        if (!q || !mem) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (size > VIM_CL_MAX_PAYLOAD) { resp.status = CL_OUT_OF_HOST_MEMORY; break; }
        if (req->payload_bytes < nw * 8 || VIMCLReadWaitList(st, (const uint64_t *)in, nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        out_buf = malloc(size ? size : 1);
        if (!out_buf) { resp.status = CL_OUT_OF_HOST_MEMORY; break; }
        cl_event ev = NULL;
        /* Always blocking on host so out_buf is complete before sending over wire */
        resp.status = clEnqueueReadBuffer(q, mem, CL_TRUE, offset, size, out_buf,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS) {
            resp.payload_bytes = (uint32_t)size;
            if (ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        }
        break;
    }

    case VIM_CL_OP_ENQUEUE_WRITE_BUFFER: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        size_t offset = (size_t)req->args[2], size = (size_t)req->args[3];
        int want_ev = (int)req->args[4];
        uint32_t nw = (uint32_t)req->args[5];
        if (!q || !mem) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes != nw * 8 + size) { resp.status = CL_INVALID_VALUE; break; }
        if (VIMCLReadWaitList(st, (const uint64_t *)in, nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        cl_event ev = NULL;
        /* Blocking on host ensures buffer `in` is consumed before returning */
        resp.status = clEnqueueWriteBuffer(q, mem, CL_TRUE, offset, size, in + nw * 8,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_COPY_BUFFER: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem src = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        cl_mem dst = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[2]);
        size_t soff = (size_t)req->args[3], doff = (size_t)req->args[4], size = (size_t)req->args[5];
        int want_ev = (int)req->args[6];
        uint32_t nw = (uint32_t)req->args[7];
        if (!q || !src || !dst) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < nw * 8 || VIMCLReadWaitList(st, (const uint64_t *)in, nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        cl_event ev = NULL;
        resp.status = clEnqueueCopyBuffer(q, src, dst, soff, doff, size,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_READ_BUFFER_RECT: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        int want_ev = (int)req->args[2];
        uint32_t nw = (uint32_t)req->args[3];
        if (!q || !mem) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < sizeof(struct VIMCLBufferRectWire) + nw * 8) {
            resp.status = CL_INVALID_VALUE; break;
        }
        struct VIMCLBufferRectWire r; memcpy(&r, in, sizeof(r));
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + sizeof(r)), nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        size_t bo[3] = { (size_t)r.buffer_origin[0], (size_t)r.buffer_origin[1], (size_t)r.buffer_origin[2] };
        size_t ho[3] = { 0, 0, 0 };
        size_t reg[3] = { (size_t)r.region[0], (size_t)r.region[1], (size_t)r.region[2] };
        size_t tight = reg[0] * reg[1] * reg[2];
        if (tight > VIM_CL_MAX_PAYLOAD) { resp.status = CL_OUT_OF_HOST_MEMORY; break; }
        out_buf = malloc(tight ? tight : 1);
        if (!out_buf) { resp.status = CL_OUT_OF_HOST_MEMORY; break; }
        cl_event ev = NULL;
        resp.status = clEnqueueReadBufferRect(q, mem, CL_TRUE, bo, ho, reg,
            (size_t)r.buffer_row_pitch, (size_t)r.buffer_slice_pitch,
            reg[0], reg[0] * reg[1], out_buf, nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS) {
            resp.payload_bytes = (uint32_t)tight;
            if (ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        }
        break;
    }

    case VIM_CL_OP_ENQUEUE_WRITE_BUFFER_RECT: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        int want_ev = (int)req->args[2];
        uint32_t nw = (uint32_t)req->args[3];
        if (!q || !mem) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < sizeof(struct VIMCLBufferRectWire) + nw * 8) {
            resp.status = CL_INVALID_VALUE; break;
        }
        struct VIMCLBufferRectWire r; memcpy(&r, in, sizeof(r));
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + sizeof(r)), nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        size_t bo[3] = { (size_t)r.buffer_origin[0], (size_t)r.buffer_origin[1], (size_t)r.buffer_origin[2] };
        size_t ho[3] = { 0, 0, 0 };
        size_t reg[3] = { (size_t)r.region[0], (size_t)r.region[1], (size_t)r.region[2] };
        size_t hdr = sizeof(r) + nw * 8;
        size_t tight = reg[0] * reg[1] * reg[2];
        if (req->payload_bytes != hdr + tight) { resp.status = CL_INVALID_VALUE; break; }
        cl_event ev = NULL;
        resp.status = clEnqueueWriteBufferRect(q, mem, CL_TRUE, bo, ho, reg,
            (size_t)r.buffer_row_pitch, (size_t)r.buffer_slice_pitch,
            reg[0], reg[0] * reg[1], in + hdr, nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_COPY_BUFFER_RECT: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem src = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        cl_mem dst = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[2]);
        int want_ev = (int)req->args[3];
        uint32_t nw = (uint32_t)req->args[4];
        if (!q || !src || !dst) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < sizeof(struct VIMCLCopyBufferRectWire) + nw * 8) {
            resp.status = CL_INVALID_VALUE; break;
        }
        struct VIMCLCopyBufferRectWire r; memcpy(&r, in, sizeof(r));
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + sizeof(r)), nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        size_t so[3] = { (size_t)r.src_origin[0], (size_t)r.src_origin[1], (size_t)r.src_origin[2] };
        size_t do_[3] = { (size_t)r.dst_origin[0], (size_t)r.dst_origin[1], (size_t)r.dst_origin[2] };
        size_t reg[3] = { (size_t)r.region[0], (size_t)r.region[1], (size_t)r.region[2] };
        cl_event ev = NULL;
        resp.status = clEnqueueCopyBufferRect(q, src, dst, so, do_, reg,
            (size_t)r.src_row_pitch, (size_t)r.src_slice_pitch,
            (size_t)r.dst_row_pitch, (size_t)r.dst_slice_pitch,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_FILL_BUFFER: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        size_t pat_sz = (size_t)req->args[2], offset = (size_t)req->args[3], size = (size_t)req->args[4];
        int want_ev = (int)req->args[5];
        uint32_t nw = (uint32_t)req->args[6];
        if (!q || !mem) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (pat_sz == 0 || pat_sz > 128 || (size % pat_sz) != 0 || (offset % pat_sz) != 0 ||
            req->payload_bytes != nw * 8 + pat_sz) { resp.status = CL_INVALID_VALUE; break; }
        if (VIMCLReadWaitList(st, (const uint64_t *)in, nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        /* Apple Silicon OpenCL's clEnqueueFillBuffer does not reliably order/write
         * before a subsequent NDRangeKernel on the same queue; tile + WriteBuffer
         * guarantees exact OpenCL 1.2 conformance on both Apple Silicon and Intel. */
        const unsigned char *pat = in + nw * 8;
        if (size == 0) {
            cl_event ev = NULL;
            resp.status = clEnqueueMarkerWithWaitList(q, nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
            if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
            break;
        }
        size_t chunk_max = (size < 4u * 1024u * 1024u) ? size : (4u * 1024u * 1024u);
        chunk_max = (chunk_max / pat_sz) * pat_sz;
        unsigned char *tiled = malloc(chunk_max);
        if (!tiled) { resp.status = CL_OUT_OF_HOST_MEMORY; break; }
        for (size_t p = 0; p < chunk_max; p += pat_sz) memcpy(tiled + p, pat, pat_sz);
        cl_event ev = NULL;
        size_t done = 0;
        resp.status = CL_SUCCESS;
        while (done < size) {
            size_t n = size - done;
            if (n > chunk_max) n = chunk_max;
            int is_first = (done == 0);
            int is_last = (done + n == size);
            resp.status = clEnqueueWriteBuffer(q, mem, CL_TRUE, offset + done, n, tiled,
                is_first ? nw : 0, (is_first && nw) ? wait_stack : NULL,
                (is_last && want_ev) ? &ev : NULL);
            if (resp.status != CL_SUCCESS) break;
            done += n;
        }
        free(tiled);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_READ_IMAGE: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem img = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        int want_ev = (int)req->args[2];
        uint32_t nw = (uint32_t)req->args[3];
        if (!q || !img) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < sizeof(struct VIMCLImageTransferWire) + nw * 8) {
            resp.status = CL_INVALID_VALUE; break;
        }
        struct VIMCLImageTransferWire tr; memcpy(&tr, in, sizeof(tr));
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + sizeof(tr)), nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        cl_image_format fmt = {0, 0};
        err = clGetImageInfo(img, CL_IMAGE_FORMAT, sizeof(fmt), &fmt, NULL);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        size_t elem = VIMCLImageElementBytes(&fmt);
        size_t org[3] = { (size_t)tr.origin[0], (size_t)tr.origin[1], (size_t)tr.origin[2] };
        size_t reg[3] = { (size_t)tr.region[0], (size_t)tr.region[1], (size_t)tr.region[2] };
        size_t row = reg[0] * elem;
        size_t slice = row * reg[1];
        size_t total = slice * reg[2];
        if (total > VIM_CL_MAX_PAYLOAD) { resp.status = CL_OUT_OF_HOST_MEMORY; break; }
        out_buf = malloc(total ? total : 1);
        if (!out_buf) { resp.status = CL_OUT_OF_HOST_MEMORY; break; }
        cl_event ev = NULL;
        resp.status = clEnqueueReadImage(q, img, CL_TRUE, org, reg, row, reg[2] > 1 ? slice : 0,
            out_buf, nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS) {
            resp.payload_bytes = (uint32_t)total;
            resp.results[1] = elem;
            if (ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        }
        break;
    }

    case VIM_CL_OP_ENQUEUE_WRITE_IMAGE: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem img = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        int want_ev = (int)req->args[2];
        uint32_t nw = (uint32_t)req->args[3];
        if (!q || !img) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < sizeof(struct VIMCLImageTransferWire) + nw * 8) {
            resp.status = CL_INVALID_VALUE; break;
        }
        struct VIMCLImageTransferWire tr; memcpy(&tr, in, sizeof(tr));
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + sizeof(tr)), nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        size_t org[3] = { (size_t)tr.origin[0], (size_t)tr.origin[1], (size_t)tr.origin[2] };
        size_t reg[3] = { (size_t)tr.region[0], (size_t)tr.region[1], (size_t)tr.region[2] };
        size_t hdr = sizeof(tr) + nw * 8;
        cl_event ev = NULL;
        resp.status = clEnqueueWriteImage(q, img, CL_TRUE, org, reg,
            (size_t)tr.row_pitch, (size_t)tr.slice_pitch, in + hdr,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_COPY_IMAGE: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem src = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        cl_mem dst = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[2]);
        int want_ev = (int)req->args[3];
        uint32_t nw = (uint32_t)req->args[4];
        if (!q || !src || !dst) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < sizeof(struct VIMCLImageCopyWire) + nw * 8) {
            resp.status = CL_INVALID_VALUE; break;
        }
        struct VIMCLImageCopyWire cp; memcpy(&cp, in, sizeof(cp));
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + sizeof(cp)), nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        size_t so[3] = { (size_t)cp.src_origin[0], (size_t)cp.src_origin[1], (size_t)cp.src_origin[2] };
        size_t do_[3] = { (size_t)cp.dst_origin[0], (size_t)cp.dst_origin[1], (size_t)cp.dst_origin[2] };
        size_t reg[3] = { (size_t)cp.region[0], (size_t)cp.region[1], (size_t)cp.region[2] };
        cl_event ev = NULL;
        resp.status = clEnqueueCopyImage(q, src, dst, so, do_, reg,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_COPY_IMAGE_TO_BUFFER: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem src = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        cl_mem dst = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[2]);
        size_t doff = (size_t)req->args[3];
        int want_ev = (int)req->args[4];
        uint32_t nw = (uint32_t)req->args[5];
        if (!q || !src || !dst) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < 48 + nw * 8) { resp.status = CL_INVALID_VALUE; break; }
        uint64_t oreg[6]; memcpy(oreg, in, 48);
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + 48), nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        size_t so[3] = { (size_t)oreg[0], (size_t)oreg[1], (size_t)oreg[2] };
        size_t reg[3] = { (size_t)oreg[3], (size_t)oreg[4], (size_t)oreg[5] };
        cl_event ev = NULL;
        resp.status = clEnqueueCopyImageToBuffer(q, src, dst, so, reg, doff,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_COPY_BUFFER_TO_IMAGE: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem src = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        cl_mem dst = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[2]);
        size_t soff = (size_t)req->args[3];
        int want_ev = (int)req->args[4];
        uint32_t nw = (uint32_t)req->args[5];
        if (!q || !src || !dst) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < 48 + nw * 8) { resp.status = CL_INVALID_VALUE; break; }
        uint64_t oreg[6]; memcpy(oreg, in, 48);
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + 48), nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        size_t do_[3] = { (size_t)oreg[0], (size_t)oreg[1], (size_t)oreg[2] };
        size_t reg[3] = { (size_t)oreg[3], (size_t)oreg[4], (size_t)oreg[5] };
        cl_event ev = NULL;
        resp.status = clEnqueueCopyBufferToImage(q, src, dst, soff, do_, reg,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_FILL_IMAGE: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        cl_mem img = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[1]);
        int want_ev = (int)req->args[2];
        uint32_t nw = (uint32_t)req->args[3];
        if (!q || !img) { resp.status = !q ? CL_INVALID_COMMAND_QUEUE : CL_INVALID_MEM_OBJECT; break; }
        if (req->payload_bytes < 64 + nw * 8) { resp.status = CL_INVALID_VALUE; break; }
        unsigned char fill_color[16]; memcpy(fill_color, in, 16);
        uint64_t oreg[6]; memcpy(oreg, in + 16, 48);
        if (VIMCLReadWaitList(st, (const uint64_t *)(in + 64), nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        size_t org[3] = { (size_t)oreg[0], (size_t)oreg[1], (size_t)oreg[2] };
        size_t reg[3] = { (size_t)oreg[3], (size_t)oreg[4], (size_t)oreg[5] };
        cl_event ev = NULL;
        resp.status = clEnqueueFillImage(q, img, fill_color, org, reg,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_MIGRATE_MEM: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        uint32_t nm = (uint32_t)req->args[1];
        cl_mem_migration_flags mflags = (cl_mem_migration_flags)req->args[2];
        int want_ev = (int)req->args[3];
        uint32_t nw = (uint32_t)req->args[4];
        if (!q) { resp.status = CL_INVALID_COMMAND_QUEUE; break; }
        if (nm == 0 || nm > 64 || req->payload_bytes < (nm + nw) * 8) { resp.status = CL_INVALID_VALUE; break; }
        cl_mem mems[64];
        const uint64_t *raw = (const uint64_t *)in;
        for (uint32_t i = 0; i < nm; ++i) {
            mems[i] = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, raw[i]);
            if (!mems[i]) { resp.status = CL_INVALID_MEM_OBJECT; break; }
        }
        if (resp.status != CL_SUCCESS) break;
        if (VIMCLReadWaitList(st, raw + nm, nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        cl_event ev = NULL;
        resp.status = clEnqueueMigrateMemObjects(q, nm, mems, mflags,
            nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_ENQUEUE_MARKER:
    case VIM_CL_OP_ENQUEUE_BARRIER: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        int want_ev = (int)req->args[1];
        uint32_t nw = (uint32_t)req->args[2];
        if (!q) { resp.status = CL_INVALID_COMMAND_QUEUE; break; }
        if (req->payload_bytes < nw * 8 || VIMCLReadWaitList(st, (const uint64_t *)in, nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        cl_event ev = NULL;
        if (req->op == VIM_CL_OP_ENQUEUE_MARKER)
            resp.status = clEnqueueMarkerWithWaitList(q, nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        else
            resp.status = clEnqueueBarrierWithWaitList(q, nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_WAIT_FOR_EVENTS: {
        uint32_t nw = (uint32_t)req->args[0];
        if (nw == 0 || req->payload_bytes < nw * 8 || VIMCLReadWaitList(st, (const uint64_t *)in, nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT; break;
        }
        resp.status = clWaitForEvents(nw, wait_stack);
        break;
    }

    case VIM_CL_OP_GET_EVENT_INFO: {
        cl_event ev = (cl_event)VIMCLSlotGet(st, VIM_CL_HK_EVENT, req->args[0]);
        if (!ev) { resp.status = CL_INVALID_EVENT; break; }
        size_t sz = 0;
        err = clGetEventInfo(ev, (cl_event_info)req->args[1], 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetEventInfo(ev, (cl_event_info)req->args[1], sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_GET_EVENT_PROFILING_INFO: {
        cl_event ev = (cl_event)VIMCLSlotGet(st, VIM_CL_HK_EVENT, req->args[0]);
        if (!ev) { resp.status = CL_INVALID_EVENT; break; }
        cl_ulong ts = 0;
        resp.status = clGetEventProfilingInfo(ev, (cl_profiling_info)req->args[1], sizeof(ts), &ts, NULL);
        resp.results[0] = ts;
        break;
    }

    case VIM_CL_OP_CREATE_USER_EVENT: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        cl_event ev = clCreateUserEvent(ctx, &err);
        resp.status = err;
        if (err == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_SET_USER_EVENT_STATUS: {
        cl_event ev = (cl_event)VIMCLSlotGet(st, VIM_CL_HK_EVENT, req->args[0]);
        resp.status = ev ? clSetUserEventStatus(ev, (cl_int)req->args[1]) : CL_INVALID_EVENT;
        break;
    }

    case VIM_CL_OP_RELEASE_EVENT: {
        cl_event ev = (cl_event)VIMCLSlotTake(st, VIM_CL_HK_EVENT, req->args[0]);
        resp.status = ev ? clReleaseEvent(ev) : CL_INVALID_EVENT;
        break;
    }

    /* GL Interop */
    case VIM_CL_OP_CREATE_FROM_GL_BUFFER: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        cl_mem mem = clCreateFromGLBuffer(ctx, (cl_mem_flags)req->args[1], (cl_GLuint)req->args[2], &err);
        resp.status = err;
        if (err == CL_SUCCESS && mem) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_MEM, mem);
        break;
    }

    case VIM_CL_OP_CREATE_FROM_GL_TEXTURE: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        cl_mem mem = clCreateFromGLTexture(ctx, (cl_mem_flags)req->args[1],
            (cl_GLenum)req->args[2], (cl_GLint)req->args[3], (cl_GLuint)req->args[4], &err);
        resp.status = err;
        if (err == CL_SUCCESS && mem) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_MEM, mem);
        break;
    }

    case VIM_CL_OP_CREATE_FROM_GL_RENDERBUFFER: {
        cl_context ctx = (cl_context)VIMCLSlotGet(st, VIM_CL_HK_CONTEXT, req->args[0]);
        if (!ctx) { resp.status = CL_INVALID_CONTEXT; break; }
        cl_mem mem = clCreateFromGLRenderbuffer(ctx, (cl_mem_flags)req->args[1], (cl_GLuint)req->args[2], &err);
        resp.status = err;
        if (err == CL_SUCCESS && mem) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_MEM, mem);
        break;
    }

    case VIM_CL_OP_GET_GL_OBJECT_INFO: {
        cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[0]);
        if (!mem) { resp.status = CL_INVALID_MEM_OBJECT; break; }
        cl_gl_object_type otype = 0; cl_GLuint oname = 0;
        resp.status = clGetGLObjectInfo(mem, &otype, &oname);
        resp.results[0] = otype;
        resp.results[1] = oname;
        break;
    }

    case VIM_CL_OP_GET_GL_TEXTURE_INFO: {
        cl_mem mem = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, req->args[0]);
        if (!mem) { resp.status = CL_INVALID_MEM_OBJECT; break; }
        size_t sz = 0;
        err = clGetGLTextureInfo(mem, (cl_gl_texture_info)req->args[1], 0, NULL, &sz);
        if (err != CL_SUCCESS) { resp.status = err; break; }
        out_buf = calloc(1, sz ? sz : 1);
        err = clGetGLTextureInfo(mem, (cl_gl_texture_info)req->args[1], sz, out_buf, &sz);
        resp.status = err;
        if (err == CL_SUCCESS) resp.payload_bytes = (uint32_t)sz;
        break;
    }

    case VIM_CL_OP_ENQUEUE_ACQUIRE_GL:
    case VIM_CL_OP_ENQUEUE_RELEASE_GL: {
        cl_command_queue q = (cl_command_queue)VIMCLSlotGet(st, VIM_CL_HK_QUEUE, req->args[0]);
        uint32_t nm = (uint32_t)req->args[1];
        int want_ev = (int)req->args[2];
        uint32_t nw = (uint32_t)req->args[3];
        if (!q) { resp.status = CL_INVALID_COMMAND_QUEUE; break; }
        if (nm == 0 || nm > 64 || req->payload_bytes < (nm + nw) * 8) { resp.status = CL_INVALID_VALUE; break; }
        cl_mem mems[64];
        const uint64_t *raw = (const uint64_t *)in;
        for (uint32_t i = 0; i < nm; ++i) {
            mems[i] = (cl_mem)VIMCLSlotGet(st, VIM_CL_HK_MEM, raw[i]);
            if (!mems[i]) { resp.status = CL_INVALID_MEM_OBJECT; break; }
        }
        if (resp.status != CL_SUCCESS) break;
        if (VIMCLReadWaitList(st, raw + nm, nw, wait_stack, 64)) {
            resp.status = CL_INVALID_EVENT_WAIT_LIST; break;
        }
        cl_event ev = NULL;
        if (req->op == VIM_CL_OP_ENQUEUE_ACQUIRE_GL)
            resp.status = clEnqueueAcquireGLObjects(q, nm, mems, nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        else
            resp.status = clEnqueueReleaseGLObjects(q, nm, mems, nw, nw ? wait_stack : NULL, want_ev ? &ev : NULL);
        if (resp.status == CL_SUCCESS && ev) resp.results[0] = VIMCLSlotAdd(st, VIM_CL_HK_EVENT, ev);
        break;
    }

    case VIM_CL_OP_UNLOAD_COMPILER:
        resp.status = clUnloadCompiler();
        break;

    default:
        resp.status = CL_INVALID_OPERATION;
        break;
    }

    VIMCLSendResp(fd, &resp, out_buf);
    free(out_buf);
}

static int VIMOpenCLHostInit(struct VIMCLHostState *st, int fd, const struct DGMessage *hello)
{
    memset(st, 0, sizeof(*st));
    st->next_id = 1;
    st->guest_ptr_size = (hello->args[2] == 4) ? 4u : 8u;

    cl_uint ngpu = 0;
    if (clGetDeviceIDs(NULL, CL_DEVICE_TYPE_GPU, 0, NULL, &ngpu) == CL_SUCCESS && ngpu > 0) {
        if (ngpu > 8) ngpu = 8;
        if (clGetDeviceIDs(NULL, CL_DEVICE_TYPE_GPU, ngpu, st->gpu_devices, &st->gpu_count) != CL_SUCCESS)
            st->gpu_count = 0;
    }

    struct VIMCLResp hresp = {
        .status = (hello->args[0] == VIM_CL_WIRE_MAGIC && hello->args[1] == VIM_CL_WIRE_VERSION)
                  ? CL_SUCCESS : CL_INVALID_VALUE,
        .payload_bytes = 0,
        .results = { VIM_CL_WIRE_MAGIC, VIM_CL_WIRE_VERSION, st->gpu_count, 0 },
    };
    if (VIMCLSendResp(fd, &hresp, NULL) || hresp.status != CL_SUCCESS) {
        VIMCLHostCleanup(st);
        return -1;
    }
    return 0;
}

static void VIMOpenCLHostServe(int fd, const struct DGMessage *hello)
{
    struct VIMCLHostState st;
    if (VIMOpenCLHostInit(&st, fd, hello) != 0) return;

    for (;;) {
        struct VIMCLReq req;
        if (DGTransfer(fd, &req, sizeof(req), 0)) break;
        if (req.payload_bytes > VIM_CL_MAX_PAYLOAD) break;
        unsigned char *in_buf = NULL;
        if (req.payload_bytes > 0) {
            in_buf = malloc(req.payload_bytes);
            if (!in_buf) break;
            if (DGTransfer(fd, in_buf, req.payload_bytes, 0)) { free(in_buf); break; }
        }
        VIMCLHostHandle(&st, fd, &req, in_buf);
        free(in_buf);
    }

    VIMCLHostCleanup(&st);
}
