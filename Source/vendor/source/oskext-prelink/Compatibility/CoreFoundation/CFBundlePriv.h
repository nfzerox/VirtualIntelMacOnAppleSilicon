#pragma once
#include <CoreFoundation/CFBundle.h>
static inline CFURLRef VIMCopyExecutableURLInDirectory(CFURLRef directory) {
    CFBundleRef bundle=CFBundleCreate(kCFAllocatorDefault,directory);
    CFURLRef result=bundle?CFBundleCopyExecutableURL(bundle):NULL;
    if(bundle)CFRelease(bundle);return result;
}
static inline CFURLRef VIMCopyInfoPlistURL(CFBundleRef bundle) {
    CFURLRef directory=CFBundleCopyBundleURL(bundle);
    if(!directory)return NULL;
    CFURLRef result=CFURLCreateCopyAppendingPathComponent(kCFAllocatorDefault,directory,CFSTR("Contents/Info.plist"),false);
    if(result&&!CFURLResourceIsReachable(result,NULL)){
        CFRelease(result);result=CFURLCreateCopyAppendingPathComponent(kCFAllocatorDefault,directory,CFSTR("Info.plist"),false);
    }
    CFRelease(directory);return result;
}
#define _CFBundleCopyExecutableURLInDirectory VIMCopyExecutableURLInDirectory
#define _CFBundleCopyInfoPlistURL VIMCopyInfoPlistURL
#define _kCFBundlePackageTypeKey CFSTR("CFBundlePackageType")
