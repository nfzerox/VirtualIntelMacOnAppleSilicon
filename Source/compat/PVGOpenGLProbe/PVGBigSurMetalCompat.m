#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <dlfcn.h>
#import <limits.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <stdlib.h>
#import <string.h>
#import <sys/sysctl.h>
#include "PVGBigSurTextureUsage.h"
#include "PVGTiledBackingCompat.h"

static IMP originalCompilerInit;
static id nativeCompilerPath(id self,SEL selector,id data,const void *cacheUUID,
                             NSString *path,id device,NSUInteger flags) {
    // setupCompiler derives this path from its own relocated NSBundle.
    // The unmodified compiler dylib is cache-resident at its original system
    // path, not a loose file to copy out of the plugin's Resources folder.
    if([NSStringFromClass([device class]) isEqualToString:@"AppleParavirtDevice"]&&
       [path isEqualToString:@"/Library/GPUBundles/AppleParavirtGPUMetal.bundle/Contents/Resources/libAppleParavirtCompilerPlugin.dylib"])
        path=@"/System/Library/Extensions/AppleParavirtGPUMetal.bundle/Contents/Resources/libAppleParavirtCompilerPlugin.dylib";
    return ((id(*)(id,SEL,id,const void *,id,id,NSUInteger))originalCompilerInit)
        (self,selector,data,cacheUUID,path,device,flags);
}

// The paravirtual device inherits Metal's targetDeviceArchitecture, which is
// nil. Tahoe's RenderBox (icons, Liquid Glass) opens precompiled binary
// archives, and Metal aborts the process when the device names no
// architecture to pick a slice by. Real x86 GPUs name theirs and simply
// match no Apple-GPU slice, so RenderBox compiles its AIR library instead.
// Name a GPU type no archive slice uses, for the same miss. ABI64 | 0xff.
static id pvgTargetArchitecture(id self,SEL selector) {
    (void)self;(void)selector;
    static id architecture;static dispatch_once_t once;
    dispatch_once(&once,^{
        Class cls=objc_getClass("MTLTargetDeviceArchitecture");
        id value=[cls new];
        if([value respondsToSelector:@selector(setCpuType:)]&&[value respondsToSelector:@selector(setSubType:)]) {
            ((void(*)(id,SEL,uint32_t))objc_msgSend)(value,@selector(setCpuType:),0x010000ffu);
            ((void(*)(id,SEL,uint32_t))objc_msgSend)(value,@selector(setSubType:),0);
            architecture=value;
        }
    });
    return architecture;
}
static void pvgInstallTargetArchitecture(Class device) {
    SEL selector=sel_registerName("targetDeviceArchitecture");
    Method inherited=class_getInstanceMethod(device,selector);
    // Only where the device has no answer of its own.
    if(inherited&&objc_getClass("MTLTargetDeviceArchitecture"))
        class_addMethod(device,selector,(IMP)pvgTargetArchitecture,method_getTypeEncoding(inherited));
}

// Register Virtual Intel Mac's host-backed VideoToolbox hardware codecs inside
// any macOS 11+ process that has VideoToolbox loaded (VTDecoderXPCService,
// VTEncoderXPCService, WallpaperVideoExtension, Safari WebContent, QuickTime, etc.).
// On macOS 11+, CoreMedia's FigRegistry rejects non-Apple-signed bundles in
// /Library/Video/Plug-Ins, so loading the sibling dylib from /Library/GPUBundles
// (already allowed by system.sb (system-graphics) in every sandbox) activates
// hardware decoding/encoding without SIP or system-volume edits.
//
// VTRegisterVideoDecoderWithInfo only creates the empty FigRegistry and inserts
// our codec descriptors (without populating built-in codecs or querying Metal),
// so registering synchronously inside +[AppleParavirtDevice load] is deadlock-free
// and guarantees both client processes (WallpaperVideoExtension, Safari, QuickTime)
// and VTDecoderXPCService/VTEncoderXPCService have our codecs registered before
// the very first VTDecompressionSessionCreate.
static void pvgLoadHardwareVideoPluginNow(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Dl_info info;
        if (dladdr((const void *)&pvgLoadHardwareVideoPluginNow, &info) && info.dli_fname) {
            char sibling[PATH_MAX];
            strlcpy(sibling, info.dli_fname, sizeof(sibling));
            char *slash = strrchr(sibling, '/');
            if (slash) {
                strlcpy(slash + 1, "VIMHardwareVideo.dylib",
                        sizeof(sibling) - (size_t)(slash + 1 - sibling));
                if (dlopen(sibling, RTLD_LAZY | RTLD_LOCAL)) return;
            }
        }
        (void)dlopen("/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents/MacOS/VIMHardwareVideo",
                     RTLD_LAZY | RTLD_LOCAL);
    });
}

static BOOL pvgShouldRegisterHardwareVideo(void) {
    const char *disable = getenv("VIM_PASSTHROUGH_VIDEO_DISABLE");
    if (disable && strcmp(disable, "1") == 0) return NO;
    const char *prog = getprogname();
    if (prog && (strcmp(prog, "WindowServer") == 0 || strcmp(prog, "loginwindow") == 0)) {
        return NO;
    }
    return dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo") != NULL;
}

static void pvgScheduleHardwareVideoRegistration(Class device) {
    (void)device;
    if (!pvgShouldRegisterHardwareVideo()) return;
    // Register synchronously so both client processes (WallpaperVideoExtension,
    // Safari WebContent, QuickTime) and out-of-process codec servers
    // (VTDecoderXPCService, VTEncoderXPCService) advertise our deterministic
    // hardware codec IDs before the very first VTDecompressionSessionCreate.
    pvgLoadHardwareVideoPluginNow();
}

static BOOL pvgIsBigSurOrNewer(void) {
    // Use kern.osrelease (Darwin 20 == macOS 11 Big Sur) instead of
    // NSProcessInfo.operatingSystemVersion, which returns 10.16 under
    // SYSTEM_VERSION_COMPAT for any x86_64 binary linked against SDK <= 10.15.
    char rel[64];
    size_t len = sizeof(rel);
    if (sysctlbyname("kern.osrelease", rel, &len, NULL, 0) == 0) {
        return atoi(rel) >= 20;
    }
    return NSProcessInfo.processInfo.operatingSystemVersion.majorVersion >= 11;
}

// WebKit runs WebGL through ANGLE's Metal backend only on devices in GPU
// family Mac2; otherwise macOS 12-13 fall back to OpenGL inside the
// sandboxed WebContent process. There Apple's Metal-backed OpenGL renderer
// gets no IOSurface notifier and crashes the page in a loop (YouTube). The
// paravirtual device reports only Mac1 although the host GPU behind it is an
// Apple GPU. Answer Mac2 to WebKit's web and GPU processes, so WebGL takes the same
// Metal path as on real Macs; every other process sees the device unchanged.
static IMP originalSupportsFamily;
static BOOL pvgWebContentSupportsFamily(id self,SEL selector,NSInteger family) {
    if(family==MTLGPUFamilyMac2)return YES;
    return ((BOOL(*)(id,SEL,NSInteger))originalSupportsFamily)(self,selector,family);
}
static void pvgInstallWebContentMetalFamily(Class device) {
    const char *prog=getprogname();
    // Sonoma and later run WebGL in the GPU process, which loads this plugin
    // from /System/Library/Extensions once vim-gpu-overlay.sh has mounted it.
    if(!prog||(strncmp(prog,"com.apple.WebKit.WebContent",27)&&strncmp(prog,"com.apple.WebKit.GPU",20)))return;
    SEL selector=@selector(supportsFamily:);
    Method method=class_getInstanceMethod(device,selector);
    if(!method)return;
    originalSupportsFamily=method_getImplementation(method);
    class_replaceMethod(device,selector,(IMP)pvgWebContentSupportsFamily,method_getTypeEncoding(method));
}

static void pvgIgnoreEncoderClearHint(id self,SEL selector) {
    (void)self;(void)selector;
}

static void pvgInstallBigSurEncoderClearHints(void) {
    // Big Sur WebGL can still use AppleMetalOpenGLRenderer. It sends these
    // optional hints before encoding the actual depth or stencil clear.
    if(NSProcessInfo.processInfo.operatingSystemVersion.majorVersion!=11)return;
    const char *prog=getprogname();
    if(!prog||strcmp(prog,"com.apple.WebKit.WebContent"))return;
    Class encoder=objc_getClass("MTLSerializerRenderCommandEncoder");
    if(!encoder)return;
    SEL depth=sel_registerName("setDepthCleared");
    SEL stencil=sel_registerName("setStencilCleared");
    if(!class_getInstanceMethod(encoder,depth))
        class_addMethod(encoder,depth,(IMP)pvgIgnoreEncoderClearHint,"v@:");
    if(!class_getInstanceMethod(encoder,stencil))
        class_addMethod(encoder,stencil,(IMP)pvgIgnoreEncoderClearHint,"v@:");
}

// Loaded by the native guest's copied Metal plugin in /Library/GPUBundles.
// A category +load runs after the plugin's classes are registered; a dylib
// constructor would run too early. No global injection or system-volume edits.
@interface AppleParavirtDevice : NSObject
@end
@implementation AppleParavirtDevice (VIMBigSurTextureMetadata)
+ (void)load {
    if(!pvgIsBigSurOrNewer())return;
    pvgInstallBigSurTextureUsage();
    pvgInstallTargetArchitecture(self);
    pvgInstallWebContentMetalFamily(self);
    pvgInstallBigSurEncoderClearHints();
    pvgEnableSkyLightClientStorage();
    pvgScheduleHardwareVideoRegistration(self);
    Class compiler=objc_getClass("MTLCompiler");
    SEL selector=sel_registerName("initWithTargetData:cacheUUID:pluginPath:device:compilerFlags:");
    Method method=class_getInstanceMethod(compiler,selector);
    if(method&&method_getNumberOfArguments(method)==7) {
        originalCompilerInit=method_getImplementation(method);
        class_replaceMethod(compiler,selector,(IMP)nativeCompilerPath,method_getTypeEncoding(method));
    }
}
@end
