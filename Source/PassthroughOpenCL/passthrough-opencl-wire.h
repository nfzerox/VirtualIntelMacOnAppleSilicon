/* Shared wire protocol for PassthroughOpenCL (guest <-> host OpenCL 1.2).
 * Multiplexes cleanly over the existing PassthroughOpenGLTransport / VMsvga2
 * type-2 stream via an initial DGMessage with op == VIM_CL_HELLO. */
#ifndef VIM_PASSTHROUGH_OPENCL_WIRE_H
#define VIM_PASSTHROUGH_OPENCL_WIRE_H

#include <stdint.h>
#include <stddef.h>

#define VIM_CL_HELLO        0x20000u
#define VIM_CL_WIRE_MAGIC   UINT64_C(0x56494D4F434C3132) /* "VIMOCL12" */
#define VIM_CL_WIRE_VERSION 1u
#define VIM_CL_MAX_PAYLOAD  (256u * 1024u * 1024u)

/* Must match struct DGMessage layout exactly (verified by _Static_assert on host). */
struct VIMCLHelloHeader {
    uint32_t op;
    uint32_t context;
    uint32_t bytes;
    uint32_t flags;
    uint64_t args[16];
};

enum VIMCLOp {
    VIM_CL_OP_GET_DEVICES = 1,
    VIM_CL_OP_GET_DEVICE_INFO = 2,
    VIM_CL_OP_CREATE_SUB_DEVICES = 3,
    VIM_CL_OP_RELEASE_DEVICE = 4,

    VIM_CL_OP_CREATE_CONTEXT = 10,
    VIM_CL_OP_GET_CONTEXT_INFO = 11,
    VIM_CL_OP_GET_SUPPORTED_IMAGE_FORMATS = 12,
    VIM_CL_OP_RELEASE_CONTEXT = 13,

    VIM_CL_OP_CREATE_QUEUE = 20,
    VIM_CL_OP_GET_QUEUE_INFO = 21,
    VIM_CL_OP_FLUSH = 22,
    VIM_CL_OP_FINISH = 23,
    VIM_CL_OP_RELEASE_QUEUE = 24,

    VIM_CL_OP_CREATE_BUFFER = 30,
    VIM_CL_OP_CREATE_SUB_BUFFER = 31,
    VIM_CL_OP_CREATE_IMAGE = 32,
    VIM_CL_OP_GET_MEM_INFO = 33,
    VIM_CL_OP_GET_IMAGE_INFO = 34,
    VIM_CL_OP_RELEASE_MEM = 35,

    VIM_CL_OP_CREATE_SAMPLER = 40,
    VIM_CL_OP_GET_SAMPLER_INFO = 41,
    VIM_CL_OP_RELEASE_SAMPLER = 42,

    VIM_CL_OP_CREATE_PROGRAM_SOURCE = 50,
    VIM_CL_OP_CREATE_PROGRAM_BINARY = 51,
    VIM_CL_OP_CREATE_PROGRAM_BUILTINS = 52,
    VIM_CL_OP_BUILD_PROGRAM = 53,
    VIM_CL_OP_COMPILE_PROGRAM = 54,
    VIM_CL_OP_LINK_PROGRAM = 55,
    VIM_CL_OP_GET_PROGRAM_INFO = 56,
    VIM_CL_OP_GET_PROGRAM_BUILD_INFO = 57,
    VIM_CL_OP_RELEASE_PROGRAM = 58,

    VIM_CL_OP_CREATE_KERNEL = 60,
    VIM_CL_OP_CREATE_KERNELS_IN_PROGRAM = 61,
    VIM_CL_OP_SET_KERNEL_ARG = 62,
    VIM_CL_OP_GET_KERNEL_INFO = 63,
    VIM_CL_OP_GET_KERNEL_ARG_INFO = 64,
    VIM_CL_OP_GET_KERNEL_WG_INFO = 65,
    VIM_CL_OP_RELEASE_KERNEL = 66,

    VIM_CL_OP_ENQUEUE_NDRANGE = 70,
    VIM_CL_OP_ENQUEUE_TASK = 71,
    VIM_CL_OP_ENQUEUE_READ_BUFFER = 72,
    VIM_CL_OP_ENQUEUE_WRITE_BUFFER = 73,
    VIM_CL_OP_ENQUEUE_COPY_BUFFER = 74,
    VIM_CL_OP_ENQUEUE_READ_BUFFER_RECT = 75,
    VIM_CL_OP_ENQUEUE_WRITE_BUFFER_RECT = 76,
    VIM_CL_OP_ENQUEUE_COPY_BUFFER_RECT = 77,
    VIM_CL_OP_ENQUEUE_FILL_BUFFER = 78,
    VIM_CL_OP_ENQUEUE_READ_IMAGE = 79,
    VIM_CL_OP_ENQUEUE_WRITE_IMAGE = 80,
    VIM_CL_OP_ENQUEUE_COPY_IMAGE = 81,
    VIM_CL_OP_ENQUEUE_COPY_IMAGE_TO_BUFFER = 82,
    VIM_CL_OP_ENQUEUE_COPY_BUFFER_TO_IMAGE = 83,
    VIM_CL_OP_ENQUEUE_FILL_IMAGE = 84,
    VIM_CL_OP_ENQUEUE_MIGRATE_MEM = 85,
    VIM_CL_OP_ENQUEUE_MARKER = 86,
    VIM_CL_OP_ENQUEUE_BARRIER = 87,

    VIM_CL_OP_WAIT_FOR_EVENTS = 90,
    VIM_CL_OP_GET_EVENT_INFO = 91,
    VIM_CL_OP_GET_EVENT_PROFILING_INFO = 92,
    VIM_CL_OP_CREATE_USER_EVENT = 93,
    VIM_CL_OP_SET_USER_EVENT_STATUS = 94,
    VIM_CL_OP_RELEASE_EVENT = 95,

    /* GL Interop (cl_APPLE_gl_sharing) */
    VIM_CL_OP_CREATE_FROM_GL_BUFFER = 100,
    VIM_CL_OP_CREATE_FROM_GL_TEXTURE = 101,
    VIM_CL_OP_CREATE_FROM_GL_RENDERBUFFER = 102,
    VIM_CL_OP_GET_GL_OBJECT_INFO = 103,
    VIM_CL_OP_GET_GL_TEXTURE_INFO = 104,
    VIM_CL_OP_ENQUEUE_ACQUIRE_GL = 105,
    VIM_CL_OP_ENQUEUE_RELEASE_GL = 106,

    VIM_CL_OP_UNLOAD_COMPILER = 110,
};

/* Kernel arg kind tags for VIM_CL_OP_SET_KERNEL_ARG */
enum VIMCLArgKind {
    VIM_CL_ARG_VALUE = 0,
    VIM_CL_ARG_LOCAL = 1,
    VIM_CL_ARG_MEM = 2,
    VIM_CL_ARG_SAMPLER = 3,
    VIM_CL_ARG_NULL_MEM = 4,
};

struct VIMCLReq {
    uint32_t op;
    uint32_t flags;
    uint32_t payload_bytes;
    uint32_t reserved;
    uint64_t args[8];
};

struct VIMCLResp {
    int32_t status;
    uint32_t payload_bytes;
    uint64_t results[4];
};

struct VIMCLImageFormatWire {
    uint32_t channel_order;
    uint32_t channel_data_type;
};

struct VIMCLImageDescWire {
    uint32_t image_type;
    uint32_t reserved;
    uint64_t image_width;
    uint64_t image_height;
    uint64_t image_depth;
    uint64_t image_array_size;
    uint64_t image_row_pitch;
    uint64_t image_slice_pitch;
    uint32_t num_mip_levels;
    uint32_t num_samples;
    uint64_t buffer_id;
};

struct VIMCLBufferRectWire {
    uint64_t buffer_origin[3];
    uint64_t host_origin[3];
    uint64_t region[3];
    uint64_t buffer_row_pitch;
    uint64_t buffer_slice_pitch;
    uint64_t host_row_pitch;
    uint64_t host_slice_pitch;
};

struct VIMCLCopyBufferRectWire {
    uint64_t src_origin[3];
    uint64_t dst_origin[3];
    uint64_t region[3];
    uint64_t src_row_pitch;
    uint64_t src_slice_pitch;
    uint64_t dst_row_pitch;
    uint64_t dst_slice_pitch;
};

struct VIMCLImageTransferWire {
    uint64_t origin[3];
    uint64_t region[3];
    uint64_t row_pitch;
    uint64_t slice_pitch;
};

struct VIMCLImageCopyWire {
    uint64_t src_origin[3];
    uint64_t dst_origin[3];
    uint64_t region[3];
};

struct VIMCLNDRangeWire {
    uint32_t work_dim;
    uint32_t has_offset;
    uint32_t has_local;
    uint32_t num_wait_events;
    uint64_t global_offset[3];
    uint64_t global_size[3];
    uint64_t local_size[3];
};

#endif /* VIM_PASSTHROUGH_OPENCL_WIRE_H */
