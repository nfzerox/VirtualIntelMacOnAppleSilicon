#import "VIMLocalization.h"
#import "VIMGuestFamilies.h"
#import "VIMMachine.h"
#import "VIMToolPropertyList.h"
#import "VIMImageSlots.h"
#import "VIMNetworkDefaults.h"
#import "VIMLibraryLocation.h"
#import "VIMFirmwareBoot.h"
#import "VIMGuestTransactionEvidence.h"
#import "VIMInstallerAssembly.h"
#import "VIMAutomaticSetup.h"
#import "VIMOSNaming.h"
#import "VIMHostAudio.h"
#import "VIMFeatureFlags.h"
#import "VIMPackagePublication.h"
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <errno.h>

static BOOL EFIDisk(NSURL *URL) {
    int fd=open(URL.fileSystemRepresentation,O_RDONLY|O_NOFOLLOW);
    if(fd<0)return NO;
    char signature[8];ssize_t count=pread(fd,signature,sizeof(signature),512);close(fd);
    return count==sizeof(signature)&&memcmp(signature,"EFI PART",8)==0;
}

static BOOL Fail(NSError **error, NSString *message) {
    if (error) *error = [NSError errorWithDomain:@"VirtualIntelMac.Machine" code:1
        userInfo:@{NSLocalizedDescriptionKey:message}];
    return NO;
}
static BOOL Save(NSDictionary *value, NSURL *URL, NSError **error) {
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:value
        format:NSPropertyListXMLFormat_v1_0 options:0 error:error];
    return data && [data writeToURL:URL options:NSDataWritingAtomic error:error];
}
static BOOL PublishPreparedPackage(NSURL *stage, NSURL *destination, NSError **error) {
    if(!VIMPublishPreparedPackage(stage.fileSystemRepresentation,destination.fileSystemRepresentation))return YES;
    int failure=errno;
    if(failure==EEXIST||failure==ENOTEMPTY)
        return Fail(error,VIMLocalized(@"vimmachine.another-item-already-uses-this-mac-s-name-try", @"Another item already uses this Mac’s name. Try again with a different name."));
    if(error)*error=[NSError errorWithDomain:NSPOSIXErrorDomain code:failure userInfo:@{
        NSLocalizedDescriptionKey:VIMLocalized(@"vimmachine.the-prepared-mac-could-not-be-saved-in-the", @"The prepared Mac could not be saved in the library."),NSURLErrorKey:destination}];
    return NO;
}
static BOOL OpenGLResearchEnabled(void) {
    NSArray *arguments=NSProcessInfo.processInfo.arguments;
    NSUInteger index=[arguments indexOfObject:@"--opengl-guest-research"];
    return index!=NSNotFound&&index+1<arguments.count&&[arguments[index+1] isEqual:@"1"];
}
static BOOL Supported(NSString *guest) {
    return [VIMSupportedGuests() containsObject:guest?:@""];
}
static BOOL NameValid(NSString *name) {
    return [name isKindOfClass:NSString.class] && name.length && name.length <= 128 && [name stringByTrimmingCharactersInSet:
        NSCharacterSet.whitespaceAndNewlineCharacterSet].length;
}
static BOOL RegularDirectory(NSURL *url) {
    struct stat info;
    return !lstat(url.fileSystemRepresentation,&info)&&S_ISDIR(info.st_mode);
}
static BOOL StandaloneHostDisk(NSURL *url, uint64_t bytes) {
    // The worker already ran qemu-img check. Inspect the published header
    // too so a staged result cannot acquire an external backing or data file.
    unsigned char header[80];struct stat info;
    int fd=open(url.fileSystemRepresentation,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return NO;
    BOOL valid=!fstat(fd,&info)&&S_ISREG(info.st_mode)&&pread(fd,header,sizeof(header),0)==sizeof(header);
    close(fd);
    if(!valid||memcmp(header,"QFI\xfb",4)||header[4]||header[5]||header[6]||(header[7]!=2&&header[7]!=3))return NO;
    for(unsigned i=8;i<20;i++)if(header[i])return NO; // backing offset and length
    uint64_t capacity,features;memcpy(&capacity,header+24,8);memcpy(&features,header+72,8);
    return bytes&&CFSwapInt64BigToHost(capacity)==bytes&&
        (header[7]==2||!(CFSwapInt64BigToHost(features)&(1ULL<<2)));
}
static NSURL *NewPackageURL(NSURL *library, NSString *name) {
    NSArray *parts=[name componentsSeparatedByCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/:\n\r"]];
    NSString *base=[[parts componentsJoinedByString:@"-"] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if(!base.length||[base hasPrefix:@"."])base=[@"Mac " stringByAppendingString:base];
    for(NSUInteger i=1;;i++) {
        NSString *candidate=i==1?base:[NSString stringWithFormat:@"%@ %lu",base,(unsigned long)i];
        NSURL *url=[library URLByAppendingPathComponent:[candidate stringByAppendingString:@".vintelmac"]];
        if(![NSFileManager.defaultManager fileExistsAtPath:url.path])return url;
    }
}
static BOOL SettingsValid(NSDictionary *c) {
    if(c[@"CPUBackend"]&&![@[@"hybrid",@"tcg"] containsObject:c[@"CPUBackend"]])return NO;
    if(c[@"MouseRegionAccommodation"]&&![@[@"automatic",@"on",@"off"] containsObject:c[@"MouseRegionAccommodation"]])return NO;
    if(c[@"InputReleaseShortcut"]&&![@[@"command-option",@"control-option"] containsObject:c[@"InputReleaseShortcut"]])return NO;
    if(c[@"NetworkMode"]&&![@[@"shared",@"host",@"bridged"] containsObject:c[@"NetworkMode"]])return NO;
    if(c[@"BridgeInterface"]&&(![c[@"BridgeInterface"] isKindOfClass:NSString.class]||[c[@"BridgeInterface"] length]>64))return NO;
    for(NSString *key in @[@"CPUCount",@"MemoryMiB",@"SSHPort",@"FileSharingPort"])
        if(c[key] && (![c[key] isKindOfClass:NSNumber.class] || [c[key] doubleValue] != [c[key] integerValue]))return NO;
    NSInteger cpu=[c[@"CPUCount"] integerValue], memory=[c[@"MemoryMiB"] integerValue];
    if(cpu<1||cpu>64||memory<1024||memory>1048576)return NO;
    for(NSString *key in @[@"SSHEnabled",@"FileSharingEnabled",@"AudioEnabled",@"RetinaEnabled",@"NetworkConnected",@"ClipboardEnabled",@"PassthroughOpenGLEnabled",@"TLSFixEnabled"])
        if(c[key] && (![c[key] isKindOfClass:NSNumber.class] || ([c[key] doubleValue]!=0 && [c[key] doubleValue]!=1)))return NO;
    for(NSString *key in @[@"SSHPort",@"FileSharingPort"])
        if(c[key] && ([c[key] integerValue]<1024||[c[key] integerValue]>65535))return NO;
    if([c[@"SSHEnabled"] boolValue] && !c[@"SSHPort"])return NO;
    if([c[@"FileSharingEnabled"] boolValue] && !c[@"FileSharingPort"])return NO;
    if([c[@"SSHEnabled"] boolValue] && [c[@"FileSharingEnabled"] boolValue] &&
        [c[@"SSHPort"] isEqual:c[@"FileSharingPort"]])return NO;
    if(c[@"Description"]&&(![c[@"Description"] isKindOfClass:NSString.class]||[c[@"Description"] length]>4096))return NO;
    if(c[@"CustomBootArguments"]) {
        if(![c[@"CustomBootArguments"] isKindOfClass:NSString.class]||[c[@"CustomBootArguments"] length]>512)return NO;
        NSString *bootArgs=c[@"CustomBootArguments"];
        for(NSUInteger i=0;i<bootArgs.length;i++) {
            unichar ch=[bootArgs characterAtIndex:i];
            if(ch<0x20||ch>0x7e)return NO;
        }
    }
    if(c[@"OpticalMedia"]&&(![c[@"OpticalMedia"] isKindOfClass:NSString.class]||([c[@"OpticalMedia"] length]&&![c[@"OpticalMedia"] isAbsolutePath])))return NO;
    if(c[@"AdditionalMedia"]) {
        if(![c[@"AdditionalMedia"] isKindOfClass:NSArray.class]||[c[@"AdditionalMedia"] count]>=VIMImageSlotCount)return NO;
        for(id path in c[@"AdditionalMedia"])
            if(![path isKindOfClass:NSString.class]||([path length]&&![path isAbsolutePath]))return NO;
    }
    if(c[@"MACAddress"]&&(![c[@"MACAddress"] isKindOfClass:NSString.class]||([c[@"MACAddress"] length]&&!VIMNetworkMACAddressIsValid(c[@"MACAddress"]))))return NO;
    if(c[@"DisplayMode"]&&![@[@"retina",@"scaled",@"space"] containsObject:c[@"DisplayMode"]])return NO;
    if(c[@"DisplayScalingFilter"]&&![@[@"linear",@"nearest"] containsObject:c[@"DisplayScalingFilter"]])return NO;
    if(c[@"DisplayColorSpace"]&&![@[@"auto",@"p3",@"hdr",@"srgb"] containsObject:c[@"DisplayColorSpace"]])return NO;
    if(c[@"DisplayRefreshRate"]&&![[VIMDisplayAllRefreshRates() arrayByAddingObjectsFromArray:@[@"adaptive",@"unlimited"]] containsObject:c[@"DisplayRefreshRate"]])return NO;
    if(c[@"DisplayAutoResize"]&&(![c[@"DisplayAutoResize"] isKindOfClass:NSNumber.class]||([c[@"DisplayAutoResize"] doubleValue]!=0&&[c[@"DisplayAutoResize"] doubleValue]!=1)))return NO;
    if(c[@"TrackpadGesturesEnabled"]&&(![c[@"TrackpadGesturesEnabled"] isKindOfClass:NSNumber.class]||([c[@"TrackpadGesturesEnabled"] doubleValue]!=0&&[c[@"TrackpadGesturesEnabled"] doubleValue]!=1)))return NO;
    if(c[@"DisplayCount"]&&(![c[@"DisplayCount"] isKindOfClass:NSNumber.class]||[c[@"DisplayCount"] integerValue]<1||[c[@"DisplayCount"] integerValue]>2))return NO;
    if(c[@"SharedFolders"]) {
        if(![c[@"SharedFolders"] isKindOfClass:NSArray.class]||[c[@"SharedFolders"] count]>32)return NO;
        for(id item in c[@"SharedFolders"]) {
            if(![item isKindOfClass:NSDictionary.class])return NO;
            if(![item[@"Name"] isKindOfClass:NSString.class]||![item[@"Name"] length]||[item[@"Name"] length]>128)return NO;
            if(![item[@"Path"] isKindOfClass:NSString.class]||![item[@"Path"] isAbsolutePath])return NO;
        }
    }
    for(NSString *key in @[@"AudioOutputDevice",@"AudioInputDevice",@"CameraDevice"])
        if(c[key]&&(![c[key] isKindOfClass:NSString.class]||[c[key] length]>1024))return NO;
    if(c[@"CameraChimesEnabled"]&&![c[@"CameraChimesEnabled"] isKindOfClass:NSNumber.class])return NO;
    if(c[@"CameraMode"]&&![@[@"off",@"constant",@"autosense",@"testpattern"] containsObject:c[@"CameraMode"]])return NO;
    return YES;
}
static NSSet *BaseEditableSettingKeys(void) {
    static NSSet *keys;static dispatch_once_t once;dispatch_once(&once,^{keys=[NSSet setWithArray:@[@"CPUCount",@"MemoryMiB",@"SSHEnabled",@"SSHPort",@"FileSharingEnabled",@"FileSharingPort",@"AudioEnabled",@"Description",@"RetinaEnabled",@"OpticalMedia",@"NetworkConnected",@"MACAddress",@"DisplayMode",@"AudioOutputDevice",@"AudioInputDevice",@"CameraDevice",@"CameraMode",@"CameraChimesEnabled",@"ClipboardEnabled"]];});return keys;
}
static NSSet *EditableSettingKeys(void) {
    NSMutableSet *keys=[BaseEditableSettingKeys() mutableCopy];[keys addObjectsFromArray:@[@"NetworkMode",@"BridgeInterface",@"DisplayScalingFilter",@"DisplayColorSpace",@"DisplayRefreshRate",@"DisplayAutoResize",@"DisplayCount",@"TrackpadGesturesEnabled",@"SharedFolders",@"AdditionalMedia",@"PassthroughOpenGLEnabled",@"TLSFixEnabled",@"CPUBackend",@"MouseRegionAccommodation",@"InputReleaseShortcut",@"CustomBootArguments"]];return keys;
}
static int ConfigurationLock(NSURL *package,NSError **error) {
    NSURL *lock=[package URLByAppendingPathComponent:@"State/Configuration.lock"];
    int fd=open(lock.fileSystemRepresentation,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);struct stat info;
    if(fd<0||fstat(fd,&info)||!S_ISREG(info.st_mode)||info.st_nlink!=1||flock(fd,LOCK_EX|LOCK_NB)) {
        if(fd>=0)close(fd);Fail(error,VIMLocalized(@"ui.this-mac-s-settings-are-being-saved-please-try-again", @"This Mac’s settings are being saved. Please try again."));return -1;
    }return fd;
}
static void RelocatedPackage(NSURL *old,NSURL *new,NSString *identifier) {
    NSUserDefaults *defaults=NSUserDefaults.standardUserDefaults;
    for(NSString *key in defaults.dictionaryRepresentation.allKeys) {
        if([key hasPrefix:@"VIMLibraryOrder-"]||[key isEqual:@"VIMRegisteredPackages"]) {
            NSArray *paths=[defaults arrayForKey:key];if(![paths containsObject:old.path])continue;
            NSMutableArray *updated=[paths mutableCopy];for(NSUInteger i=0;i<updated.count;i++)if([updated[i] isEqual:old.path])updated[i]=new.path;
            [defaults setObject:updated forKey:key];
        } else if([key hasPrefix:@"VIMLibraryKnown-"]) {
            NSMutableDictionary *known=[[defaults dictionaryForKey:key] mutableCopy];if(!known[old.path])continue;
            known[new.path]=known[old.path];[known removeObjectForKey:old.path];[defaults setObject:known forKey:key];
        }
    }
    NSMutableDictionary *job=[[defaults dictionaryForKey:@"VIMCreationJob"] mutableCopy];
    if([job[@"Machine"] isEqual:old.path]){job[@"Machine"]=new.path;[defaults setObject:job forKey:@"VIMCreationJob"];}
    NSString *oldKey=[@"VIMGuestUsername-" stringByAppendingString:old.path],*newKey=[@"VIMGuestUsername-" stringByAppendingString:new.path];
    if([defaults objectForKey:oldKey]){[defaults setObject:[defaults objectForKey:oldKey] forKey:newKey];[defaults removeObjectForKey:oldKey];}
    dispatch_async(dispatch_get_main_queue(),^{[NSNotificationCenter.defaultCenter postNotificationName:@"VIMMachineRelocated" object:nil userInfo:@{@"OldURL":old,@"URL":new,@"Identifier":identifier}];});
}
static BOOL Run(NSURL *executable, NSArray *arguments, NSURL *log, NSError **error) {
    NSFileManager *fm = NSFileManager.defaultManager;
    if (![fm createFileAtPath:log.path contents:nil attributes:nil]) return Fail(error, VIMLocalized(@"ui.cannot-create-import-log", @"Cannot create import log."));
    NSFileHandle *output = [NSFileHandle fileHandleForWritingToURL:log error:error];
    if (!output) return NO;
    NSTask *task = [NSTask new]; task.executableURL = executable; task.arguments = arguments;
    task.standardOutput = output; task.standardError = output;
    BOOL launched = [task launchAndReturnError:error];
    if (launched) [task waitUntilExit];
    [output closeFile];
    if (!launched) return NO;
    return task.terminationStatus == 0 || Fail(error, [NSString stringWithFormat:
        VIMLocalized(@"ui.the-disk-tool-could-not-complete-the-operation-see-source-disks-were", @"The disk tool could not complete the operation. See %@. Source disks were not modified."), log.path]);
}
// Only called inside a freshly created, unpublished package. Never format an
// existing guest disk. Sparse staging keeps large logical disks cheap on exFAT.
static BOOL CreateFormattedDisk(NSURL *stage, NSURL *qemuImage, NSUInteger diskGiB, BOOL recordTarget, BOOL apfs, NSError **error) {
    NSFileManager *fm=NSFileManager.defaultManager;
    NSURL *seed=[stage URLByAppendingPathComponent:@"Disks/Formatting.sparsebundle"];
    NSURL *disk=[stage URLByAppendingPathComponent:@"Disks/System.qcow2"];
    NSURL *hdiutil=[NSURL fileURLWithPath:@"/usr/bin/hdiutil"];
    NSURL *(^log)(NSString *)=^NSURL *(NSString *name){return [stage URLByAppendingPathComponent:[@"Logs/" stringByAppendingString:name]];};
    if(!Run(hdiutil,@[@"create",@"-size",[NSString stringWithFormat:@"%lug",diskGiB],
        @"-type",@"SPARSEBUNDLE",@"-layout",@"GPTSPUD",@"-fs",apfs?@"APFS":@"Journaled HFS+",
        @"-volname",@"Macintosh HD",seed.path],log(@"FormatDisk.log"),error))return NO;
    NSURL *attachLog=log(@"AttachFormattingDisk.log");
    if(!Run(hdiutil,@[@"attach",@"-nomount",@"-readonly",@"-plist",seed.path],attachLog,error))return NO;
    // The merged log can also hold host deprecation warnings or tweak output.
    NSDictionary *attached=VIMToolDictionary(attachLog);
    NSString *device=nil;
    for(NSDictionary *entity in attached[@"system-entities"])
        if([entity[@"content-hint"] isEqual:@"GUID_partition_scheme"])device=entity[@"dev-entry"];
    NSRegularExpression *pattern=[NSRegularExpression regularExpressionWithPattern:@"^/dev/disk[0-9]+$" options:0 error:nil];
    if(![device isKindOfClass:NSString.class] || ![pattern numberOfMatchesInString:device options:0 range:NSMakeRange(0,device.length)]) {
        // Detach by our exact image path if the plist was not understood.
        Run(hdiutil,@[@"detach",seed.path],log(@"DetachFormattingDisk.log"),nil);
        return Fail(error,VIMLocalized(@"ui.cannot-identify-the-newly-formatted-virtual-disk-see-attachformattingdisk-log", @"Cannot identify the newly formatted virtual disk. See AttachFormattingDisk.log."));
    }
    NSString *raw=[device stringByReplacingOccurrencesOfString:@"/dev/disk" withString:@"/dev/rdisk"];
    if(recordTarget) {
        NSString *slice=nil;
        // An APFS volume is a slice of the container's synthesized disk, not of
        // the image's GPT disk; exactly one such volume must exist.
        for(NSDictionary *entity in attached[@"system-entities"])
            if(apfs?[entity[@"volume-kind"] isEqual:@"apfs"]:[entity[@"content-hint"] isEqual:@"Apple_HFS"]){if(slice){slice=nil;break;}slice=entity[@"dev-entry"];}
        NSRegularExpression *validSlice=[NSRegularExpression regularExpressionWithPattern:@"^/dev/disk[0-9]+s[0-9]+$" options:0 error:NULL];
        BOOL found=[slice isKindOfClass:NSString.class]&&(apfs||[slice hasPrefix:[device stringByAppendingString:@"s"]])&&[validSlice numberOfMatchesInString:slice options:0 range:NSMakeRange(0,slice.length)]==1;
        NSURL *metadata=log(@"FormattedVolume.plist");
        if(found)found=Run([NSURL fileURLWithPath:@"/usr/sbin/diskutil"],@[@"info",@"-plist",slice],metadata,error);
        NSDictionary *volume=found?VIMToolDictionary(metadata):nil;
        NSString *UUID=volume[@"VolumeUUID"];
        if(![UUID isKindOfClass:NSString.class]||![[NSUUID alloc] initWithUUIDString:UUID]||
           !Save(@{@"FormatVersion":@1,@"VolumeUUID":UUID,@"Filesystem":apfs?@"APFS":@"HFS+"},[stage URLByAppendingPathComponent:@"State/InstallationTarget.plist"],error)) {
            Run(hdiutil,@[@"detach",device],log(@"DetachFormattingDisk.log"),nil);
            return Fail(error,VIMLocalized(@"ui.the-new-macintosh-hd-could-not-be-identified-safely-for-automatic-installation", @"The new Macintosh HD could not be identified safely for automatic installation."));
        }
    }
    BOOL converted=Run(qemuImage,@[@"convert",@"-f",@"raw",@"-O",@"qcow2",raw,disk.path],log(@"CreateDisk.log"),error);
    NSError *detachError=nil;
    BOOL detached=Run(hdiutil,@[@"detach",device],log(@"DetachFormattingDisk.log"),&detachError);
    if(!converted)return NO;
    if(!detached){if(error)*error=detachError;return NO;}
    // Discard only our generated seed after conversion and successful detach.
    return [fm removeItemAtURL:seed error:error];
}
@interface VIMMachine ()
@property NSNumber *cachedDiskCapacity;
- (BOOL)authorizeUpdateRepair:(NSDictionary *)report claim:(BOOL)claim error:(NSError **)error;
- (NSDictionary *)updateDisplayBaseline;
- (BOOL)hasPendingInPlaceUpdateWithBaseline:(NSDictionary *)baseline;
@end
/// Media the app prepared lives in its own Downloads/Preparation/<UUID>
/// attempt and is never reused for another Mac. Once the owner is installed,
/// delete that attempt unless another Mac in the library still references it.
static BOOL RemovePreparedMedia(NSString *path,NSURL *owner) {
    if([NSUserDefaults.standardUserDefaults boolForKey:@"VIMKeepInstallers"])return NO;
    if(![path isKindOfClass:NSString.class]||!path.isAbsolutePath)return NO;
    NSURL *media=[NSURL fileURLWithPath:path].URLByResolvingSymlinksInPath;
    NSURL *attempt=media.URLByDeletingLastPathComponent.URLByDeletingLastPathComponent;
    NSURL *container=attempt.URLByDeletingLastPathComponent;
    BOOL legacy=[container.lastPathComponent isEqual:@"Preparation"]&&[container.URLByDeletingLastPathComponent.lastPathComponent isEqual:@"Downloads"];
    BOOL organized=[container.lastPathComponent isEqual:@"Installers"]&&[owner.URLByDeletingLastPathComponent.lastPathComponent isEqual:@"Machines"]&&
        [container.URLByDeletingLastPathComponent.path isEqual:owner.URLByDeletingLastPathComponent.URLByDeletingLastPathComponent.path];
    if(![media.URLByDeletingLastPathComponent.lastPathComponent isEqual:@"Media"]||
       (!legacy&&!organized)||![[NSUUID alloc] initWithUUIDString:attempt.lastPathComponent])return NO;
    NSFileManager *fm=NSFileManager.defaultManager;
    NSString *prefix=[attempt.path stringByAppendingString:@"/"];
    NSDictionary *creation=[NSUserDefaults.standardUserDefaults dictionaryForKey:@"VIMCreationJob"];
    NSString *creatingMedia=creation[@"Media"];
    if([creatingMedia isKindOfClass:NSString.class]&&[creatingMedia.stringByResolvingSymlinksInPath hasPrefix:prefix])return NO;
    for(NSURL *sibling in [fm contentsOfDirectoryAtURL:owner.URLByDeletingLastPathComponent includingPropertiesForKeys:nil options:0 error:nil]?:@[]) {
        if(![sibling.pathExtension isEqual:@"vintelmac"]||[sibling.URLByResolvingSymlinksInPath.path isEqual:owner.URLByResolvingSymlinksInPath.path])continue;
        NSDictionary *config=[NSDictionary dictionaryWithContentsOfURL:[sibling URLByAppendingPathComponent:@"Machine.plist"]];
        if(!config)return NO;
        NSString *other=config[@"InstallerMedia"];
        if([other isKindOfClass:NSString.class]&&[other.stringByResolvingSymlinksInPath hasPrefix:prefix])return NO;
    }
    return [fm removeItemAtURL:attempt error:nil];
}
@implementation VIMMachine
- (NSString *)name {
    NSString *stem=self.URL.lastPathComponent.stringByDeletingPathExtension;
    // Legacy UUID packages retain their display name until safely migrated.
    return [[NSUUID alloc] initWithUUIDString:stem]&&self.configuration[@"Name"]?self.configuration[@"Name"]:stem;
}
- (NSString *)guest { return self.configuration[@"Guest"]; }
- (BOOL)preMetalGuest {return VIMGuestUsesOpenGLDesktop(self.guest);}
- (BOOL)passthroughOpenGLEnabled {
    id choice=self.configuration[@"PassthroughOpenGLEnabled"]?:self.configuration[@"LegacyDirectGLBridge"];
    return choice?[choice boolValue]:[self.guest isEqual:@"mojave"];
}
- (BOOL)tlsFixEnabled { return VIMTLSFixEnabled(self.editableConfiguration); }
- (BOOL)openGLResearchGuest { return self.preMetalGuest&&OpenGLResearchEnabled(); }
- (uint64_t)diskCapacityBytes {
    if(self.cachedDiskCapacity)return self.cachedDiskCapacity.unsignedLongLongValue;
    uint64_t capacity=0;
    NSNumber *recorded=self.configuration[@"DiskGiB"];
    if([recorded isKindOfClass:NSNumber.class]&&recorded.doubleValue>0&&recorded.doubleValue<=1048576)
        capacity=(uint64_t)(recorded.doubleValue*(1ULL<<30));
    NSString *path=self.configuration[@"Disk"];
    if(!capacity&&[path isKindOfClass:NSString.class]&&path.length) {
        int fd=open([self.URL URLByAppendingPathComponent:path].fileSystemRepresentation,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        struct stat info;unsigned char header[32];
        if(fd>=0) {
            // QCOW2 v2/v3: big-endian virtual size at bytes 24–31. Never read
            // disk contents, traverse snapshots, or launch a tool to paint a row.
            if(!fstat(fd,&info)&&S_ISREG(info.st_mode)&&pread(fd,header,sizeof(header),0)==sizeof(header)&&
               !memcmp(header,"QFI\xfb",4)&&header[4]==0&&header[5]==0&&header[6]==0&&(header[7]==2||header[7]==3)) {
                uint64_t size;memcpy(&size,header+24,sizeof(size));capacity=CFSwapInt64BigToHost(size);
            }
            close(fd);
        }
    }
    self.cachedDiskCapacity=@(capacity);return capacity;
}
- (NSDictionary *)editableConfiguration {
    NSMutableDictionary *result=[self.configuration mutableCopy];
    NSDictionary *pending=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/PendingConfiguration.plist"]];
    if([pending[@"Settings"] isKindOfClass:NSDictionary.class])for(NSString *key in pending[@"Settings"])if([EditableSettingKeys() containsObject:key])result[key]=pending[@"Settings"][key];
    return SettingsValid(result)?result:self.configuration;
}
- (NSString *)pendingName {id value=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/PendingConfiguration.plist"]][@"RequestedBundleName"];return NameValid(value)?value:nil;}
+ (instancetype)loadURL:(NSURL *)URL error:(NSError **)error {
    if (!URL.isFileURL || ![URL.pathExtension isEqual:@"vintelmac"]) {
        Fail(error, VIMLocalized(@"ui.choose-a-vintelmac-package", @"Choose a .vintelmac package.")); return nil;
    }
    URL = URL.URLByResolvingSymlinksInPath;
    NSError *readError=nil;
    NSData *data = [NSData dataWithContentsOfURL:[URL URLByAppendingPathComponent:@"Machine.plist"] options:0 error:&readError];
    if (!data) {
        if(error)*error=[NSError errorWithDomain:@"VirtualIntelMac.Machine" code:1 userInfo:@{NSLocalizedDescriptionKey:VIMLocalized(@"ui.this-mac-isn-t-available-reconnect-its-drive-or-locate-its-current", @"This Mac isn’t available. Reconnect its drive or locate its current folder."),NSUnderlyingErrorKey:readError?:[NSError errorWithDomain:NSCocoaErrorDomain code:NSFileNoSuchFileError userInfo:nil]}];
        return nil;
    }
    id c = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:error];
    if (![c isKindOfClass:NSDictionary.class] || ![c[@"FormatVersion"] isEqual:@1] ||
        !NameValid(URL.lastPathComponent.stringByDeletingPathExtension) ||
        (c[@"Name"]&&!NameValid(c[@"Name"])) ||
        !Supported(c[@"Guest"]) || ![c[@"CPUCount"] isKindOfClass:NSNumber.class] ||
        [c[@"CPUCount"] integerValue] < 1 || [c[@"CPUCount"] integerValue] > 64 ||
        ![c[@"MemoryMiB"] isKindOfClass:NSNumber.class] || [c[@"MemoryMiB"] integerValue] < 1024 ||
        ![c[@"Identifier"] isKindOfClass:NSString.class] ||
        ![[NSUUID alloc] initWithUUIDString:c[@"Identifier"]]) {
        Fail(error, VIMLocalized(@"ui.this-mac-s-configuration-is-invalid-or-not-supported-by-this-version", @"This Mac’s configuration is invalid or not supported by this version.")); return nil;
    }
    NSMutableArray *fileKeys=[NSMutableArray arrayWithArray:@[@"Disk",@"Firmware",@"NVRAM",@"BootMedia"]];
    if([c[@"FirmwareSource"] isEqual:@"application"])[fileKeys removeObjectsInArray:@[@"Firmware",@"BootMedia"]];
    if(c[@"BootMediaKind"]&&![@[@"legacy-opencore-iso",@"efi-disk"] containsObject:c[@"BootMediaKind"]]) {
        Fail(error,VIMLocalized(@"ui.this-mac-uses-an-unsupported-boot-media-format", @"This Mac uses an unsupported boot media format."));return nil;
    }
    if(c[@"InstallerMedia"]) {
        if(c[@"InstallerMediaKind"]&&![@[@"optical",@"disk"] containsObject:c[@"InstallerMediaKind"]]) {
            Fail(error,VIMLocalized(@"ui.unsupported-installer-media-device-type", @"Unsupported installer media device type."));return nil;
        }
        if(![@[@"installing",@"patching"] containsObject:c[@"InstallState"]] ||
           (![c[@"InstallerMedia"] isEqual:@"Installation/Installer.iso"]&&
            !([c[@"InstallerMediaShared"] isEqual:@YES]&&[c[@"InstallerMedia"] isKindOfClass:NSString.class]&&[c[@"InstallerMedia"] isAbsolutePath]))) {
            Fail(error,VIMLocalized(@"ui.installer-media-is-attached-in-an-invalid-installation-state", @"Installer media is attached in an invalid installation state."));return nil;
        }
        [fileKeys addObject:@"InstallerMedia"];
    }
    for (NSString *key in fileKeys) {
        id path = c[key];
        if([key isEqual:@"InstallerMedia"]&&[c[@"InstallerMediaShared"] isEqual:@YES]) {
            if(![path isKindOfClass:NSString.class]||![path isAbsolutePath]) {
                Fail(error,VIMLocalized(@"ui.shared-installer-path-must-be-absolute", @"Shared installer path must be absolute."));return nil;
            }
            // Shared media is checked when starting the VM, not when listing it.
            continue;
        }
        if (![path isKindOfClass:NSString.class] || ![path length] || [path isAbsolutePath]) {
            Fail(error, VIMLocalized(@"ui.the-package-contains-an-invalid-file-path", @"The package contains an invalid file path.")); return nil;
        }
        NSURL *file = [[URL URLByAppendingPathComponent:path] URLByResolvingSymlinksInPath];
        NSNumber *regular = nil;
        if (![file.path hasPrefix:[URL.path stringByAppendingString:@"/"]] ||
            ![file getResourceValue:&regular forKey:NSURLIsRegularFileKey error:error] || !regular.boolValue) {
            Fail(error, [NSString stringWithFormat:VIMLocalized(@"ui.the-file-is-missing-or-outside-this-package", @"The %@ file is missing or outside this package."), key]); return nil;
        }
    }
    if(!SettingsValid(c)) { Fail(error,VIMLocalized(@"ui.this-mac-has-invalid-memory-processor-or-network-settings", @"This Mac has invalid memory, processor or network settings."));return nil; }
    NSDictionary *state=[NSFileManager.defaultManager attributesOfItemAtPath:[URL URLByAppendingPathComponent:@"State"].path error:error];
    if(![state[NSFileType] isEqual:NSFileTypeDirectory]){Fail(error,VIMLocalized(@"ui.this-mac-s-state-folder-is-missing-or-is-not-a-regular", @"This Mac’s State folder is missing or is not a regular folder."));return nil;}
    VIMMachine *machine = [self new]; machine->_URL = URL; machine->_configuration = [c copy];
    (void)machine.diskCapacityBytes; // Warm on the library's background scan.
    return machine;
}
static BOOL InstallerIsMissing(NSURL *URL) {
    struct stat media;
    return URL&&lstat(URL.fileSystemRepresentation,&media)&&errno==ENOENT;
}
- (NSURL *)sharedInstallerURL {
    NSString *installer=self.configuration[@"InstallerMedia"];
    if(!installer.length||![self.configuration[@"InstallerMediaShared"] boolValue])return nil;
    NSURL *original=[NSURL fileURLWithPath:installer];
    if(!InstallerIsMissing(original))return original;
    NSURL *mediaDirectory=original.URLByDeletingLastPathComponent;
    NSURL *attempt=mediaDirectory.URLByDeletingLastPathComponent;
    NSURL *machines=self.URL.URLByDeletingLastPathComponent;
    if(![machines.lastPathComponent isEqual:@"Machines"]||
       ![attempt.URLByDeletingLastPathComponent.lastPathComponent isEqual:@"Installers"]||
       ![mediaDirectory.lastPathComponent isEqual:@"Media"]||![[NSUUID alloc] initWithUUIDString:attempt.lastPathComponent]||
       ![@[@"Installer.iso",@"Installer.img"] containsObject:original.lastPathComponent])return original;

    NSDictionary *owner=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"Installation/Ownership.plist"]];
    NSURL *root=[VIMLibraryLocation installersURLForMachines:machines];
    NSURL *candidate=[root URLByAppendingPathComponent:[NSString pathWithComponents:@[attempt.lastPathComponent,@"Media",original.lastPathComponent]]];
    struct stat media;
    if([owner[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]]&&[owner[@"Media"] isEqual:installer]&&
       [candidate.path isEqual:candidate.URLByResolvingSymlinksInPath.path]&&
       !lstat(candidate.fileSystemRepresentation,&media)&&S_ISREG(media.st_mode)&&
       [owner[@"Size"] isKindOfClass:NSNumber.class]&&media.st_size==[owner[@"Size"] longLongValue])return candidate;
    return original;
}
- (BOOL)missingSharedInstaller {
    return InstallerIsMissing(self.sharedInstallerURL);
}
- (BOOL)detachMissingSharedInstaller:(NSError **)error {
    NSURL *lock=[self.URL URLByAppendingPathComponent:@"State/Session.lock"];
    int fd=open(lock.fileSystemRepresentation,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    struct stat info;
    if(fd<0||fstat(fd,&info)||!S_ISREG(info.st_mode)||info.st_nlink!=1||flock(fd,LOCK_EX|LOCK_NB)) {
        if(fd>=0)close(fd);
        return Fail(error,VIMLocalized(@"vimmachine.stop-before-detaching-installer", @"Shut down this Mac before detaching its installer."));
    }
    int edit=ConfigurationLock(self.URL,error);if(edit<0){close(fd);return NO;}
    @try {
        VIMMachine *fresh=[VIMMachine loadURL:self.URL error:error];if(!fresh)return NO;
        if(![fresh.configuration[@"Identifier"] isEqual:self.configuration[@"Identifier"]]||
           ![fresh.configuration[@"InstallerMedia"] isEqual:self.configuration[@"InstallerMedia"]]||!fresh.missingSharedInstaller)
            return Fail(error,VIMLocalized(@"vimmachine.installer-reference-changed", @"The installer is available or its reference changed. Refresh the library and try again."));
        NSMutableDictionary *config=[fresh.configuration mutableCopy];
        [config removeObjectsForKeys:@[@"InstallerMedia",@"InstallerMediaKind",@"InstallerMediaShared"]];
        if(!Save(config,[self.URL URLByAppendingPathComponent:@"Machine.plist"],error))return NO;
        _configuration=[config copy];return YES;
    } @finally {close(edit);close(fd);}
}
- (BOOL)requiresStandardVGAForUpdate {
    // The native 10.13 update BaseSystem has none of the installed system's
    // OpenGL support. Its updater progresses on standard VGA, but stalled on
    // the installed VMware adapter. Use Apple's actual boot selection so the
    // normal installed system gets its original adapter back automatically.
    return [self.guest isEqual:@"highsierra"]&&VIMFirmwareBootTargetAtURL(
        [self.URL URLByAppendingPathComponent:self.configuration[@"NVRAM"]])==VIMFirmwareBootInstaller;
}
- (NSDictionary *)updaterDisplayRecord {
    NSDictionary *updater=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/UpdateDisplay.plist"]];
    if([updater[@"FormatVersion"] isEqual:@1]&&[updater[@"Guest"] isEqual:self.guest]&&
       [updater[@"PreviousTransactionID"] isKindOfClass:NSString.class]&&[[NSUUID alloc] initWithUUIDString:updater[@"PreviousTransactionID"]]&&
       [updater[@"PreviousBuild"] isKindOfClass:NSString.class]&&[updater[@"PreviousBuild"] length]>0&&
       [updater[@"VolumeUUID"] isKindOfClass:NSString.class]&&[updater[@"VolumeUUID"] length]>0)return updater;
    return nil;
}
- (BOOL)hasPendingGuestUpdate {
    if(self.configuration[@"InstallerMedia"])return NO;
    if(VIMFirmwareBootTargetAtURL([self.URL URLByAppendingPathComponent:self.configuration[@"NVRAM"]])==VIMFirmwareBootInstaller)return YES;
    NSDictionary *updater=[self updaterDisplayRecord],*current=[self updateDisplayBaseline];
    if(updater) {
        // Keep the host awake beyond file publication and the graphics
        // restart. The existing baseline only admits verified live graphics.
        return !current||[current[@"PreviousTransactionID"] isEqual:updater[@"PreviousTransactionID"]]||
            [current[@"PreviousBuild"] isEqual:updater[@"PreviousBuild"]]||
            ![current[@"VolumeUUID"] isEqual:updater[@"VolumeUUID"]];
    }
    return [self hasPendingInPlaceUpdateWithBaseline:current];
}
- (BOOL)requiresInstallerDisplay {
    if(self.preMetalGuest)return YES;
    // Security updates boot a temporary OS without the installed system's PVG
    // patches. Preserve its verified receipt, but use software video whenever
    // Apple's live firmware variable explicitly selects that installer.
    if(VIMFirmwareBootTargetAtURL([self.URL URLByAppendingPathComponent:self.configuration[@"NVRAM"]])==VIMFirmwareBootInstaller)return YES;
    NSDictionary *updater=[self updaterDisplayRecord];
    if(updater) {
        NSDictionary *state=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"]];
        NSDictionary *result=state[@"GuestResult"];
        // The updater may clear its firmware selection before the first normal
        // boot, although it has replaced PVG. A preparation/unknown write is
        // not enough: only a completed *new-build*, same-volume publish can
        // release the software-display hold for postboot Metal verification.
        BOOL repaired=self.hasPublishedGuestGraphics&&
            ![state[@"TransactionID"] isEqual:updater[@"PreviousTransactionID"]]&&
            [result[@"ProductBuildVersion"] isKindOfClass:NSString.class]&&
            ![result[@"ProductBuildVersion"] isEqual:updater[@"PreviousBuild"]]&&
            [result[@"VolumeUUID"] isEqual:updater[@"VolumeUUID"]];
        if(!repaired)return YES;
    }
    if(!self.configuration[@"InstallerMedia"] &&
       ![self.configuration[@"InstallState"] isEqual:@"host-populated"])return NO;
    NSDictionary *native=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/NativeBigSurDisplay.plist"]];
    BOOL nativeBigSur=VIMIsAssistantGuest(self.guest)&&[native[@"FormatVersion"] isEqual:@1]&&
        [native[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]]&&
        [native[@"Guest"] isEqual:self.guest]&&[native[@"NativePVGAvailable"] isEqual:@YES]&&
        [native[@"VolumeUUID"] isKindOfClass:NSString.class]&&[[NSUUID alloc] initWithUUIDString:native[@"VolumeUUID"]];
    return !self.hasPublishedGuestGraphics&&!nativeBigSur;
}
- (BOOL)requiresInstallerDisplayForBoot {
    return self.requiresInstallerDisplay||[self hasPendingInPlaceUpdateWithBaseline:[self updateDisplayBaseline]];
}
- (BOOL)prepareNativeBigSurDisplayWithGuestReport:(NSDictionary *)report error:(NSError **)error {
    if(!VIMIsAssistantGuest(self.guest)||!self.requiresInstallerDisplay||self.hasPublishedGuestGraphics||
       ![self.configuration[@"InstallState"] isEqual:@"installing"]||!self.configuration[@"InstallerMedia"]||
       ![report[@"Guest"] isEqual:self.guest]||![report[@"LiveRoot"] isEqual:@YES]||
       ![report[@"KernelMatchesSystem"] isEqual:@YES]||![report[@"InstalledRootPresent"] isEqual:@YES]||
       ![report[@"RecoveryToolsPresent"] isEqual:@NO]||![report[@"InstallerMarkers"] isEqual:@[]]||
       ![report[@"SetupComplete"] isEqual:@NO]||![report[@"NativePVGAvailable"] isEqual:@YES])return NO;
    if(VIMFirmwareBootTargetAtURL([self.URL URLByAppendingPathComponent:self.configuration[@"NVRAM"]])==VIMFirmwareBootInstaller)return NO;
    NSDictionary *previous=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/NativeBigSurDisplay.plist"]];
    if([previous[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]]&&
       [previous[@"VolumeUUID"] isEqual:report[@"VolumeUUID"]]&&[previous[@"NativePVGAvailable"] isEqual:@YES])return NO;
    for(NSString *key in @[@"VolumeUUID",@"BootSessionUUID"])
        if(![report[key] isKindOfClass:NSString.class]||![[NSUUID alloc] initWithUUIDString:report[key]])return NO;
    NSString *build=report[@"ProductBuildVersion"];
    if(![build isKindOfClass:NSString.class]||!build.length||build.length>40||
       [build rangeOfCharacterFromSet:NSCharacterSet.alphanumericCharacterSet.invertedSet].location!=NSNotFound)return NO;
    // The agent belongs to this running VM. This selects its shipped driver,
    // not a donated kext, account change, install completion or ISO cleanup.
    NSDictionary *record=@{@"FormatVersion":@1,@"Guest":self.guest,@"NativePVGAvailable":@YES,
        @"MachineIdentifier":self.configuration[@"Identifier"],@"VolumeUUID":report[@"VolumeUUID"],
        @"BootSessionUUID":report[@"BootSessionUUID"],@"ProductBuildVersion":build};
    return Save(record,[self.URL URLByAppendingPathComponent:@"State/NativeBigSurDisplay.plist"],error);
}
- (NSDictionary *)updateDisplayBaseline {
    NSURL *journal=[self.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"];
    NSDictionary *state=[NSDictionary dictionaryWithContentsOfURL:journal];
    if(!state&&![NSFileManager.defaultManager fileExistsAtPath:journal.path]) {
        NSDictionary *assembly=[self verifiedHostAssemblyGraphics];
        if(!assembly)return nil;
        return @{@"FormatVersion":@1,@"Guest":self.guest,
            @"PreviousTransactionID":assembly[@"MachineIdentifier"],@"PreviousBuild":assembly[@"ProductBuildVersion"],
            @"VolumeUUID":assembly[@"VolumeUUID"],@"StartedAt":NSDate.date};
    }
    if(!self.hasPublishedGuestGraphics)return nil;
    NSDictionary *verified=state[@"PostBootVerification"]?:state[@"PreviousPostBootVerification"],*result=state[@"GuestResult"];
    if(![verified isKindOfClass:NSDictionary.class]||![verified[@"TransactionID"] isEqual:state[@"TransactionID"]]||
       ![verified[@"ProductBuildVersion"] isKindOfClass:NSString.class]||![verified[@"ProductBuildVersion"] length]||
       ![verified[@"VolumeUUID"] isKindOfClass:NSString.class]||![verified[@"VolumeUUID"] length]||
       ![verified[@"VerifiedAfterReboot"] isEqual:@YES]||![verified[@"MetalCommandVerified"] isEqual:@YES]||
       ![verified[@"ProductBuildVersion"] isEqual:result[@"ProductBuildVersion"]]||
       ![verified[@"VolumeUUID"] isEqual:result[@"VolumeUUID"]])
        return nil; // Firmware can still select software video without a verified baseline.
    return @{@"FormatVersion":@1,@"Guest":self.guest,@"PreviousTransactionID":state[@"TransactionID"],
        @"PreviousBuild":verified[@"ProductBuildVersion"],@"VolumeUUID":verified[@"VolumeUUID"],@"StartedAt":NSDate.date};
}
- (BOOL)hasPendingInPlaceUpdateWithBaseline:(NSDictionary *)baseline {
    if(!baseline||self.preMetalGuest||![self.configuration[@"InstallState"] isEqual:@"installed"]||
       self.configuration[@"InstallerMedia"])return NO;
    NSDictionary *observed=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/GuestStatus.plist"]];
    return VIMPendingInPlaceUpdate(observed,self.guest,baseline);
}
- (BOOL)prepareUpdaterDisplayForBoot:(NSError **)error {
    NSDictionary *record=[self updateDisplayBaseline];
    if(!record)return YES;
    BOOL firmwareSelectsUpdate=VIMFirmwareBootTargetAtURL(
        [self.URL URLByAppendingPathComponent:self.configuration[@"NVRAM"]])==VIMFirmwareBootInstaller;
    if(!firmwareSelectsUpdate&&![self hasPendingInPlaceUpdateWithBaseline:record])return YES;
    return Save(record,[self.URL URLByAppendingPathComponent:@"State/UpdateDisplay.plist"],error);
}
- (NSDictionary *)hostAssembly {
    if(self.preMetalGuest||self.configuration[@"InstallerMedia"]||![self.configuration[@"InstallState"] isEqual:@"installed"])return nil;
    NSDictionary *assembly=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/HostAssembly.plist"]];
    NSDictionary *target=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/InstallationTarget.plist"]];
    NSString *volume=assembly[@"VolumeUUID"],*build=assembly[@"ProductBuildVersion"];
    if(![assembly[@"FormatVersion"] isEqual:@1]||![assembly[@"Guest"] isEqual:self.guest]||
       ![target[@"FormatVersion"] isEqual:@1]||![target[@"Filesystem"] isEqual:@"APFS"]||
       ![volume isKindOfClass:NSString.class]||![[NSUUID alloc] initWithUUIDString:volume]||![volume isEqual:target[@"VolumeUUID"]]||
       ![build isKindOfClass:NSString.class]||!build.length)return nil;
    return assembly;
}
- (NSDictionary *)verifiedHostAssemblyGraphics {
    NSDictionary *assembly=[self hostAssembly],*evidence=assembly[@"GraphicsVerification"];
    if(![assembly[@"Phase"] isEqual:@"graphics-verified"]||![evidence isKindOfClass:NSDictionary.class]||
       ![evidence[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]]||
       ![evidence[@"MetalCommandVerified"] isEqual:@YES]||![evidence[@"ProductBuildVersion"] isEqual:assembly[@"ProductBuildVersion"]]||
       ![evidence[@"VolumeUUID"] isEqual:assembly[@"VolumeUUID"]]||![evidence[@"BootSessionUUID"] isKindOfClass:NSString.class]||
       ![[NSUUID alloc] initWithUUIDString:evidence[@"BootSessionUUID"]])return nil;
    return evidence;
}
- (BOOL)hasPendingHostAssemblyVerification {
    if(self.configuration[@"InstallerMedia"])return NO;
    NSDictionary *assembly=self.preMetalGuest?[NSDictionary dictionaryWithContentsOfURL:
        [self.URL URLByAppendingPathComponent:@"State/HostAssembly.plist"]]:[self hostAssembly];
    if(![assembly[@"FormatVersion"] isEqual:@1]||![assembly[@"Guest"] isEqual:self.guest]||
       ![assembly[@"Phase"] isEqual:@"awaiting-first-boot"])return NO;
    if(!self.preMetalGuest)return YES;
    NSDictionary *completed=[NSDictionary dictionaryWithContentsOfURL:
        [self.URL URLByAppendingPathComponent:@"State/LegacyGuestInstallation.plist"]];
    return !([completed[@"Phase"] isEqual:@"graphics-verified"]&&
        [completed[@"Guest"] isEqual:self.guest]&&
        [completed[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]]);
}
- (BOOL)hostAssemblyNeedsGraphicsVerificationWithGuestReport:(NSDictionary *)report {
    NSDictionary *assembly=[self hostAssembly];NSString *boot=report[@"BootSessionUUID"];
    return [assembly[@"Phase"] isEqual:@"awaiting-first-boot"]&&[report[@"Guest"] isEqual:self.guest]&&
        [report[@"InstalledSystemCandidate"] isEqual:@YES]&&[report[@"LiveRoot"] isEqual:@YES]&&
        [report[@"KernelMatchesSystem"] isEqual:@YES]&&[report[@"DesktopRunning"] isEqual:@YES]&&
        [report[@"ProductBuildVersion"] isEqual:assembly[@"ProductBuildVersion"]]&&
        [report[@"VolumeUUID"] isEqual:assembly[@"VolumeUUID"]]&&
        [boot isKindOfClass:NSString.class]&&[[NSUUID alloc] initWithUUIDString:boot];
}
- (BOOL)recordHostAssemblyGraphicsVerification:(NSDictionary *)evidence guestReport:(NSDictionary *)report error:(NSError **)error {
    int lock=ConfigurationLock(self.URL,error);if(lock<0)return NO;
    @try {
        if(![self hostAssemblyNeedsGraphicsVerificationWithGuestReport:report]||![evidence[@"MetalCommandVerified"] isEqual:@YES]||
           ![evidence[@"ProductBuildVersion"] isEqual:report[@"ProductBuildVersion"]]||
           ![evidence[@"VolumeUUID"] isEqual:report[@"VolumeUUID"]]||![evidence[@"BootSessionUUID"] isEqual:report[@"BootSessionUUID"]])return NO;
        NSMutableDictionary *assembly=[[self hostAssembly] mutableCopy],*verified=[evidence mutableCopy];
        verified[@"MachineIdentifier"]=self.configuration[@"Identifier"];
        assembly[@"GraphicsVerification"]=verified;assembly[@"Phase"]=@"graphics-verified";
        if(!Save(assembly,[self.URL URLByAppendingPathComponent:@"State/HostAssembly.plist"],error))return NO;
        [self retireVerifiedHostInstallDownload];
        return YES;
    } @finally {close(lock);}
}
- (CGFloat)guestDisplayMaxWidth {
    CGFloat limit=VIMGuestDisplayMaxWidth(self.guest);
    if(!limit)return 0;
    NSDictionary *state=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"]];
    // Each boot re-verifies; meanwhile the last result is kept as "Previous".
    NSDictionary *verified=state[@"PostBootVerification"]?:state[@"PreviousPostBootVerification"];
    BOOL privateTiles=[verified isKindOfClass:NSDictionary.class]&&
        [verified[@"TransactionID"] isEqual:state[@"TransactionID"]]&&[verified[@"PrivateWindowTiles"] isEqual:@YES];
    return (privateTiles||[[self verifiedHostAssemblyGraphics][@"PrivateWindowTiles"] isEqual:@YES])?0:limit;
}
- (BOOL)hasPublishedGuestGraphics {
    NSURL *journal=[self.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"];
    NSDictionary *state=[NSDictionary dictionaryWithContentsOfURL:journal];
    if(!state&&![NSFileManager.defaultManager fileExistsAtPath:journal.path])return [self verifiedHostAssemblyGraphics]!=nil;
    NSString *identity=state[@"TransactionID"];
    NSDictionary *result=state[@"GuestResult"],*prepared=state[@"Preparation"];
    if(![state[@"FormatVersion"] isEqual:@1]||![identity isKindOfClass:NSString.class]||
       ![[NSUUID alloc] initWithUUIDString:identity]||
       ![result isKindOfClass:NSDictionary.class]||![prepared isKindOfClass:NSDictionary.class])return NO;
    // A preparation receipt alone, interrupted publication, or rollback must
    // never switch a fresh installation to a driver it cannot yet load.
    return ([@[@"awaiting-reboot",@"graphics-verified"] containsObject:state[@"Phase"]]&&
        [result[@"Phase"] isEqual:@"awaiting-reboot"]&&
        [result[@"TransactionID"] isEqual:identity]&&[prepared[@"TransactionID"] isEqual:identity]&&
        [prepared[@"GuestReport"] isKindOfClass:NSDictionary.class]&&
        [prepared[@"GuestReport"][@"Guest"] isEqual:self.guest]&&
        [prepared[@"GuestReport"][@"ProductBuildVersion"] isEqual:result[@"ProductBuildVersion"]]&&
        [prepared[@"GuestReport"][@"VolumeUUID"] isEqual:result[@"VolumeUUID"]]&&
        [result[@"FilesPublished"] isEqual:@YES]&&[result[@"RebootRequired"] isEqual:@YES]);
}
static BOOL AssistantHostGraphicsStaged(NSDictionary *assembly,NSString *guest) {
    NSString *key=[guest isEqual:@"bigsur"]?@"BigSurGraphicsStaged":@"AssistantGraphicsStaged";
    id snapshot=assembly[@"BootSnapshotUUID"];
    return [assembly[key] isEqual:@YES]&&[snapshot isKindOfClass:NSString.class]&&
        [[NSUUID alloc] initWithUUIDString:snapshot]!=nil;
}
- (BOOL)hasHostStagedAssistantGraphics {
    if(!VIMIsAssistantGuest(self.guest)||![self.configuration[@"InstallState"] isEqual:@"installed"])return NO;
    NSDictionary *assembly=[self hostAssembly];
    return [assembly[@"Phase"] isEqual:@"awaiting-first-boot"]&&
        [assembly[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]]&&
        AssistantHostGraphicsStaged(assembly,self.guest);
}
- (BOOL)hasHostStagedPVGVerifier {
    return [[self hostAssembly][@"PVGVerifierStaged"] isEqual:@YES];
}
- (BOOL)hasHostStagedInitialPreferences {
    return [[self hostAssembly][@"InitialUserPreferencesStaged"] isEqual:@YES];
}
- (BOOL)rename:(NSString *)name error:(NSError **)error {
    if(!NameValid(name)||[name hasPrefix:@"."]||[name rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"/:\n\r"]].location!=NSNotFound)
        return Fail(error,VIMLocalized(@"ui.enter-a-name-of-1-128-characters-without-slashes-colons-or-a", @"Enter a name of 1–128 characters without slashes, colons, or a leading dot."));
    int fd=ConfigurationLock(self.URL,error);if(fd<0)return NO;
    NSURL *URL=[self.URL URLByAppendingPathComponent:@"State/PendingConfiguration.plist"];
    NSMutableDictionary *pending=[[NSDictionary dictionaryWithContentsOfURL:URL] mutableCopy]?:[NSMutableDictionary dictionary];pending[@"RequestedBundleName"]=name;
    BOOL saved=Save(pending,URL,error);close(fd);
    return saved&&[self applyPendingChanges:error];
}
- (BOOL)saveAutomaticSetup:(NSDictionary *)profile error:(NSError **)error {
    if(![VIMAutomaticSetup supportsGuest:self.guest]||![self.configuration[@"InstallState"] isEqual:@"installing"]||
       ![profile isKindOfClass:NSDictionary.class]||![profile[@"FormatVersion"] isEqual:@1]||![profile[@"Enabled"] isEqual:@YES])
        return Fail(error,VIMLocalized(@"ui.automatic-setup-is-only-available-for-a-new-virtual-mac-installation", @"Automatic setup is only available for a new virtual Mac installation."));
    NSMutableSet *allowed=[NSMutableSet setWithArray:@[@"FormatVersion",@"Enabled",@"Username",@"FileSharing",@"RemoteLogin",@"CredentialIdentifier"]];
    // Old saved transactions retain their one-time-login behavior. New UI
    // and CLI transactions explicitly request persistent automatic login.
    if(profile[@"AutomaticLogin"]) [allowed addObject:@"AutomaticLogin"];
    // Development test installs only.
    if(profile[@"ScreenSaverDisabled"]){
        if(![profile[@"ScreenSaverDisabled"] isEqual:@YES])return Fail(error,VIMLocalized(@"ui.automatic-setup-contains-an-unsupported-option", @"Automatic setup contains an unsupported option."));
        [allowed addObject:@"ScreenSaverDisabled"];
    }
    if(![allowed isEqual:[NSSet setWithArray:profile.allKeys]])return Fail(error,VIMLocalized(@"ui.automatic-setup-contains-an-unsupported-option", @"Automatic setup contains an unsupported option."));
    if(![VIMAutomaticSetup validateUsername:profile[@"Username"] error:error]||
       ![profile[@"CredentialIdentifier"] isKindOfClass:NSString.class]||![[NSUUID alloc] initWithUUIDString:profile[@"CredentialIdentifier"]])
        return Fail(error,VIMLocalized(@"ui.check-the-virtual-mac-s-account-and-setup-credential", @"Check the virtual Mac’s account and setup credential."));
    for(NSString *key in (profile[@"AutomaticLogin"]?@[@"FileSharing",@"RemoteLogin",@"AutomaticLogin"]:@[@"FileSharing",@"RemoteLogin"]))
        if(![profile[key] isKindOfClass:NSNumber.class]||([profile[key] doubleValue]!=0&&[profile[key] doubleValue]!=1))return Fail(error,VIMLocalized(@"ui.check-the-automatic-sharing-options", @"Check the automatic sharing options."));
    NSDictionary *target=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/InstallationTarget.plist"]];
    NSDictionary *installer=[VIMAutomaticSetup installerConfigurationForVolumeUUID:target[@"VolumeUUID"] error:error];
    if(!installer)return NO;
    NSURL *lock=[self.URL URLByAppendingPathComponent:@"State/Session.lock"];
    int fd=open(lock.fileSystemRepresentation,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    struct stat lockInfo;
    if(fd<0||fstat(fd,&lockInfo)||!S_ISREG(lockInfo.st_mode)||lockInfo.st_nlink!=1||flock(fd,LOCK_EX|LOCK_NB)){if(fd>=0)close(fd);return Fail(error,VIMLocalized(@"ui.stop-this-virtual-mac-before-changing-its-initial-setup", @"Stop this virtual Mac before changing its initial setup."));}
    @try {
        NSURL *journal=[self.URL URLByAppendingPathComponent:@"State/AutomaticSetup.plist"];
        if([NSFileManager.defaultManager fileExistsAtPath:journal.path]) {
            NSDictionary *existing=[NSDictionary dictionaryWithContentsOfURL:journal];
            if(!existing)return Fail(error,VIMLocalized(@"ui.the-saved-automatic-setup-state-could-not-be-read-it-was-not", @"The saved automatic setup state could not be read. It was not replaced."));
            for(NSString *key in allowed)if(![existing[key] isEqual:profile[key]])
                return Fail(error,VIMLocalized(@"ui.this-mac-s-initial-account-setup-has-already-been-saved-resume-that", @"This Mac’s initial account setup has already been saved. Resume that setup before changing it."));
            return YES; // Never reset an in-progress/completed journal to pending.
        }
        NSMutableDictionary *state=[profile mutableCopy];state[@"Guest"]=self.guest;
        state[@"MachineIdentifier"]=self.configuration[@"Identifier"];state[@"VolumeUUID"]=target[@"VolumeUUID"];state[@"Phase"]=@"pending";
        return Save(state,journal,error);
    } @finally {close(fd);}
}
- (BOOL)saveSettings:(NSDictionary *)settings error:(NSError **)error {
    if(settings[@"PassthroughOpenGLEnabled"]&&![self.guest isEqual:@"mojave"])
        return Fail(error,VIMLocalized(@"vimmachine.the-opengl-renderer-selection-is-available-for-mojave-only", @"The OpenGL renderer selection is available for Mojave only."));
    NSSet *allowed=EditableSettingKeys();
    for(NSString *key in settings)if(![allowed containsObject:key])return Fail(error,VIMLocalized(@"ui.unsupported-setting", @"Unsupported setting."));
    // Stage edits independently of the live launch snapshot. Never rewrite the
    // active configuration or move a live package. Session locking decides when
    // publication is safe, including when another app process owns the VM.
    int edit=ConfigurationLock(self.URL,error);if(edit<0)return NO;
    @try {
    NSMutableDictionary *candidate=[self.editableConfiguration mutableCopy];[candidate addEntriesFromDictionary:settings];
    if(!SettingsValid(candidate))return Fail(error,VIMLocalized(@"ui.use-1-64-processors-1-1024-gb-of-memory-and-distinct-ports", @"Use 1–64 processors, 1–1024 GB of memory and distinct ports from 1024–65535."));
    NSURL *pendingURL=[self.URL URLByAppendingPathComponent:@"State/PendingConfiguration.plist"];
    NSMutableDictionary *pending=[[NSDictionary dictionaryWithContentsOfURL:pendingURL] mutableCopy]?:[NSMutableDictionary dictionary];
    NSMutableDictionary *values=[pending[@"Settings"] mutableCopy]?:[NSMutableDictionary dictionary];[values addEntriesFromDictionary:settings];pending[@"Settings"]=values;
    if(!Save(pending,pendingURL,error))return NO;
    } @finally {close(edit);}
    return [self applyPendingChanges:error];
}
- (BOOL)applyPendingChanges:(NSError **)error {
    NSURL *lock=[self.URL URLByAppendingPathComponent:@"State/Session.lock"];
    int fd=open(lock.fileSystemRepresentation,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    struct stat info;
    if(fd<0||fstat(fd,&info)||!S_ISREG(info.st_mode)||info.st_nlink!=1) {
        if(fd>=0)close(fd);return Fail(error,VIMLocalized(@"ui.this-mac-s-configuration-lock-could-not-be-opened", @"This Mac’s configuration lock could not be opened."));
    }
    if(flock(fd,LOCK_EX|LOCK_NB)){int issue=errno;close(fd);return issue==EWOULDBLOCK?YES:Fail(error,VIMLocalized(@"ui.this-mac-s-configuration-lock-is-unavailable", @"This Mac’s configuration lock is unavailable."));}
    int edit=ConfigurationLock(self.URL,error);if(edit<0){close(fd);return NO;}
    @try {
    VIMMachine *fresh=[VIMMachine loadURL:self.URL error:error];if(!fresh)return NO;
    NSURL *old=self.URL,*pendingURL=[old URLByAppendingPathComponent:@"State/PendingConfiguration.plist"];
    NSDictionary *pending=[NSDictionary dictionaryWithContentsOfURL:pendingURL];
    NSMutableDictionary *c=[fresh.configuration mutableCopy];
    if([pending[@"Settings"] isKindOfClass:NSDictionary.class]) {
        for(NSString *key in pending[@"Settings"])if(![EditableSettingKeys() containsObject:key])return Fail(error,VIMLocalized(@"ui.the-queued-configuration-contains-an-unsupported-setting", @"The queued configuration contains an unsupported setting."));
        [c addEntriesFromDictionary:pending[@"Settings"]];
    }
    if(!SettingsValid(c))return Fail(error,VIMLocalized(@"ui.use-1-64-processors-1-1024-gb-of-memory-and-distinct-ports", @"Use 1–64 processors, 1–1024 GB of memory and distinct ports from 1024–65535."));
    NSDictionary *network=VIMNetworkConfigurationWithDefaults(c,self.URL.URLByDeletingLastPathComponent,self.URL);
    if(!network)return Fail(error,VIMLocalized(@"ui.no-local-connection-ports-are-available-close-unused-virtual-macs-or-network", @"No local connection ports are available. Close unused virtual Macs or network services, then try again."));
    [c addEntriesFromDictionary:network];
    NSString *requested=pending[@"RequestedBundleName"];
    if(!requested&&[[NSUUID alloc] initWithUUIDString:old.lastPathComponent.stringByDeletingPathExtension]&&[c[@"Name"] isKindOfClass:NSString.class])requested=c[@"Name"];
    NSURL *destination=old;
    if(NameValid(requested)&&![requested isEqual:old.lastPathComponent.stringByDeletingPathExtension])destination=NewPackageURL(old.URLByDeletingLastPathComponent,requested);
    BOOL moved=![destination isEqual:old];
    if(moved&&![NSFileManager.defaultManager moveItemAtURL:old toURL:destination error:error])return NO;
    BOOL needsSave=pending!=nil||c[@"Name"]!=nil||![c isEqualToDictionary:fresh.configuration];
    [c removeObjectForKey:@"Name"];
    if(needsSave&&!Save(c,[destination URLByAppendingPathComponent:@"Machine.plist"],error)) {
        if(moved)[NSFileManager.defaultManager moveItemAtURL:destination toURL:old error:nil];return NO;
    }
    _URL=destination;_configuration=[c copy];
    if(moved)RelocatedPackage(old,destination,c[@"Identifier"]);
    if(pending&&![NSFileManager.defaultManager removeItemAtURL:[destination URLByAppendingPathComponent:@"State/PendingConfiguration.plist"] error:error])return NO;
    return YES;
    } @finally {close(edit);flock(fd,LOCK_UN);close(fd);}
}
- (BOOL)claimAutomaticInstallationWithGuestReport:(NSDictionary *)report error:(NSError **)error {
    if(!VIMIsModernGuest(self.guest)||
       ![self.configuration[@"InstallState"] isEqual:@"installing"]||
       !self.configuration[@"InstallerMedia"]||
       ![report[@"Guest"] isEqual:self.guest]||![report[@"InstalledSystemCandidate"] isEqual:@YES]||
       ![report[@"DesktopRunning"] isEqual:@YES]||
       ![report[@"LiveRoot"] isEqual:@YES]||![report[@"KernelMatchesSystem"] isEqual:@YES])return NO;
    for(NSString *key in @[@"VolumeUUID",@"BootSessionUUID",@"ProductBuildVersion"])
        if(![report[key] isKindOfClass:NSString.class]||![report[key] length])return NO;
    NSFileManager *fm=NSFileManager.defaultManager;
    for(NSString *name in @[@"GuestPreparation.plist",@"GuestInstallation.plist",@"AutomaticInstallation.plist"])
        if([fm fileExistsAtPath:[self.URL URLByAppendingPathComponent:[@"State" stringByAppendingPathComponent:name]].path])return NO;
    NSDictionary *owner=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"Installation/Ownership.plist"]];
    if(![owner[@"FormatVersion"] isEqual:@1]||![owner[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]]||
       ![owner[@"Media"] isEqual:self.configuration[@"InstallerMedia"]])return NO;
    NSDictionary *claim=@{@"FormatVersion":@1,@"MachineIdentifier":self.configuration[@"Identifier"],
        @"Phase":@"claimed",@"GuestReport":report,@"StartedAt":NSDate.date};
    NSData *data=[NSPropertyListSerialization dataWithPropertyList:claim format:NSPropertyListBinaryFormat_v1_0 options:0 error:error];
    return data&&[data writeToURL:[self.URL URLByAppendingPathComponent:@"State/AutomaticInstallation.plist"]
        options:NSDataWritingWithoutOverwriting error:error];
}
- (BOOL)claimAutomaticUpdateRepairWithGuestReport:(NSDictionary *)report error:(NSError **)error {
    return [self authorizeUpdateRepair:report claim:YES error:error];
}
- (BOOL)canRepairUpdatedSystemWithGuestReport:(NSDictionary *)report error:(NSError **)error {
    return [self authorizeUpdateRepair:report claim:NO error:error];
}
- (BOOL)authorizeUpdateRepair:(NSDictionary *)report claim:(BOOL)claim error:(NSError **)error {
    if(!Supported(self.guest)||![report[@"Guest"] isEqual:self.guest]||
       ![report[@"InstalledSystemCandidate"] isEqual:@YES]||
       ![report[@"LiveRoot"] isEqual:@YES]||![report[@"KernelMatchesSystem"] isEqual:@YES])return NO;
    for(NSString *key in @[@"VolumeUUID",@"BootSessionUUID",@"ProductBuildVersion"])
        if(![report[key] isKindOfClass:NSString.class]||![report[key] length])return NO;
    // Unlike initial installation, repair must not require Finder: an update
    // may replace the very driver/framework that permits WindowServer to run.
    // The prior verified transaction, same-volume/new-build checks and exclusive
    // once-per-build claim below remain mandatory before authorizing any write.
    NSString *build=report[@"ProductBuildVersion"];
    // Build identifiers are used only as receipt filenames, never as commands.
    // Refuse paths or malformed evidence rather than normalizing two builds to
    // the same claim. The guest status tool separately recognizes OS families.
    NSCharacterSet *buildCharacters=[NSCharacterSet characterSetWithCharactersInString:@"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-_"];
    if(build.length>128||[build hasPrefix:@"."]||[build rangeOfCharacterFromSet:buildCharacters.invertedSet].location!=NSNotFound)return NO;
    int lock=ConfigurationLock(self.URL,error);if(lock<0)return NO;
    @try {
        NSURL *journal=[self.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"];
        NSDictionary *state=[NSDictionary dictionaryWithContentsOfURL:journal];
        NSString *identity=state[@"TransactionID"];
        NSDictionary *verified=state[@"PostBootVerification"]?:state[@"PreviousPostBootVerification"];
        // A read-only reconciliation after an update can already have reported
        // an old-build verification failure. Retain the last proven success;
        // never treat an unverified/interrupted new write as permission to
        // retry. A failed read of a completed *old-build* transaction is
        // different: the retained Metal proof, ID, disk and build must agree.
        if(!VIMVerifiedInstallationSuperseded(state,report)) {
            if(state||[NSFileManager.defaultManager fileExistsAtPath:journal.path])return NO;
            verified=[self verifiedHostAssemblyGraphics];identity=verified[@"MachineIdentifier"];
            if(!verified||[build isEqual:verified[@"ProductBuildVersion"]]||
               ![report[@"VolumeUUID"] isEqual:verified[@"VolumeUUID"]]||
               [report[@"BootSessionUUID"] isEqual:verified[@"BootSessionUUID"]])return NO;
        }
        NSString *previous=verified[@"ProductBuildVersion"];
        if(!claim)return YES;
        NSURL *directory=[self.URL URLByAppendingPathComponent:@"State/UpdateRepairs" isDirectory:YES];
        if(mkdir(directory.fileSystemRepresentation,0700)&&errno!=EEXIST)
            return Fail(error,VIMLocalized(@"ui.the-macos-update-s-graphics-setup-record-could-not-be-saved-make", @"The macOS update’s graphics setup record could not be saved. Make sure the library drive is connected and writable, then restart the virtual Mac."));
        struct stat info;
        if(lstat(directory.fileSystemRepresentation,&info)||!S_ISDIR(info.st_mode))
            return Fail(error,VIMLocalized(@"ui.the-macos-update-repair-records-folder-is-not-a-regular-folder-no", @"The macOS update repair records folder is not a regular folder. No automatic repair was started."));
        NSURL *claim=[directory URLByAppendingPathComponent:[build stringByAppendingPathExtension:@"plist"]];
        NSDictionary *record=@{@"FormatVersion":@1,@"MachineIdentifier":self.configuration[@"Identifier"],
            @"Phase":@"claimed",@"PreviousTransactionID":identity,@"PreviousBuild":previous,
            @"GuestReport":report,@"StartedAt":NSDate.date};
        NSData *data=[NSPropertyListSerialization dataWithPropertyList:record format:NSPropertyListBinaryFormat_v1_0 options:0 error:error];
        NSError *writeError=nil;
        if(data&&[data writeToURL:claim options:NSDataWritingWithoutOverwriting error:&writeError])return YES;
        // Recover only a pre-dispatch failure. For a host-assembled Mac the
        // verified original has no installation journal; preparation must
        // also not have started. A dispatched apply creates its own journal
        // before sending a guest command and must be reconciled, not replayed.
        if(writeError.code==NSFileWriteFileExistsError&&[writeError.domain isEqual:NSCocoaErrorDomain]) {
            NSDictionary *saved=[NSDictionary dictionaryWithContentsOfURL:claim];
            NSURL *preparation=[journal.URLByDeletingLastPathComponent URLByAppendingPathComponent:@"GuestPreparation.plist"];
            struct stat evidence;
            BOOL noPreparationOrApply=!state&&lstat(journal.fileSystemRepresentation,&evidence)&&errno==ENOENT&&
                lstat(preparation.fileSystemRepresentation,&evidence)&&errno==ENOENT;
            BOOL failedPriorRead=[state[@"Phase"] isEqual:@"outcome-unknown"]&&
                [state[@"ReconciliationError"] isKindOfClass:NSString.class]&&[state[@"ReconciliationError"] length]>0;
            BOOL recover=(noPreparationOrApply||failedPriorRead)&&
                [saved[@"FormatVersion"] isEqual:@1]&&[saved[@"Phase"] isEqual:@"claimed"]&&
                [saved[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]]&&
                [saved[@"PreviousTransactionID"] isEqual:identity]&&[saved[@"PreviousBuild"] isEqual:previous]&&
                [saved[@"GuestReport"][@"VolumeUUID"] isEqual:report[@"VolumeUUID"]]&&
                [saved[@"GuestReport"][@"ProductBuildVersion"] isEqual:build];
            if(!recover)return NO;
            NSMutableDictionary *recovery=[saved mutableCopy];
            recovery[@"Phase"]=@"preflight-recovered";recovery[@"RecoveredAt"]=NSDate.date;
            recovery[@"RecoveryGuestReport"]=report;
            // A separate durable transition bounds this migration to once,
            // even if preparation subsequently fails or the app restarts.
            return Save(recovery,claim,error);
        }
        if(error&&writeError)*error=writeError;return NO;
    } @finally {close(lock);}
}
- (BOOL)retryInstallerCleanup:(NSError **)error {
    if(self.preMetalGuest)return [self retryOpenGLInstallerCleanup:error];
    NSDictionary *pending=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/Install.plist"]];
    if(![pending[@"Phase"] isEqual:@"cleanup-pending"]) {
        // Verification is durable, but the session's completionGuestReport is
        // not. Recover it after an app restart/close instead of indefinitely
        // retaining the installer when the original session no longer exists.
        NSDictionary *installation=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"]];
        if(!self.configuration[@"InstallerMedia"]||![installation[@"Phase"] isEqual:@"graphics-verified"])return YES;
        NSDictionary *observed=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/GuestStatus.plist"]];
        NSDictionary *report=observed[@"Report"];
        if(![report isKindOfClass:NSDictionary.class])return Fail(error,VIMLocalized(@"ui.saved-guest-status-is-unavailable-installer-media-was-retained", @"Saved guest status is unavailable. Installer media was retained."));
        // finishInstallation rechecks the transaction, boot, volume, guest,
        // ownership and stopped-session lock before changing any media.
        return [self finishInstallationWithGuestReport:report error:error];
    }
    if(![pending[@"Identifier"] isEqual:self.configuration[@"Identifier"]]||
       ![pending[@"GuestReport"] isKindOfClass:NSDictionary.class])
        return Fail(error,VIMLocalized(@"ui.saved-installer-cleanup-does-not-match-this-mac-media-was-retained", @"Saved installer cleanup does not match this Mac. Media was retained."));
    return [self finishInstallationWithGuestReport:pending[@"GuestReport"] error:error];
}
- (BOOL)validateOpenGLSetupReport:(NSDictionary *)report requirePixels:(BOOL)pixels error:(NSError **)error {
    NSDictionary *target=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/InstallationTarget.plist"]];
    NSDictionary *graphics=report[@"Graphics"];
    BOOL tiger=[self.guest isEqual:@"tiger"];
    if(!self.preMetalGuest||![report[@"OwnershipVerified"] isEqual:@YES]||
       ![report[@"KernelMatchesSystem"] isEqual:@YES]||(pixels&&![report[@"PixelChecksPassed"] isEqual:@YES])||
       ![report[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]]||
       ![report[@"VolumeUUID"] isEqual:target[@"VolumeUUID"]]||
       ![[NSUUID alloc] initWithUUIDString:report[@"BootSessionUUID"]?:@""]||
       ![graphics[@"ProductBuildVersion"] isEqual:report[@"ProductBuildVersion"]]||
       ![graphics[@"Phase"] isEqual:@"installed"]||
       (tiger&&![report[@"GraphicsFilesVerified"] isEqual:@YES]))
        return Fail(error,VIMLocalized(@"ui.matching-installed-system-and-accelerated-graphics-evidence-is-required-the-installer-was", @"Matching installed-system and accelerated graphics evidence is required. The installer was retained."));
    return YES;
}
- (BOOL)prepareOpenGLRestartWithReport:(NSDictionary *)report error:(NSError **)error {
    // New graphics/GA files may not be loaded by this boot's WindowServer.
    // Restart is authorized by verified installed files/identity, not a fake
    // pixel result. Actual accelerated pixels are mandatory for completion.
    if(![self validateOpenGLSetupReport:report requirePixels:NO error:error])return NO;
    int lock=ConfigurationLock(self.URL,error);if(lock<0)return NO;
    @try {
        NSDictionary *current=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"Machine.plist"]];
        if(![current[@"Identifier"] isEqual:self.configuration[@"Identifier"]])return Fail(error,VIMLocalized(@"ui.this-mac-s-configuration-changed-setup-was-not-restarted", @"This Mac’s configuration changed. Setup was not restarted."));
        NSDictionary *owner=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"Installation/Ownership.plist"]];
        if(current[@"InstallerMedia"]&&(![owner[@"MachineIdentifier"] isEqual:current[@"Identifier"]]||
            ![owner[@"Media"] isEqual:current[@"InstallerMedia"]]))return Fail(error,VIMLocalized(@"ui.installer-ownership-could-not-be-confirmed-it-was-not-detached", @"Installer ownership could not be confirmed. It was not detached."));
        NSURL *restart=[self.URL URLByAppendingPathComponent:@"State/LegacySetupRestart.plist"];
        if(!Save(@{@"FormatVersion":@1,@"MachineIdentifier":current[@"Identifier"],@"FromBootSessionUUID":report[@"BootSessionUUID"],
            @"GuestReport":report,@"RequestState":@"prepared"},restart,error))return NO;
        NSMutableDictionary *config=[current mutableCopy];
        [config removeObjectsForKeys:@[@"InstallerMedia",@"InstallerMediaKind",@"InstallerMediaShared"]];
        config[@"InstallState"]=@"patching";
        if(!Save(config,[self.URL URLByAppendingPathComponent:@"Machine.plist"],error))return NO;
        _configuration=[config copy];return YES;
    } @finally {close(lock);}
}
- (BOOL)recordOpenGLRestartAcknowledged:(NSError **)error {
    int lock=ConfigurationLock(self.URL,error);if(lock<0)return NO;
    @try {
        NSURL *path=[self.URL URLByAppendingPathComponent:@"State/LegacySetupRestart.plist"];
        NSMutableDictionary *state=[[NSDictionary dictionaryWithContentsOfURL:path] mutableCopy];
        if(![state[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]])return Fail(error,VIMLocalized(@"ui.the-restart-record-no-longer-matches-this-mac", @"The restart record no longer matches this Mac."));
        state[@"RequestState"]=@"acknowledged";return Save(state,path,error);
    } @finally {close(lock);}
}
- (BOOL)finishOpenGLSetupWithReport:(NSDictionary *)report error:(NSError **)error {
    if(![self validateOpenGLSetupReport:report requirePixels:YES error:error]||![report[@"DesktopRunning"] isEqual:@YES])return NO;
    NSDictionary *profile=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/AutomaticSetup.plist"]];
    if([profile[@"Enabled"] boolValue]&&![report[@"Account"][@"Phase"] isEqual:@"complete"])
        return Fail(error,VIMLocalized(@"ui.the-first-login-handoff-has-not-completed-its-recovery-records-were-retained", @"The first-login handoff has not completed. Its recovery records were retained."));
    int lock=ConfigurationLock(self.URL,error);if(lock<0)return NO;
    @try {
        NSDictionary *current=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"Machine.plist"]];
        if(![current[@"Identifier"] isEqual:self.configuration[@"Identifier"]]||current[@"InstallerMedia"])
            return Fail(error,VIMLocalized(@"ui.restart-this-mac-without-its-installer-before-completing-setup", @"Restart this Mac without its installer before completing setup."));
        NSDictionary *receipt=@{@"FormatVersion":@1,@"Phase":@"graphics-verified",@"Guest":self.guest,
            @"MachineIdentifier":current[@"Identifier"],@"GuestReport":report,@"VerifiedAt":NSDate.date};
        if(!Save(receipt,[self.URL URLByAppendingPathComponent:@"State/LegacyGuestInstallation.plist"],error))return NO;
        NSMutableDictionary *config=[current mutableCopy];config[@"InstallState"]=@"installed";
        if(!Save(config,[self.URL URLByAppendingPathComponent:@"Machine.plist"],error))return NO;
        _configuration=[config copy];
        // Completion no longer needs a host-side cleartext setup credential.
        // Retire it now, not only after the VM is eventually shut down.
        if(profile[@"CredentialIdentifier"]&&![VIMAutomaticSetup removePasswordForIdentifier:profile[@"CredentialIdentifier"] error:error])return NO;
        [self retireVerifiedHostInstallDownload];
        return YES;
    } @finally {close(lock);}
}
- (void)retireVerifiedHostInstallDownload {
    if([NSUserDefaults.standardUserDefaults boolForKey:@"VIMKeepInstallers"])return;
    NSDictionary *assembly=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/HostAssembly.plist"]];
    if(![assembly[@"MachineIdentifier"] isEqual:self.configuration[@"Identifier"]])return;
    NSArray *keys=[assembly[@"InstallerDownloadKeys"] isKindOfClass:NSArray.class]?assembly[@"InstallerDownloadKeys"]:
        (assembly[@"InstallerDownloadKey"]?@[assembly[@"InstallerDownloadKey"]]:@[]);
    if(!keys.count)return;
    NSURL *library=[VIMLibraryLocation rootURLForLibrary:self.URL.URLByDeletingLastPathComponent];
    NSURL *downloads=[library URLByAppendingPathComponent:@"Downloads" isDirectory:YES];
    struct stat st;
    if(lstat(downloads.fileSystemRepresentation,&st)||!S_ISDIR(st.st_mode))return;
    // The download manager's existing lock and completion-record checks
    // ensure that the app only removes its own fully cached media.
    NSMutableDictionary *files=[NSMutableDictionary dictionary];
    for(NSString *key in keys)if([key isKindOfClass:NSString.class]&&
        [key rangeOfString:@"^[0-9a-f]{64}$" options:NSRegularExpressionSearch].location!=NSNotFound)
        files[key]=[[downloads URLByAppendingPathComponent:key isDirectory:YES] URLByAppendingPathComponent:@"Payload.pkg"];
    [VIMInstallerAssembly retireCompletedDownloads:files];
}
- (BOOL)retryOpenGLInstallerCleanup:(NSError **)error {
    NSDictionary *finished=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/Install.plist"]];
    if([finished[@"Phase"] isEqual:@"complete"]&&[finished[@"Identifier"] isEqual:self.configuration[@"Identifier"]])return YES;
    NSDictionary *receipt=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/LegacyGuestInstallation.plist"]];
    if(![receipt[@"Phase"] isEqual:@"graphics-verified"])return YES;
    // Called before session acquisition or after QEMU exit, never on a live
    // optical backend. Use the same lifetime lock as modern cleanup.
    int fd=open([[self.URL URLByAppendingPathComponent:@"State/Session.lock"] fileSystemRepresentation],O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0||flock(fd,LOCK_EX|LOCK_NB)){if(fd>=0)close(fd);return Fail(error,VIMLocalized(@"ui.shut-down-this-mac-before-retiring-its-installer-files", @"Shut down this Mac before retiring its installer files."));}
    @try {
        VIMMachine *fresh=[VIMMachine loadURL:self.URL error:error];if(!fresh)return NO;
        if(fresh.configuration[@"InstallerMedia"]||![fresh.configuration[@"InstallState"] isEqual:@"installed"]||
           ![receipt[@"MachineIdentifier"] isEqual:fresh.configuration[@"Identifier"]])return Fail(error,VIMLocalized(@"ui.installer-cleanup-is-not-yet-authorized-for-this-mac", @"Installer cleanup is not yet authorized for this Mac."));
        NSDictionary *owner=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"Installation/Ownership.plist"]];
        if(!owner){[fresh retireVerifiedHostInstallDownload];return YES;}
        if(![owner[@"MachineIdentifier"] isEqual:fresh.configuration[@"Identifier"]])return Fail(error,VIMLocalized(@"ui.installer-ownership-changed-its-files-were-retained", @"Installer ownership changed. Its files were retained."));
        BOOL removed=RemovePreparedMedia(owner[@"Media"],self.URL);
        NSDictionary *profile=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/AutomaticSetup.plist"]];
        if(profile[@"CredentialIdentifier"]&&![VIMAutomaticSetup removePasswordForIdentifier:profile[@"CredentialIdentifier"] error:error])return NO;
        return Save(@{@"Phase":@"complete",@"Identifier":fresh.configuration[@"Identifier"],@"InstallerDetached":@YES,
            @"SharedMediaRetained":@(!removed),@"CompletedAt":NSDate.date},[self.URL URLByAppendingPathComponent:@"State/Install.plist"],error);
    } @finally {close(fd);}
}
- (BOOL)finishInstallationWithGuestReport:(NSDictionary *)report error:(NSError **)error {
    NSURL *lock=[self.URL URLByAppendingPathComponent:@"State/Session.lock"];
    int fd=open(lock.fileSystemRepresentation,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    struct stat info;
    if(fd<0||fstat(fd,&info)||!S_ISREG(info.st_mode)||info.st_nlink!=1||flock(fd,LOCK_EX|LOCK_NB)) {
        if(fd>=0)close(fd);return Fail(error,VIMLocalized(@"ui.shut-down-this-mac-before-finishing-installer-cleanup", @"Shut down this Mac before finishing installer cleanup."));
    }
    @try {
        VIMMachine *fresh=[VIMMachine loadURL:self.URL error:error];if(!fresh)return NO;
        NSDictionary *state=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"]];
        NSDictionary *verified=state[@"PostBootVerification"];
        if(![state[@"Phase"] isEqual:@"graphics-verified"]||
           ![verified[@"TransactionID"] isEqual:state[@"TransactionID"]]||
           ![verified[@"VerifiedAfterReboot"] isEqual:@YES]||![verified[@"MetalCommandVerified"] isEqual:@YES]||
           ![report[@"InstalledSystemCandidate"] isEqual:@YES]||![report[@"LiveRoot"] isEqual:@YES]||
           ![report[@"KernelMatchesSystem"] isEqual:@YES]||![report[@"Guest"] isEqual:fresh.guest]||
           ![report[@"VolumeUUID"] isEqual:verified[@"VolumeUUID"]]||
           ![report[@"BootSessionUUID"] isKindOfClass:NSString.class]||![report[@"BootSessionUUID"] length]||
           // A verified installation survives ordinary later reboots. The
           // transaction/volume/build and actual Metal proof must still match;
           // requiring the original verification boot stranded installer media.
           ![verified[@"BootSessionUUID"] isKindOfClass:NSString.class]||![verified[@"BootSessionUUID"] length]||
           ![report[@"ProductBuildVersion"] isEqual:verified[@"ProductBuildVersion"]])
            return Fail(error,VIMLocalized(@"ui.matching-completed-guest-installation-and-graphics-verification-are-required-media-was-retained", @"Matching completed guest installation and graphics verification are required. Media was retained."));
        NSURL *media=[self.URL URLByAppendingPathComponent:@"Installation/Installer.iso"];
        NSDictionary *owner=[NSDictionary dictionaryWithContentsOfURL:[self.URL URLByAppendingPathComponent:@"Installation/Ownership.plist"]];
        // Shared library media belongs to the download cache, not this VM. Detach
        // it after verification, but never delete another VM's or user's ISO.
        if([fresh.configuration[@"InstallerMediaShared"] isEqual:@YES]) {
            if(![owner[@"MachineIdentifier"] isEqual:fresh.configuration[@"Identifier"]]||
               ![owner[@"Media"] isEqual:fresh.configuration[@"InstallerMedia"]])return Fail(error,VIMLocalized(@"ui.installer-reference-does-not-match-its-record", @"Installer reference does not match its record."));
            NSMutableDictionary *config=[fresh.configuration mutableCopy];
            [config removeObjectsForKeys:@[@"InstallerMedia",@"InstallerMediaKind",@"InstallerMediaShared"]];
            config[@"InstallState"]=@"installed";
            if(!Save(config,[self.URL URLByAppendingPathComponent:@"Machine.plist"],error))return NO;
            _configuration=[config copy];
            BOOL removed=RemovePreparedMedia(fresh.configuration[@"InstallerMedia"],self.URL);
            return Save(@{@"Phase":@"complete",@"Identifier":config[@"Identifier"],@"InstallerDetached":@YES,
                @"SharedMediaRetained":@(!removed),@"CompletedAt":NSDate.date},[self.URL URLByAppendingPathComponent:@"State/Install.plist"],error);
        }
        if(![owner[@"FormatVersion"] isEqual:@1]||![owner[@"MachineIdentifier"] isEqual:fresh.configuration[@"Identifier"]]||
           ![owner[@"Media"] isEqual:@"Installation/Installer.iso"]||
           (fresh.configuration[@"InstallerMedia"]&&![fresh.configuration[@"InstallerMedia"] isEqual:owner[@"Media"]]))
            return Fail(error,VIMLocalized(@"ui.installer-ownership-could-not-be-established-media-was-retained", @"Installer ownership could not be established. Media was retained."));
        // Never follow a relocated Installation directory or delete a linked file.
        if(![media.URLByResolvingSymlinksInPath.path isEqual:media.path])
            return Fail(error,VIMLocalized(@"ui.installer-media-has-been-relocated-automatic-cleanup-is-unavailable", @"Installer media has been relocated. Automatic cleanup is unavailable."));
        BOOL exists=lstat(media.fileSystemRepresentation,&info)==0;
        if(!exists&&errno!=ENOENT)return Fail(error,VIMLocalized(@"ui.cannot-inspect-installer-media", @"Cannot inspect installer media."));
        if(exists&&(!S_ISREG(info.st_mode)||info.st_nlink!=1||info.st_size<=0||
                    (uint64_t)info.st_size!=[owner[@"Size"] unsignedLongLongValue]))
            return Fail(error,VIMLocalized(@"ui.installer-media-no-longer-matches-its-ownership-record", @"Installer media no longer matches its ownership record."));
        NSFileManager *fm=NSFileManager.defaultManager;
        for(NSString *key in @[@"BootMedia",@"Disk",@"Firmware",@"NVRAM"])
            if([[[self.URL URLByAppendingPathComponent:fresh.configuration[key]] URLByResolvingSymlinksInPath].path isEqual:media.path])
                return Fail(error,VIMLocalized(@"ui.installer-media-is-still-used-by-another-device-in-this-mac", @"Installer media is still used by another device in this Mac."));
        NSArray *siblings=[fm contentsOfDirectoryAtURL:self.URL.URLByDeletingLastPathComponent includingPropertiesForKeys:nil options:0 error:error];
        if(!siblings)return NO;
        for(NSURL *sibling in siblings) {
            if(![sibling.pathExtension isEqual:@"vintelmac"]||[sibling.URLByResolvingSymlinksInPath.path isEqual:self.URL.path])continue;
            NSDictionary *config=[NSDictionary dictionaryWithContentsOfURL:[sibling URLByAppendingPathComponent:@"Machine.plist"]];
            if(!config)return Fail(error,VIMLocalized(@"ui.another-mac-s-configuration-could-not-be-checked-media-was-retained", @"Another Mac's configuration could not be checked. Media was retained."));
            for(NSString *key in @[@"InstallerMedia",@"BootMedia",@"Disk",@"Firmware",@"NVRAM"]) {
                NSString *relative=config[key];if(![relative isKindOfClass:NSString.class])continue;
                NSURL *reference=[sibling URLByAppendingPathComponent:relative].URLByResolvingSymlinksInPath;
                if([reference.path isEqual:media.path])return Fail(error,VIMLocalized(@"ui.another-mac-still-references-this-installer", @"Another Mac still references this installer."));
            }
        }
        NSMutableDictionary *config=[fresh.configuration mutableCopy];
        [config removeObjectForKey:@"InstallerMedia"];[config removeObjectForKey:@"InstallerMediaKind"];config[@"InstallState"]=@"installed";
        // Persist the validated evidence before retiring routing. A deletion or
        // final journal failure can then be retried after app/process restart.
        if(!Save(@{@"Phase":@"cleanup-pending",@"Identifier":config[@"Identifier"],
            @"TransactionID":verified[@"TransactionID"],@"GuestReport":report,@"UpdatedAt":NSDate.date},
            [self.URL URLByAppendingPathComponent:@"State/Install.plist"],error))return NO;
        // Config first: a crash can leave surplus media, never a dangling boot
        // reference. A subsequent call can finish the same cleanup idempotently.
        if(!Save(config,[self.URL URLByAppendingPathComponent:@"Machine.plist"],error))return NO;
        _configuration=[config copy];
        BOOL keep=[NSUserDefaults.standardUserDefaults boolForKey:@"VIMKeepInstallers"];
        if(exists&&!keep&&![fm removeItemAtURL:media error:error])return NO;
        return Save(@{@"Phase":@"complete",@"Identifier":config[@"Identifier"],
            @"TransactionID":verified[@"TransactionID"],@"InstallerMediaRemoved":@(!keep),@"CompletedAt":NSDate.date},
            [self.URL URLByAppendingPathComponent:@"State/Install.plist"],error);
    } @finally {flock(fd,LOCK_UN);close(fd);}
}
+ (instancetype)importDisk:(NSURL *)disk guest:(NSString *)guest name:(NSString *)name
    library:(NSURL *)library firmware:(NSURL *)firmware nvram:(NSURL *)nvram
    bootMedia:(NSURL *)bootMedia qemuImage:(NSURL *)qemuImage error:(NSError **)error {
    if (!Supported(guest) || !NameValid(name)) { Fail(error, VIMLocalized(@"ui.unsupported-guest-or-invalid-name", @"Unsupported guest or invalid name.")); return nil; }
    NSFileManager *fm = NSFileManager.defaultManager;
    library=[VIMLibraryLocation machinesURLForLibrary:library];
    if(![fm createDirectoryAtURL:library withIntermediateDirectories:YES attributes:nil error:error])return nil;
    for (NSURL *input in @[disk, firmware, nvram, bootMedia, qemuImage]) {
        NSNumber *regular = nil;
        if (!input.isFileURL || ![input getResourceValue:&regular forKey:NSURLIsRegularFileKey error:error] || !regular.boolValue) return nil;
    }
    NSString *identifier = NSUUID.UUID.UUIDString;
    NSURL *stage = [library URLByAppendingPathComponent:[NSString stringWithFormat:@".%@.importing", identifier]];
    NSURL *destination = NewPackageURL(library,name);
    name=destination.lastPathComponent.stringByDeletingPathExtension;
    if (![fm createDirectoryAtURL:stage withIntermediateDirectories:NO attributes:nil error:error]) return nil;
    // Import is a snapshot copy: qemu-img reads/locks the entire source chain.
    // Never use -U (force-share), rebase originals, or copy a live writable disk.
    NSURL *info = [stage URLByAppendingPathComponent:@"SourceDisk.json"];
    if (!Run(qemuImage, @[@"info", @"--output=json", disk.path], info, error)) return nil;
    NSData *infoData = [NSData dataWithContentsOfURL:info];
    NSDictionary *metadata = infoData ? [NSJSONSerialization JSONObjectWithData:infoData options:0 error:error] : nil;
    if (![metadata isKindOfClass:NSDictionary.class] || ![metadata[@"format"] isEqual:@"qcow2"] ||
        ![metadata[@"virtual-size"] isKindOfClass:NSNumber.class]) { Fail(error, VIMLocalized(@"ui.import-requires-a-valid-qcow2-disk", @"Import requires a valid QCOW2 disk.")); return nil; }
    NSDictionary *space = [fm attributesOfFileSystemForPath:library.path error:error];
    // Conservative worst-case admission; sparse output usually uses much less.
    unsigned long long required = [metadata[@"virtual-size"] unsignedLongLongValue];
    unsigned long long free = [space[NSFileSystemFreeSize] unsignedLongLongValue];
    if (!required || free < required || free - required < (2ULL << 30)) { Fail(error, VIMLocalized(@"ui.the-selected-library-needs-more-free-space-for-a-safe-import", @"The selected library needs more free space for a safe import.")); return nil; }
    for (NSString *directory in @[@"Disks", @"Firmware", @"Logs", @"State"])
        if (![fm createDirectoryAtURL:[stage URLByAppendingPathComponent:directory] withIntermediateDirectories:NO attributes:nil error:error]) return nil;
    NSDictionary *journal = @{@"Phase":@"importing", @"Source":disk.path, @"Identifier":identifier};
    if (!Save(journal, [stage URLByAppendingPathComponent:@"State/Import.plist"], error)) return nil;
    NSURL *target = [stage URLByAppendingPathComponent:@"Disks/System.qcow2"];
    if (!Run(qemuImage, @[@"convert", @"-p", @"-f", @"qcow2", @"-O", @"qcow2", disk.path, target.path],
        [stage URLByAppendingPathComponent:@"Logs/Import.log"], error)) return nil;
    if (!Run(qemuImage, @[@"info", @"--output=json", target.path], [stage URLByAppendingPathComponent:@"Disk.json"], error)) return nil;
    NSDictionary *result = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfURL:[stage URLByAppendingPathComponent:@"Disk.json"]]
        options:0 error:error];
    if (![result isKindOfClass:NSDictionary.class] || result[@"backing-filename"] ||
        ![result[@"virtual-size"] isEqual:metadata[@"virtual-size"]]) { Fail(error, VIMLocalized(@"ui.the-imported-disk-did-not-pass-the-independence-check", @"The imported disk did not pass the independence check.")); return nil; }
    NSArray *sources = @[firmware, nvram, bootMedia];
    BOOL efiDisk=EFIDisk(bootMedia);
    NSArray *paths = @[@"Firmware/CODE.fd", @"Firmware/NVRAM.fd", efiDisk?@"Firmware/EFI.img":@"Firmware/OpenCore.iso"];
    for (NSUInteger i = 1; i < 2; i++)
        if (![fm copyItemAtURL:[sources[i] URLByResolvingSymlinksInPath] toURL:[stage URLByAppendingPathComponent:paths[i]] error:error]) return nil;
    NSDictionary *c = VIMNetworkConfigurationWithDefaults(@{@"FormatVersion":@1, @"Identifier":identifier, @"Guest":guest,
        @"Disk":@"Disks/System.qcow2", @"Firmware":paths[0], @"NVRAM":paths[1], @"BootMedia":paths[2],
        @"BootMediaKind":efiDisk?@"efi-disk":@"legacy-opencore-iso", @"CPUCount":@4, @"MemoryMiB":@4096,
        @"FirmwareSource":@"application", @"InstallState":@"imported-prepared", @"ImportedFrom":disk.path},library,destination);
    if(!c){Fail(error,VIMLocalized(@"ui.no-local-connection-ports-are-available-close-unused-virtual-macs-or-network", @"No local connection ports are available. Close unused virtual Macs or network services, then try again."));return nil;}
    if (!Save(c, [stage URLByAppendingPathComponent:@"Machine.plist"], error) ||
        !Save(@{@"Phase":@"complete", @"Source":disk.path}, [stage URLByAppendingPathComponent:@"State/Import.plist"], error) ||
        !PublishPreparedPackage(stage,destination,error)) return nil;
    return [self loadURL:destination error:error];
}
+ (instancetype)createGuest:(NSString *)guest name:(NSString *)name diskGiB:(NSUInteger)diskGiB
    library:(NSURL *)library firmware:(NSURL *)firmware nvram:(NSURL *)nvram
    bootMedia:(NSURL *)bootMedia installer:(NSURL *)installer qemuImage:(NSURL *)qemuImage error:(NSError **)error {
    NSUInteger minDisk=VIMMinimumDiskGiBForGuest(guest);
    if(!Supported(guest)||!NameValid(name)||diskGiB<minDisk||diskGiB>2048||!library.isFileURL) {
        Fail(error,[NSString stringWithFormat:VIMLocalized(@"ui.choose-a-supported-macos-version-a-name-and-a-disk-size-minimum", @"Choose a supported macOS version, a name, and a disk size from %lu to 2048 GB."),(unsigned long)minDisk]);return nil;
    }
    NSFileManager *fm=NSFileManager.defaultManager;
    library=[VIMLibraryLocation machinesURLForLibrary:library];
    if(![fm createDirectoryAtURL:library withIntermediateDirectories:YES attributes:nil error:error])return nil;
    for(NSURL *input in @[firmware,nvram,bootMedia,installer,qemuImage]) {
        NSNumber *regular=nil;
        // Bundled per-OS firmware paths intentionally alias the shared image.
        // Validate the actual file, just as copying and runtime lookup do;
        // NSURLIsRegularFileKey on the alias itself reports a symbolic link.
        if(!input.isFileURL||![input.URLByResolvingSymlinksInPath getResourceValue:&regular forKey:NSURLIsRegularFileKey error:error]||!regular.boolValue) {
            Fail(error,VIMLocalized(@"ui.a-required-firmware-installer-or-disk-tool-file-is-missing", @"A required firmware, installer, or disk tool file is missing."));return nil;
        }
    }
    NSDictionary *attributes=[fm attributesOfItemAtPath:installer.path error:error];
    NSDictionary *space=[fm attributesOfFileSystemForPath:library.path error:error];
    if(!attributes||!space)return nil;
    uint64_t imageSize=[attributes[NSFileSize] unsignedLongLongValue];
    uint64_t free=[space[NSFileSystemFreeSize] unsignedLongLongValue];
    // Installer media is shared in place, not copied into every VM. The disk
    // is sparse: require room for an installed system, not its full capacity.
    uint64_t guestBudget=VIMRequiredFreeSpaceGiBForGuest(guest,NO,NO,YES,YES,NO);
    uint64_t diskSize=MIN((uint64_t)diskGiB,guestBudget)<<30;
    if(!imageSize||free<diskSize+(1ULL<<30)) {
        Fail(error,VIMLocalized(@"ui.the-library-needs-enough-free-space-for-the-requested-disk", @"The library needs enough free space for the requested disk."));return nil;
    }
    NSString *identifier=NSUUID.UUID.UUIDString;
    NSURL *stage=[library URLByAppendingPathComponent:[NSString stringWithFormat:@".%@.creating",identifier]];
    NSURL *destination=NewPackageURL(library,name);
    name=destination.lastPathComponent.stringByDeletingPathExtension;
    if(![fm createDirectoryAtURL:stage withIntermediateDirectories:NO attributes:nil error:error])return nil;
    for(NSString *folder in @[@"Disks",@"Firmware",@"State",@"Logs",@"Installation"])
        if(![fm createDirectoryAtURL:[stage URLByAppendingPathComponent:folder] withIntermediateDirectories:NO attributes:nil error:error])return nil;
    if(!Save(@{@"Phase":@"creating",@"Identifier":identifier},[stage URLByAppendingPathComponent:@"State/Install.plist"],error))return nil;
    BOOL tigerResearch=[guest isEqual:@"tiger"]&&OpenGLResearchEnabled();
    // The new-disk identity is needed by native unattended installation too,
    // independent of which graphics stack this release uses.
    if(!CreateFormattedDisk(stage,qemuImage,diskGiB,YES,VIMRequiresAPFSTarget(guest),error))return nil;
    NSArray *sources=@[firmware,nvram,bootMedia,installer];
    BOOL efiDisk=EFIDisk(bootMedia);
    NSArray *paths=@[@"Firmware/CODE.fd",@"Firmware/NVRAM.fd",efiDisk?@"Firmware/EFI.img":@"Firmware/OpenCore.iso",installer.URLByResolvingSymlinksInPath.path];
    for(NSUInteger i=tigerResearch?0:1;i<(tigerResearch?3:2);i++)
        if(![fm copyItemAtURL:[sources[i] URLByResolvingSymlinksInPath] toURL:[stage URLByAppendingPathComponent:paths[i]] error:error])return nil;
    // Ownership identity is distinct from BootMedia. Later cleanup must verify
    // it and authoritative guest completion; a desktop frame is not completion.
    if(!Save(@{@"FormatVersion":@1,@"MachineIdentifier":identifier,@"Media":paths[3],@"Size":@(imageSize)},
        [stage URLByAppendingPathComponent:@"Installation/Ownership.plist"],error))return nil;
    NSMutableDictionary *configuration=[VIMNetworkConfigurationWithDefaults(@{@"FormatVersion":@1,@"Identifier":identifier,@"Guest":guest,
        @"CPUCount":@4,@"MemoryMiB":@4096,@"Disk":@"Disks/System.qcow2",@"DiskGiB":@(diskGiB),
        @"Firmware":paths[0],@"NVRAM":paths[1],@"BootMedia":paths[2],@"BootMediaKind":efiDisk?@"efi-disk":@"legacy-opencore-iso",
        @"FirmwareSource":@"application",@"InstallerMediaShared":@YES,
        @"InstallerMedia":paths[3],@"InstallerMediaKind":EFIDisk(installer)?@"disk":@"optical",@"InstallState":@"installing"},library,destination) mutableCopy];
    if(!configuration){Fail(error,VIMLocalized(@"ui.no-local-connection-ports-are-available-close-unused-virtual-macs-or-network", @"No local connection ports are available. Close unused virtual Macs or network services, then try again."));return nil;}
    if(tigerResearch) {
        configuration[@"FirmwareSource"]=@"package";
    }
    if([guest isEqual:@"tiger"]) {
        configuration[@"LegacyDisplayAdapter"]=@"vmware";
        configuration[@"DisplayMode"]=@"scaled";
        configuration[@"PassthroughOpenGLEnabled"]=@NO;
    }
    if(VIMGuestUsesOpenGLDesktop(guest)) {
        configuration[@"LegacyDisplayAdapter"]=@"vmware";
        configuration[@"PassthroughOpenGLEnabled"]=@YES;
    }
    if(!Save(configuration,[stage URLByAppendingPathComponent:@"Machine.plist"],error)||
       !Save(@{@"Phase":@"awaiting-os-install",@"Identifier":identifier},[stage URLByAppendingPathComponent:@"State/Install.plist"],error)||
       !PublishPreparedPackage(stage,destination,error))return nil;
    return [self loadURL:destination error:error];
}
+ (instancetype)recoverHostInstallJob:(NSURL *)job library:(NSURL *)library guest:(NSString *)guest
    name:(NSString *)name cores:(NSUInteger)cores memoryMiB:(NSUInteger)memory error:(NSError **)error {
    if(error)*error=nil;
    NSURL *machines=[VIMLibraryLocation machinesURLForLibrary:library].URLByResolvingSymlinksInPath;
    NSString *prefix=@".host-install-",*folder=job.lastPathComponent;
    NSUUID *identifier=[folder hasPrefix:prefix]?[[NSUUID alloc] initWithUUIDString:[folder substringFromIndex:prefix.length]]:nil;
    if(!job.isFileURL||!library.isFileURL||!identifier||
       ![job.URLByDeletingLastPathComponent.URLByResolvingSymlinksInPath.path isEqual:machines.path]||
       !Supported(guest)||!NameValid(name)||cores<1||cores>64||memory<1024||memory>1048576) {
        Fail(error,VIMLocalized(@"vimmachine.the-saved-installation-job-or-hardware-settings-are-invalid", @"The saved installation job or hardware settings are invalid."));return nil;
    }
    struct stat info;
    if(lstat(job.fileSystemRepresentation,&info)) {
        if(errno!=ENOENT)Fail(error,VIMLocalized(@"vimmachine.the-previous-installation-could-not-be-checked-its-files", @"The previous installation could not be checked. Its files were kept."));
        return nil;
    }
    if(!S_ISDIR(info.st_mode)){Fail(error,VIMLocalized(@"vimmachine.the-saved-installation-folder-is-unavailable", @"The saved installation folder is unavailable."));return nil;}
    int owner=open([job URLByAppendingPathComponent:@".Worker.lock"].fileSystemRepresentation,
        O_CREAT|O_RDWR|O_NOFOLLOW|O_CLOEXEC,0600);
    if(owner<0||fstat(owner,&info)||!S_ISREG(info.st_mode)||info.st_nlink!=1||flock(owner,LOCK_EX|LOCK_NB)) {
        if(owner>=0)close(owner);
        Fail(error,VIMLocalized(@"viminstallerassembly.installation-is-still-finishing-in-the-background-try-again", @"Installation is still finishing in the background. Try again when it has finished."));return nil;
    }
    @try {
        if(![VIMInstallerAssembly recoverHostInstallInDirectory:job error:error])return nil;
        NSError *failure=nil;
        VIMMachine *machine=[self publishHostInstallJob:job library:library guest:guest name:name
            cores:cores memoryMiB:memory error:&failure];
        // Only absence is a normal fresh/retry route. A corrupt candidate,
        // busy publication or live worker must never become a second install.
        if(error&&!(failure.code==ENOENT&&[failure.domain isEqual:@"VirtualIntelMac.Machine"]))
            *error=failure;
        return machine;
    } @finally {close(owner);}
}
+ (instancetype)publishHostInstallJob:(NSURL *)job library:(NSURL *)library guest:(NSString *)guest
    name:(NSString *)name cores:(NSUInteger)cores memoryMiB:(NSUInteger)memory error:(NSError **)error {
    if(!Supported(guest)||!NameValid(name)||cores<1||cores>64||memory<1024||memory>1048576||!job.isFileURL||!library.isFileURL) {
        Fail(error,VIMLocalized(@"vimmachine.the-prepared-mac-s-name-guest-version-or-hardware", @"The prepared Mac’s name, guest version, or hardware settings are invalid."));return nil;
    }
    library=[VIMLibraryLocation machinesURLForLibrary:library].URLByResolvingSymlinksInPath;
    NSURL *parent=job.URLByDeletingLastPathComponent.URLByResolvingSymlinksInPath;
    NSString *prefix=@".host-install-",*folder=job.lastPathComponent;
    NSUUID *uuid=[folder hasPrefix:prefix]?[[NSUUID alloc] initWithUUIDString:[folder substringFromIndex:prefix.length]]:nil;
    if(!uuid||![parent.path isEqual:library.path]||!RegularDirectory(job)) {
        Fail(error,VIMLocalized(@"vimmachine.the-prepared-mac-isn-t-in-this-library-s", @"The prepared Mac isn’t in this library’s private installation folder."));return nil;
    }
    job=[library URLByAppendingPathComponent:folder isDirectory:YES];
    int fd=open([job URLByAppendingPathComponent:@".Publish.lock"].fileSystemRepresentation,O_CREAT|O_RDWR|O_NOFOLLOW|O_CLOEXEC,0600);
    struct stat lock;
    if(fd<0||fstat(fd,&lock)||!S_ISREG(lock.st_mode)||lock.st_nlink!=1||flock(fd,LOCK_EX|LOCK_NB)) {
        if(fd>=0)close(fd);Fail(error,VIMLocalized(@"vimmachine.this-mac-is-already-being-saved-wait-for-it", @"This Mac is already being saved. Wait for it to finish."));return nil;
    }
    @try {
        NSFileManager *fm=NSFileManager.defaultManager;
        NSURL *stage=[job URLByAppendingPathComponent:@"Prepared.vintelmac" isDirectory:YES];
        if(!RegularDirectory(stage)) {
            // Publication may have finished just before the UI could save
            // the result. The receipt follows the Mac even after a rename.
            for(NSURL *url in [fm contentsOfDirectoryAtURL:library includingPropertiesForKeys:nil
                options:NSDirectoryEnumerationSkipsHiddenFiles error:nil]) {
                if(![url.pathExtension isEqual:@"vintelmac"]||!RegularDirectory(url))continue;
                NSDictionary *receipt=[NSDictionary dictionaryWithContentsOfURL:[url URLByAppendingPathComponent:@"State/HostAssembly.plist"]];
                if(![receipt[@"CreationJobIdentifier"] isEqual:uuid.UUIDString])continue;
                VIMMachine *published=[self loadURL:url error:error];
                if(published&&[published.guest isEqual:guest]&&[published.configuration[@"Identifier"] isEqual:receipt[@"MachineIdentifier"]])return published;
                break;
            }
            if(error)*error=[NSError errorWithDomain:@"VirtualIntelMac.Machine" code:ENOENT
                userInfo:@{NSLocalizedDescriptionKey:VIMLocalized(@"vimmachine.no-complete-prepared-mac-was-found-try-preparing-it", @"No complete prepared Mac was found. Try preparing it again.")}];
            return nil;
        }
        VIMMachine *candidate=[self loadURL:stage error:error];if(!candidate)return nil;
        NSDictionary *config=candidate.configuration;
        NSURL *state=[stage URLByAppendingPathComponent:@"State" isDirectory:YES];
        NSURL *receiptURL=[state URLByAppendingPathComponent:@"HostAssembly.plist"];
        NSDictionary *receipt=[NSDictionary dictionaryWithContentsOfURL:receiptURL];
        NSDictionary *target=[NSDictionary dictionaryWithContentsOfURL:[state URLByAppendingPathComponent:@"InstallationTarget.plist"]];
        NSString *volume=receipt[@"VolumeUUID"],*build=receipt[@"ProductBuildVersion"];
        BOOL assistant=VIMIsAssistantGuest(guest);
        NSString *filesystem=(assistant||[@[@"highsierra",@"mojave",@"catalina"] containsObject:guest])?@"APFS":@"HFS+";
        BOOL assistantReady=!assistant||AssistantHostGraphicsStaged(receipt,guest);
        if(![candidate.guest isEqual:guest]||![config[@"InstallState"] isEqual:@"installed"]||config[@"InstallerMedia"]||
           config[@"OpticalMedia"]||[config[@"AdditionalMedia"] count]||!assistantReady||
           ![receipt[@"FormatVersion"] isEqual:@1]||![receipt[@"Phase"] isEqual:@"awaiting-first-boot"]||
           ![receipt[@"MachineIdentifier"] isEqual:config[@"Identifier"]]||![receipt[@"Guest"] isEqual:guest]||
           ![build isKindOfClass:NSString.class]||!build.length||![volume isKindOfClass:NSString.class]||
           ![[NSUUID alloc] initWithUUIDString:volume]||![target[@"VolumeUUID"] isEqual:volume]||
           ![target[@"FormatVersion"] isEqual:@1]||![target[@"Filesystem"] isEqual:filesystem]||
           [fm fileExistsAtPath:[state URLByAppendingPathComponent:@"session.log"].path]||
           ![config[@"Disk"] isEqual:@"Disks/System.qcow2"]||
           !StandaloneHostDisk([stage URLByAppendingPathComponent:config[@"Disk"]],candidate.diskCapacityBytes)) {
            Fail(error,VIMLocalized(@"vimmachine.the-prepared-disk-installed-system-or-first-boot-state", @"The prepared disk, installed system, or first-boot state could not be verified."));return nil;
        }
        if(receipt[@"CreationJobIdentifier"]&&![receipt[@"CreationJobIdentifier"] isEqual:uuid.UUIDString]) {
            Fail(error,VIMLocalized(@"vimmachine.the-prepared-mac-belongs-to-a-different-installation-job", @"The prepared Mac belongs to a different installation job."));return nil;
        }
        NSURL *destination=NewPackageURL(library,name);
        NSMutableDictionary *settings=[config mutableCopy];
        [settings removeObjectsForKeys:@[@"Name",@"SSHPort",@"FileSharingPort"]];
        settings[@"CPUCount"]=@(cores);settings[@"MemoryMiB"]=@(memory);
        NSDictionary *final=VIMNetworkConfigurationWithDefaults(settings,library,destination);
        if(!final||!SettingsValid(final)){Fail(error,VIMLocalized(@"vimmachine.local-connection-ports-could-not-be-reserved-for-this", @"Local connection ports could not be reserved for this Mac."));return nil;}
        NSMutableDictionary *publishedReceipt=[receipt mutableCopy];publishedReceipt[@"CreationJobIdentifier"]=uuid.UUIDString;
        if(!Save(final,[stage URLByAppendingPathComponent:@"Machine.plist"],error)||
           !Save(publishedReceipt,receiptURL,error)||!PublishPreparedPackage(stage,destination,error))return nil;
        return [self loadURL:destination error:error];
    } @finally {close(fd);}
}
- (NSURL *)savedStateURL {
    return [self.URL URLByAppendingPathComponent:@"State/saved-state.bin"];
}
- (NSURL *)savedStateMetadataURL {
    return [self.URL URLByAppendingPathComponent:@"State/saved-state.plist"];
}
- (BOOL)hasSavedState {
    return VIMSuspendResumeEnabled()&&self.hasSavedStateOnDisk;
}
- (BOOL)hasSavedStateOnDisk {
    NSFileManager *fm=NSFileManager.defaultManager;
    NSDictionary *attrs=[fm attributesOfItemAtPath:self.savedStateURL.path error:nil];
    return attrs && [attrs[NSFileSize] unsignedLongLongValue]>0 &&
           [fm fileExistsAtPath:self.savedStateMetadataURL.path];
}
- (BOOL)discardSavedState:(NSError **)error {
    NSFileManager *fm=NSFileManager.defaultManager;
    NSURL *tmp=[self.URL URLByAppendingPathComponent:@"State/saved-state.bin.tmp"];
    [fm removeItemAtURL:tmp error:nil];
    if([fm fileExistsAtPath:self.savedStateURL.path]&&![fm removeItemAtURL:self.savedStateURL error:error])return NO;
    if([fm fileExistsAtPath:self.savedStateMetadataURL.path]&&![fm removeItemAtURL:self.savedStateMetadataURL error:error])return NO;
    [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
    return YES;
}
@end
