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
 * VTRegister* is deliberately not wrapped: the plug-in calls those itself.
 * One exception changes an argument: on 10.13, VTDecompressionSessionCreate
 * enables hardware decoding for HEVC when the caller leaves it unset (below). */
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/sysctl.h>

#define VIM_VT_STOCK "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS"
#define VIM_VT_PLUGIN "/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents/MacOS/VIMHardwareVideo"

/* Fallbacks for an entry point this OS's VideoToolbox does not have, called
 * only by clients that weak-link a newer symbol and test it for NULL. */
static int VIMFallbackNoDecoder(void) { return -12906; } /* kVTCouldNotFindVideoDecoderErr */
static int VIMFallbackNoEncoder(void) { return -12908; } /* kVTCouldNotFindVideoEncoderErr */
static int VIMFallbackFalse(void) { return 0; }
static void *VIMFallbackNull(void) { return NULL; }
static void VIMFallbackVoid(void) {}

/* Entry 0 has a C wrapper (below); the rest are register-preserving trampolines. */
#define VIM_VT_WRAPPED(X) \
    X(0, VTDecompressionSessionCreate, VIMFallbackNoDecoder) \
    VIM_VT_TRAMPOLINED(X)
#define VIM_VT_TRAMPOLINED(X) \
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
VIM_VT_TRAMPOLINED(VIM_TRAMPOLINE)

/* High Sierra decodes HEVC in hardware only when the caller's decoder
 * specification sets EnableHardwareAcceleratedVideoDecoder; otherwise it
 * selects its software HEVC decoder, which fails in this VM with
 * kVTInvalidSessionErr. AVFoundation sets the key for some 8-bit playback
 * but not for 10-bit streams, and direct VideoToolbox clients rarely set it.
 * So on 10.13 an HEVC session whose caller leaves both hardware keys unset
 * gets Enable (not Require: a software fallback is still allowed), as
 * Mojave and later behave by default. CoreFoundation and CoreMedia are
 * reached through dlsym so the shim keeps no link dependencies of its own. */
typedef int32_t VIMOSStatus;
typedef VIMOSStatus (*VIMDecompressionSessionCreateFn)(const void *, const void *, const void *,
                                                        const void *, const void *, void **);
static struct {
    const void *enableKey, *requireKey, *boolTrue, *keyCallbacks, *valueCallbacks;
    uint32_t (*subType)(const void *);
    const void *(*getValue)(const void *, const void *);
    void *(*create)(const void *, long, const void *, const void *);
    void *(*copy)(const void *, long, const void *);
    void (*setValue)(void *, const void *, const void *);
    void (*release)(const void *);
    int ready;
} gVIMHEVC;
static pthread_once_t gVIMHEVCOnce = PTHREAD_ONCE_INIT;

static void VIMHEVCResolve(void)
{
    char release[32] = "";
    size_t size = sizeof release;
    if (sysctlbyname("kern.osrelease", release, &size, NULL, 0) != 0 || atoi(release) != 17) return;
    void *vt = dlopen(VIM_VT_STOCK, RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
    const void *const *enableKey = vt ? dlsym(vt, "kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder") : NULL;
    const void *const *requireKey = vt ? dlsym(vt, "kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder") : NULL;
    const void *const *boolTrue = dlsym(RTLD_DEFAULT, "kCFBooleanTrue");
    gVIMHEVC.keyCallbacks = dlsym(RTLD_DEFAULT, "kCFTypeDictionaryKeyCallBacks");
    gVIMHEVC.valueCallbacks = dlsym(RTLD_DEFAULT, "kCFTypeDictionaryValueCallBacks");
    gVIMHEVC.subType = (uint32_t (*)(const void *))dlsym(RTLD_DEFAULT, "CMFormatDescriptionGetMediaSubType");
    gVIMHEVC.getValue = (const void *(*)(const void *, const void *))dlsym(RTLD_DEFAULT, "CFDictionaryGetValue");
    gVIMHEVC.create = (void *(*)(const void *, long, const void *, const void *))dlsym(RTLD_DEFAULT, "CFDictionaryCreateMutable");
    gVIMHEVC.copy = (void *(*)(const void *, long, const void *))dlsym(RTLD_DEFAULT, "CFDictionaryCreateMutableCopy");
    gVIMHEVC.setValue = (void (*)(void *, const void *, const void *))dlsym(RTLD_DEFAULT, "CFDictionarySetValue");
    gVIMHEVC.release = (void (*)(const void *))dlsym(RTLD_DEFAULT, "CFRelease");
    if (!enableKey || !requireKey || !boolTrue || !gVIMHEVC.keyCallbacks || !gVIMHEVC.valueCallbacks ||
        !gVIMHEVC.subType || !gVIMHEVC.getValue || !gVIMHEVC.create || !gVIMHEVC.copy ||
        !gVIMHEVC.setValue || !gVIMHEVC.release) return;
    gVIMHEVC.enableKey = *enableKey;
    gVIMHEVC.requireKey = *requireKey;
    gVIMHEVC.boolTrue = *boolTrue;
    gVIMHEVC.ready = 1;
}

__attribute__((visibility("default")))
VIMOSStatus VTDecompressionSessionCreate(const void *allocator, const void *format, const void *specification,
                                         const void *attributes, const void *callback, void **session)
{
    VIMDecompressionSessionCreateFn real = (VIMDecompressionSessionCreateFn)VIMVideoToolboxShimPrepare(0);
    void *amended = NULL;
    pthread_once(&gVIMHEVCOnce, VIMHEVCResolve);
    if (gVIMHEVC.ready && format) {
        uint32_t codec = gVIMHEVC.subType(format);
        if ((codec == 0x68766331u /* hvc1 */ || codec == 0x68657631u /* hev1 */) &&
            !(specification && (gVIMHEVC.getValue(specification, gVIMHEVC.enableKey) ||
                                gVIMHEVC.getValue(specification, gVIMHEVC.requireKey)))) {
            amended = specification ? gVIMHEVC.copy(NULL, 0, specification)
                                    : gVIMHEVC.create(NULL, 0, gVIMHEVC.keyCallbacks, gVIMHEVC.valueCallbacks);
            if (amended) gVIMHEVC.setValue(amended, gVIMHEVC.enableKey, gVIMHEVC.boolTrue);
        }
    }
    VIMOSStatus status = real(allocator, format, amended ? amended : specification, attributes, callback, session);
    if (amended) gVIMHEVC.release(amended);
    return status;
}
