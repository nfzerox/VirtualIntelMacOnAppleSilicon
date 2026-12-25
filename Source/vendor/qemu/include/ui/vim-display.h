/* SPDX-License-Identifier: MIT */
#ifndef QEMU_VIM_DISPLAY_H
#define QEMU_VIM_DISPLAY_H
typedef void VIMDisplayVsyncHandler(void *opaque, int64_t vsync_ns,
                                    uint32_t interval_ns, uint32_t shortest_ns);
void vim_display_init(void);
#if defined(__APPLE__) && defined(CONFIG_PIXMAN)
void vim_display_set_vsync_handler(VIMDisplayVsyncHandler *handler, void *opaque);
void vim_display_request_vsync(bool wanted);
#else
static inline void vim_display_set_vsync_handler(VIMDisplayVsyncHandler *handler, void *opaque) {}
static inline void vim_display_request_vsync(bool wanted) {}
#endif
#endif
