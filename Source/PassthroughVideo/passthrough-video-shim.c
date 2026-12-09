/* Thin VideoToolbox.framework re-export shim for macOS 10.8-10.14.
 * Re-exports 100% of Apple's VideoToolboS via LC_REEXPORT_DYLIB and registers
 * VIMHardwareVideo.bundle's codecs on the first call that reads VideoToolbox's
 * codec registry.
 *
 * Registration must not run while a library is loading. Registering creates
 * VideoToolbox's codec registry, which enumerates Metal devices; IOSurface then
 * asks LaunchServices for the app's eGPU preference through the main bundle's
 * CFURL, whose property cache has a mutex. The run loop's App Nap check holds
 * that same mutex while LaunchServices lazily dlopens, so registering from an
 * image initializer (with dyld's loader lock held) can deadlock against it:
 * Mojave's Dock hung at login with no Dock and no wallpaper (issue #73).
 *
 * So instead of loading the plug-in from this shim's constructor, the shim
 * exports wrappers for every VideoToolbox entry point that reaches the decoder
 * or encoder registry (found by call-graph analysis of 10.14's VideoToolbox,
 * direct calls and address-taken callbacks). Each wrapper loads the plug-in,
 * lets it register once, then jumps to Apple's implementation with the
 * caller's arguments untouched. Registration therefore always finishes before
 * the first lookup, and runs on the caller's thread outside any dlopen.
 * VTRegister* is deliberately not wrapped: the plug-in calls those itself. */
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define VIM_VT_STOCK "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS"
#define VIM_VT_PLUGIN "/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents/MacOS/VIMHardwareVideo"

/* Fallbacks for an entry point this OS's VideoToolbox does not have, called
 * only by clients that weak-link a newer symbol and test it for NULL. */
static int VIMFallbackNoDecoder(void) { return -12906; } /* kVTCouldNotFindVideoDecoderErr */
static int VIMFallbackNoEncoder(void) { return -12908; } /* kVTCouldNotFindVideoEncoderErr */
static int VIMFallbackFalse(void) { return 0; }
static void *VIMFallbackNull(void) { return NULL; }
static void VIMFallbackVoid(void) {}

#define VIM_VT_WRAPPED(X) \
    X(0, VTDecompressionSessionCreate, VIMFallbackNoDecoder) \
    X(1, VTDecompressionSessionCreateWithOptions, VIMFallbackNoDecoder) \
    X(2, VTTileDecompressionSessionCreate, VIMFallbackNoDecoder) \
    X(3, VTSelectAndCreateVideoDecoderInstance, VIMFallbackNoDecoder) \
    X(4, VTIsHardwareDecodeSupported, VIMFallbackFalse) \
    X(5, VTCopyHEVCDecoderCapabilitiesDictionary, VIMFallbackNull) \
    X(6, VTRemoteDecompressionServer_ServiceEventHandler, VIMFallbackVoid) \
    X(7, VTCompressionSessionCreate, VIMFallbackNoEncoder) \
    X(8, VTTileCompressionSessionCreate, VIMFallbackNoEncoder) \
    X(9, VTSelectAndCreateVideoEncoderInstance, VIMFallbackNoEncoder) \
    X(10, VTCopyVideoEncoderList, VIMFallbackNoEncoder) \
    X(11, VTCopySupportedPropertyDictionaryForEncoder, VIMFallbackNoEncoder) \
    X(12, VTCopySupportedPropertyForVideoEncoderID, VIMFallbackNoEncoder) \
    X(13, VTPreprocessingSessionCreate, VIMFallbackNoEncoder) \
    X(14, VTDistributedCompressionGetSegmentRanges, VIMFallbackNoEncoder) \
    X(15, VTDistributedCompressionGetSegmentsToReencode, VIMFallbackNoEncoder) \
    X(16, VTDistributedPreprocessingGetOverlap, VIMFallbackNoEncoder) \
    X(17, VTRemoteCompressionServer_ServiceConnectionHandler, VIMFallbackVoid)
#define VIM_VT_WRAPPED_COUNT 18

#define VIM_NAME(i, name, fallback) #name,
#define VIM_FALLBACK(i, name, fallback) (void *)fallback,
static const char *const kVIMWrappedNames[VIM_VT_WRAPPED_COUNT] = { VIM_VT_WRAPPED(VIM_NAME) };
static void *const kVIMWrappedFallbacks[VIM_VT_WRAPPED_COUNT] = { VIM_VT_WRAPPED(VIM_FALLBACK) };
static void *gVIMReal[VIM_VT_WRAPPED_COUNT];
static pthread_once_t gVIMResolveOnce = PTHREAD_ONCE_INIT;
static pthread_once_t gVIMCodecsOnce = PTHREAD_ONCE_INIT;
static __thread int gVIMRegistering;

/* The plug-in checks for this to leave registration to the shim. */
__attribute__((visibility("default"))) const int VIMVideoToolboxShimRegistersCodecs = 1;

static void VIMResolveReal(void)
{
    void *stock = dlopen(VIM_VT_STOCK, RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
    if (!stock) stock = dlopen(VIM_VT_STOCK, RTLD_LAZY | RTLD_LOCAL);
    for (int i = 0; i < VIM_VT_WRAPPED_COUNT; i++)
        gVIMReal[i] = stock ? dlsym(stock, kVIMWrappedNames[i]) : NULL;
}

static void VIMLoadCodecs(void)
{
    const char *disable = getenv("VIM_PASSTHROUGH_VIDEO_DISABLE");
    if (disable && strcmp(disable, "1") == 0) return;
    const char *prog = getprogname();
    if (prog && (strcmp(prog, "WindowServer") == 0 || strcmp(prog, "loginwindow") == 0)) return;
    gVIMRegistering = 1;
    void *plugin = dlopen(VIM_VT_PLUGIN, RTLD_LAZY | RTLD_LOCAL);
    void (*registerCodecs)(void) = plugin ? (void (*)(void))dlsym(plugin, "VIMRegisterHardwareVideoCodecs") : NULL;
    if (registerCodecs) registerCodecs();
    gVIMRegistering = 0;
}

/* Called by every wrapper before it jumps to the returned implementation.
 * A wrapped call made while this thread is registering (from Metal or
 * VideoToolbox setup) skips the once, which it would otherwise wait on. */
__attribute__((used, visibility("hidden"))) void *VIMVideoToolboxShimPrepare(unsigned index)
{
    pthread_once(&gVIMResolveOnce, VIMResolveReal);
    if (!gVIMRegistering) pthread_once(&gVIMCodecsOnce, VIMLoadCodecs);
    void *real = index < VIM_VT_WRAPPED_COUNT ? gVIMReal[index] : NULL;
    return real ? real : kVIMWrappedFallbacks[index < VIM_VT_WRAPPED_COUNT ? index : 0];
}

/* Register-preserving trampolines: several wrapped functions are private with
 * no published prototype, so the wrappers save every argument register, ask
 * VIMVideoToolboxShimPrepare for the implementation, restore, and tail-jump. */
#if defined(__x86_64__)
#define VIM_TRAMPOLINE(i, name, fallback) \
    __asm__(".text\n.globl _" #name "\n.p2align 4\n_" #name ":\n" \
            "pushq %rbp\nmovq %rsp, %rbp\n" \
            "pushq %rdi\npushq %rsi\npushq %rdx\npushq %rcx\npushq %r8\npushq %r9\npushq %rax\n" \
            "subq $136, %rsp\n" \
            "movdqu %xmm0, 0(%rsp)\nmovdqu %xmm1, 16(%rsp)\nmovdqu %xmm2, 32(%rsp)\nmovdqu %xmm3, 48(%rsp)\n" \
            "movdqu %xmm4, 64(%rsp)\nmovdqu %xmm5, 80(%rsp)\nmovdqu %xmm6, 96(%rsp)\nmovdqu %xmm7, 112(%rsp)\n" \
            "movl $" #i ", %edi\ncall _VIMVideoToolboxShimPrepare\nmovq %rax, %r11\n" \
            "movdqu 0(%rsp), %xmm0\nmovdqu 16(%rsp), %xmm1\nmovdqu 32(%rsp), %xmm2\nmovdqu 48(%rsp), %xmm3\n" \
            "movdqu 64(%rsp), %xmm4\nmovdqu 80(%rsp), %xmm5\nmovdqu 96(%rsp), %xmm6\nmovdqu 112(%rsp), %xmm7\n" \
            "addq $136, %rsp\n" \
            "popq %rax\npopq %r9\npopq %r8\npopq %rcx\npopq %rdx\npopq %rsi\npopq %rdi\n" \
            "popq %rbp\njmpq *%r11\n");
#elif defined(__i386__)
/* cdecl: arguments stay on the caller's stack; keep the call 16-byte aligned. */
#define VIM_TRAMPOLINE(i, name, fallback) \
    __asm__(".text\n.globl _" #name "\n.p2align 4\n_" #name ":\n" \
            "pushl %ebp\nmovl %esp, %ebp\n" \
            "subl $4, %esp\npushl $" #i "\ncall _VIMVideoToolboxShimPrepare\n" \
            "movl %ebp, %esp\npopl %ebp\njmp *%eax\n");
#else
#error "VideoToolbox shim supports x86_64 and i386 only"
#endif
VIM_VT_WRAPPED(VIM_TRAMPOLINE)
