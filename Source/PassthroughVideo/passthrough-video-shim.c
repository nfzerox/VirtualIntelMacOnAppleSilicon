/* Thin VideoToolbox.framework re-export shim for macOS 10.9-10.14.
 * Re-exports 100% of Apple's VideoToolboS via LC_REEXPORT_DYLIB and triggers
 * automatic registration of VIMHardwareVideo.bundle on framework load. */
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

__attribute__((constructor))
static void VIMVideoToolboxShimInit(void)
{
    const char *disable = getenv("VIM_PASSTHROUGH_VIDEO_DISABLE");
    if (disable && strcmp(disable, "1") == 0) return;
    const char *prog = getprogname();
    if (prog && (strcmp(prog, "WindowServer") == 0 || strcmp(prog, "loginwindow") == 0)) return;
    dlopen("/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents/MacOS/VIMHardwareVideo",
           RTLD_LAZY | RTLD_LOCAL);
}
