#import <Foundation/Foundation.h>
#include <mach-o/arch.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <limits.h>
#include <stdlib.h>
#include "OSKext.h"
#include "OSKextPrivate.h"
#include "cross_link.h"
#include "macho_util.h"
#include "AppleLZSS.h"
#include <libkern/OSByteOrder.h>
#include <zlib.h>
#include "VIMLZVN.h"
unsigned VIMOfflineKernelRequests;
extern void VIMOSKextSetRepositories(CFArrayRef);

// Apple's kext_tools-460.70.2/kernelcache.h on-disk header. All fields
// are big-endian; platformName and rootPath are unused and remain zero.
typedef struct {
    uint32_t signature,compression,adler32,uncompressedSize,compressedSize,prelinkVersion,reserved[10];
    char platformName[64],rootPath[256];
} VIMPrelinkedHeader;
static NSData *CompressKernel(NSData *raw,BOOL relocations,BOOL useLZVN) {
    if(raw.length>UINT32_MAX||raw.length<sizeof(struct mach_header_64))return nil;
    NSMutableData *output=[NSMutableData dataWithLength:sizeof(VIMPrelinkedHeader)+raw.length];
    VIMPrelinkedHeader *header=output.mutableBytes;
    uint8_t *bytes=(uint8_t *)output.mutableBytes+sizeof(*header);
    size_t count=0;
    if(useLZVN) {
        void *scratch=malloc(lzvn_encode_scratch_size());if(!scratch)return nil;
        count=lzvn_encode_buffer(bytes,raw.length,raw.bytes,raw.length,scratch);free(scratch);
    } else {
        uint8_t *end=compress_lzss(bytes,(uint32_t)raw.length,(uint8_t *)raw.bytes,(uint32_t)raw.length);
        if(end)count=(size_t)(end-bytes);
    }
    if(!count)return nil;
    header->signature=OSSwapHostToBigInt32('comp');header->compression=OSSwapHostToBigInt32(useLZVN?'lzvn':'lzss');
    header->adler32=OSSwapHostToBigInt32((uint32_t)adler32(1,raw.bytes,(uInt)raw.length));
    header->uncompressedSize=OSSwapHostToBigInt32((uint32_t)raw.length);header->compressedSize=OSSwapHostToBigInt32((uint32_t)count);
    header->prelinkVersion=OSSwapHostToBigInt32(relocations?1:0);
    output.length=sizeof(*header)+count;return output;
}

static NSMutableData *ExtractX8664Kernel(NSData *raw) {
    if(raw.length<sizeof(struct mach_header_64))return nil;
    uint32_t magic=0;memcpy(&magic,raw.bytes,sizeof(magic));
    if(magic==FAT_CIGAM||magic==FAT_MAGIC) {
        if(raw.length<sizeof(struct fat_header))return nil;
        struct fat_header fh;memcpy(&fh,raw.bytes,sizeof(fh));
        uint32_t count=OSSwapBigToHostInt32(fh.nfat_arch);
        if(count>64||raw.length<sizeof(fh)+(size_t)count*sizeof(struct fat_arch))return nil;
        const struct fat_arch *arches=(const struct fat_arch *)((const uint8_t *)raw.bytes+sizeof(fh));
        for(uint32_t i=0;i<count;i++) {
            cpu_type_t ct=(cpu_type_t)OSSwapBigToHostInt32((uint32_t)arches[i].cputype);
            if(ct!=CPU_TYPE_X86_64)continue;
            uint32_t off=OSSwapBigToHostInt32(arches[i].offset),sz=OSSwapBigToHostInt32(arches[i].size);
            if(sz<sizeof(struct mach_header_64)||(uint64_t)off+sz>raw.length)return nil;
            return [NSMutableData dataWithBytes:(const uint8_t *)raw.bytes+off length:sz];
        }
        return nil;
    }
    return [raw mutableCopy];
}

// Lion's kextd does not load late kexts on this virtual hardware when they
// are missing from the prelinked kernel: DSMOS, ACPI_SMC_PlatformPlugin, AGPM
// and Ethernet never load, IOKit never quiesces and boot stops before
// WindowServer. Apple's kextcache (used through 2.2.1) prelinked them, so
// --include-loaded adds the Apple kexts loaded on this virtual hardware, taken
// from guest-built caches; identifiers a release lacks are ignored.
static NSSet<NSString *> *LoadedOnVirtualHardware(void) {
    return [NSSet setWithArray:@[
    @"com.apple.AGDCPluginDisplayMetrics",@"com.apple.AppleGPUWrangler",
    @"com.apple.AppleGraphicsDeviceControl",@"com.apple.Dont_Steal_Mac_OS_X",
    @"com.apple.driver.ACPI_SMC_PlatformPlugin",@"com.apple.driver.AGPM",@"com.apple.driver.Apple16X50ACPI",
    @"com.apple.driver.Apple16X50Serial",@"com.apple.driver.AppleFIVRDriver",
    @"com.apple.driver.AppleGraphicsControl",@"com.apple.driver.AppleGraphicsDevicePolicy",
    @"com.apple.driver.AppleHV",@"com.apple.driver.AppleHWAccess",@"com.apple.driver.AppleHWSensor",
    @"com.apple.driver.AppleIntel8254XEthernet",@"com.apple.driver.AppleIntelCPUPowerManagement",
    @"com.apple.driver.AppleIntelSlowAdaptiveClocking",
    @"com.apple.driver.AppleMCCSControl",@"com.apple.driver.AppleOSXWatchdog",
    @"com.apple.driver.AppleSMBusController",@"com.apple.driver.AppleSMBusPCI",@"com.apple.driver.AppleSMC",
    @"com.apple.driver.AppleSSE",@"com.apple.driver.AppleTyMCEDriver",
    @"com.apple.driver.AppleUpstreamUserClient",@"com.apple.driver.AudioAUUC",
    @"com.apple.driver.IOBluetoothHIDDriver",@"com.apple.driver.IOPlatformPluginFamily",
    @"com.apple.driver.IOPlatformPluginLegacy",@"com.apple.driver.IOUSBHIDDriver",
    @"com.apple.driver.mDNSOffloadUserClient",@"com.apple.driver.pmtelemetry",
    @"com.apple.driver.usb.IOUSBHostHIDDeviceSafeBoot",@"com.apple.filesystems.autofs",
    @"com.apple.filesystems.msdosfs",@"com.apple.iokit.IOAVBFamily",@"com.apple.iokit.IOAudioFamily",
    @"com.apple.iokit.IOBluetoothFamily",@"com.apple.iokit.IOBluetoothHostControllerTransport",
    @"com.apple.iokit.IOBluetoothHostControllerUSBTransport",@"com.apple.iokit.IOBluetoothSerialManager",
    @"com.apple.iokit.IOEthernetAVBController",@"com.apple.iokit.IOGraphicsFamily",
    @"com.apple.iokit.IOHIDEventDriverSafeBoot",@"com.apple.iokit.IOHIDUserClient",
    @"com.apple.iokit.IONDRVSupport",@"com.apple.iokit.IONetworkingFamily",@"com.apple.iokit.IOSerialFamily",
    @"com.apple.iokit.IOSurface",@"com.apple.iokit.IOTimeSyncFamily",@"com.apple.iokit.IOUserEthernet",
    @"com.apple.kec.Libm",@"com.apple.kext.OSvKernDSPLib",@"com.apple.kext.triggers",
    @"com.apple.plugin.IOgPTPPlugin",@"com.apple.vecLib.kext"]];
}

int main(int argc,const char **argv) { @autoreleasepool {
    if(argc<4){fprintf(stderr,"usage: host-prelink GUEST_ROOT KERNEL OUTPUT [--lzvn] [--no-local-extensions] [--include-loaded]\n");return 64;}
    BOOL useLZVN=NO,localExtensions=YES,includeLoaded=NO;
    for(int i=4;i<argc;i++) {
        if(!strcmp(argv[i],"--lzvn"))useLZVN=YES;
        else if(!strcmp(argv[i],"--no-local-extensions"))localExtensions=NO;
        else if(!strcmp(argv[i],"--include-loaded"))includeLoaded=YES;
        else {fprintf(stderr,"unknown option: %s\n",argv[i]);return 64;}
    }
    char resolvedRoot[PATH_MAX];
    if(!realpath(argv[1],resolvedRoot)){fprintf(stderr,"guest root: %s\n",strerror(errno));return 1;}
    NSURL *root=[NSURL fileURLWithPath:@(resolvedRoot) isDirectory:YES];
    if([root.path isEqual:@"/"]){fprintf(stderr,"refusing host root\n");return 64;}
    const NXArchInfo *architecture=NXGetArchInfoFromName("x86_64");
    OSKextSetUsesCaches(false);_OSKextSetStrictAuthentication(false);
    if(!OSKextSetArchitecture(architecture)||!setCrossLinkPageSize(4096))return 1;
    OSKextSetLogFilter(kOSKextLogWarningLevel|kOSKextLogVerboseFlagsMask,false);
    NSMutableArray *urls=[NSMutableArray new];
    NSArray<NSString *> *repos=localExtensions?@[@"System/Library/Extensions",@"Library/Extensions"]:@[@"System/Library/Extensions"];
    for(NSString *path in repos){
        NSURL *url=[root URLByAppendingPathComponent:path isDirectory:YES];
        if([NSFileManager.defaultManager fileExistsAtPath:url.path])[urls addObject:url];
    }
    VIMOSKextSetRepositories((__bridge CFArrayRef)urls);
    CFArrayRef all=OSKextCreateKextsFromURLs(kCFAllocatorDefault,(__bridge CFArrayRef)urls);
    if(!all){fprintf(stderr,"no guest kext repositories\n");return 1;}
    NSSet<NSString *> *loaded=includeLoaded?LoadedOnVirtualHardware():[NSSet set];
    NSMutableDictionary *newest=[NSMutableDictionary new];
    for(id object in (__bridge NSArray *)all){
        OSKextRef kext=(__bridge OSKextRef)object;
        if(!OSKextSupportsArchitecture(kext,architecture))continue;
        NSString *identifier=(__bridge NSString *)OSKextGetIdentifier(kext);
        if(!identifier.length)continue;
        if(!OSKextMatchesRequiredFlags(kext,kOSKextOSBundleRequiredRootFlag|kOSKextOSBundleRequiredConsoleFlag|
               kOSKextOSBundleRequiredLocalRootFlag)&&![loaded containsObject:identifier])continue;
        id existing=newest[identifier];
        if(!existing||OSKextGetVersion(kext)>OSKextGetVersion((__bridge OSKextRef)existing))newest[identifier]=object;
    }
    if(!newest.count){fprintf(stderr,"no guest boot kexts support x86_64\n");return 1;}
    NSError *failure=nil;NSData *rawKernel=[NSData dataWithContentsOfFile:@(argv[2]) options:0 error:&failure];
    if(!rawKernel){fprintf(stderr,"kernel: %s\n",failure.localizedDescription.UTF8String);return 1;}
    NSMutableData *kernel=ExtractX8664Kernel(rawKernel);
    struct mach_header_64 header;
    if(!kernel||kernel.length<sizeof(header)){fprintf(stderr,"the kernel is missing an x86_64 slice\n");return 1;}
    memcpy(&header,kernel.bytes,sizeof(header));
    if(header.magic!=MH_MAGIC_64||header.cputype!=CPU_TYPE_X86_64){fprintf(stderr,"the kernel must contain an x86_64 Mach-O image\n");return 1;}
    const void *start=kernel.bytes,*end=(const char *)start+kernel.length-1;
    uint32_t flags=kOSKextKernelcacheSkipAuthenticationFlag|kOSKextKernelcachePrintDiagnosticsFlag;
    if(macho_find_dysymtab(start,end,NULL)==macho_seek_result_found)flags|=kOSKextKernelcacheKASLRFlag;
    fprintf(stderr,"prelinking %lu guest boot kexts from %ld candidates\n",(unsigned long)newest.count,CFArrayGetCount(all));
    NSArray *identifiers=[newest.allKeys sortedArrayUsingSelector:@selector(compare:)];
    NSMutableArray *selected=[NSMutableArray new];for(NSString *identifier in identifiers)[selected addObject:newest[identifier]];
    CFDataRef result=OSKextCreatePrelinkedKernel((__bridge CFDataRef)kernel,(__bridge CFArrayRef)selected,(__bridge CFURLRef)root,flags,NULL);
    if(!result||VIMOfflineKernelRequests){fprintf(stderr,"native prelink failed\n");return 1;}
    NSData *compressed=CompressKernel((__bridge NSData *)result,(flags&kOSKextKernelcacheKASLRFlag)!=0,useLZVN);
    BOOL saved=compressed&&[compressed writeToFile:@(argv[3]) options:NSDataWritingWithoutOverwriting error:&failure];
    CFRelease(result);CFRelease(all);
    if(!saved){fprintf(stderr,"output: %s\n",failure.localizedDescription.UTF8String);return 1;}
    return 0;
}}
