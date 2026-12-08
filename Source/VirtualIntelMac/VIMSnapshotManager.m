#import "VIMSnapshotManager.h"
#import "VIMLocalization.h"
#import "VIMHostSupport.h"
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

@implementation VIMSnapshot
- (instancetype)init {
    if((self=[super init])) {
        self.identifier=@"";self.parentIdentifier=@"";self.name=@"";self.notes=@"";
        self.createdAt=[NSDate date];self.tag=@"";self.nvramFile=@"";
        self.children=[NSMutableArray array];
    }
    return self;
}
@end

static NSMutableSet<NSString *> *VIMActiveSnapshotPackages(void) {
    static NSMutableSet<NSString *> *set;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ set=[NSMutableSet set]; });
    return set;
}

static NSError *VIMSnapshotError(NSString *message) {
    return [NSError errorWithDomain:@"VirtualIntelMac.Snapshots" code:1 userInfo:@{NSLocalizedDescriptionKey:message}];
}

static NSURL *VIMSnapshotsPlistURL(NSURL *package) {
    return [package URLByAppendingPathComponent:@"State/Snapshots.plist"];
}

static NSURL *VIMSnapshotsDirectoryURL(NSURL *package) {
    return [package URLByAppendingPathComponent:@"State/Snapshots" isDirectory:YES];
}

static BOOL VIMWriteSnapshotPlist(NSDictionary *dict, NSURL *url, NSError **error) {
    NSData *data=[NSPropertyListSerialization dataWithPropertyList:dict format:NSPropertyListXMLFormat_v1_0 options:0 error:error];
    return data && [data writeToURL:url options:NSDataWritingAtomic error:error];
}

static int VIMAcquireFileLock(NSURL *url) {
    int fd=open(url.fileSystemRepresentation, O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC, 0600);
    struct stat info;
    if(fd<0 || fstat(fd,&info) || !S_ISREG(info.st_mode) || info.st_nlink!=1 || flock(fd, LOCK_EX|LOCK_NB)) {
        if(fd>=0)close(fd);
        return -1;
    }
    return fd;
}

static BOOL VIMRunQemuImg(NSURL *qemuImage, NSArray<NSString *> *arguments, NSError **error) {
    NSTask *task=[NSTask new];
    task.executableURL=qemuImage;
    task.arguments=arguments;
    NSPipe *errPipe=[NSPipe pipe];
    task.standardError=errPipe;
    task.standardOutput=[NSFileHandle fileHandleWithNullDevice];
    task.standardInput=[NSFileHandle fileHandleWithNullDevice];
    NSError *launchError=nil;
    if(![task launchAndReturnError:&launchError]) {
        if(error)*error=launchError?:VIMSnapshotError(VIMLocalized(@"snapshots.could-not-start-disk-tool", @"Could not start the disk snapshot tool."));
        return NO;
    }
    NSData *errData=[errPipe.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    if(task.terminationStatus!=0) {
        NSString *detail=[[[NSString alloc] initWithData:errData encoding:NSUTF8StringEncoding] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if(error)*error=VIMSnapshotError(detail.length?detail:VIMLocalized(@"snapshots.disk-snapshot-command-failed", @"The disk snapshot operation failed."));
        return NO;
    }
    return YES;
}

@implementation VIMSnapshotManager

+ (NSURL *)defaultQemuImageURL {
    NSURL *image=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"Runtime/bin/qemu-img"];
    NSString *root=VIMDevelopmentSourceRoot();
    if(root.length) {
        NSString *runtime=[NSDictionary dictionaryWithContentsOfFile:[root stringByAppendingPathComponent:@"Build/RuntimeLocation.plist"]][@"Directory"];
        if(runtime.length)image=[[NSURL fileURLWithPath:runtime] URLByAppendingPathComponent:@"qemu-img"];
        else image=[[NSURL fileURLWithPath:root] URLByAppendingPathComponent:@"Build/qemu/build-arm64-pvg/qemu-img"];
    }
    return [NSFileManager.defaultManager isExecutableFileAtPath:image.path]?image:nil;
}

+ (BOOL)hasActiveOperation {
    @synchronized(VIMActiveSnapshotPackages()) {
        return VIMActiveSnapshotPackages().count>0;
    }
}

+ (BOOL)isBusyForPackage:(NSURL *)package {
    NSString *path=package.URLByResolvingSymlinksInPath.path;
    @synchronized(VIMActiveSnapshotPackages()) {
        return [VIMActiveSnapshotPackages() containsObject:path];
    }
}

+ (NSArray<VIMSnapshot *> *)snapshotsForMachineURL:(NSURL *)package currentIdentifier:(NSString **)currentIdentifier {
    NSDictionary *doc=[NSDictionary dictionaryWithContentsOfURL:VIMSnapshotsPlistURL(package)];
    NSString *current=[doc[@"CurrentSnapshotIdentifier"] isKindOfClass:NSString.class]?doc[@"CurrentSnapshotIdentifier"]:@"";
    if(currentIdentifier)*currentIdentifier=current;
    NSArray *entries=[doc[@"Snapshots"] isKindOfClass:NSArray.class]?doc[@"Snapshots"]:@[];
    NSMutableArray<VIMSnapshot *> *list=[NSMutableArray arrayWithCapacity:entries.count];
    for(id raw in entries) {
        if(![raw isKindOfClass:NSDictionary.class])continue;
        NSDictionary *entry=(NSDictionary *)raw;
        NSString *ident=entry[@"Identifier"],*tag=entry[@"Tag"],*name=entry[@"Name"];
        if(![ident isKindOfClass:NSString.class]||!ident.length||![tag isKindOfClass:NSString.class]||!tag.length)continue;
        VIMSnapshot *snap=[VIMSnapshot new];
        snap.identifier=ident;
        snap.parentIdentifier=[entry[@"ParentIdentifier"] isKindOfClass:NSString.class]?entry[@"ParentIdentifier"]:@"";
        snap.name=[name isKindOfClass:NSString.class]&&name.length?name:tag;
        snap.notes=[entry[@"Notes"] isKindOfClass:NSString.class]?entry[@"Notes"]:@"";
        snap.createdAt=[entry[@"CreatedAt"] isKindOfClass:NSDate.class]?entry[@"CreatedAt"]:[NSDate dateWithTimeIntervalSince1970:0];
        snap.tag=tag;
        snap.nvramFile=[entry[@"NVRAMFile"] isKindOfClass:NSString.class]?entry[@"NVRAMFile"]:@"";
        snap.isCurrent=current.length&&[ident isEqual:current];
        [list addObject:snap];
    }
    return list;
}

+ (NSArray<VIMSnapshot *> *)treeForMachineURL:(NSURL *)package currentIdentifier:(NSString **)currentIdentifier {
    NSArray<VIMSnapshot *> *flat=[self snapshotsForMachineURL:package currentIdentifier:currentIdentifier];
    NSMutableDictionary<NSString *,VIMSnapshot *> *byID=[NSMutableDictionary dictionaryWithCapacity:flat.count];
    for(VIMSnapshot *snap in flat)byID[snap.identifier]=snap;
    NSMutableArray<VIMSnapshot *> *roots=[NSMutableArray array];
    for(VIMSnapshot *snap in flat) {
        VIMSnapshot *parent=snap.parentIdentifier.length?byID[snap.parentIdentifier]:nil;
        if(parent && parent!=snap)[parent.children addObject:snap];
        else [roots addObject:snap];
    }
    return roots;
}

+ (void)runLockedOperationForMachine:(VIMMachine *)machine block:(void (^)(NSURL *package, NSURL *diskURL, NSURL *nvramURL, void (^finish)(id _Nullable result, NSError * _Nullable error)))work completion:(void (^)(id _Nullable result, NSError * _Nullable error))completion {
    NSURL *package=machine.URL.URLByResolvingSymlinksInPath;
    NSString *key=package.path;
    @synchronized(VIMActiveSnapshotPackages()) {
        if([VIMActiveSnapshotPackages() containsObject:key]) {
            dispatch_async(dispatch_get_main_queue(),^{completion(nil,VIMSnapshotError(VIMLocalized(@"snapshots.operation-in-progress", @"A snapshot operation is already in progress for this virtual Mac.")));});
            return;
        }
        [VIMActiveSnapshotPackages() addObject:key];
    }
    NSString *diskRel=machine.configuration[@"Disk"]?:@"Disks/System.qcow2";
    NSString *nvramRel=machine.configuration[@"NVRAM"]?:@"Firmware/NVRAM.fd";
    NSURL *diskURL=[package URLByAppendingPathComponent:diskRel];
    NSURL *nvramURL=[package URLByAppendingPathComponent:nvramRel];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
        int sessionLock=VIMAcquireFileLock([package URLByAppendingPathComponent:@"State/Session.lock"]);
        if(sessionLock<0) {
            @synchronized(VIMActiveSnapshotPackages()){[VIMActiveSnapshotPackages() removeObject:key];}
            dispatch_async(dispatch_get_main_queue(),^{completion(nil,VIMSnapshotError(VIMLocalized(@"snapshots.shut-down-before-snapshots", @"Shut down this virtual Mac before taking, restoring, or deleting snapshots.")));});
            return;
        }
        int configLock=VIMAcquireFileLock([package URLByAppendingPathComponent:@"State/Configuration.lock"]);
        if(configLock<0) {
            close(sessionLock);
            @synchronized(VIMActiveSnapshotPackages()){[VIMActiveSnapshotPackages() removeObject:key];}
            dispatch_async(dispatch_get_main_queue(),^{completion(nil,VIMSnapshotError(VIMLocalized(@"ui.this-mac-s-settings-are-being-saved-please-try-again", @"This Mac’s settings are being saved. Please try again.")));});
            return;
        }
        void (^finish)(id, NSError *)=^(id result, NSError *error){
            close(configLock);close(sessionLock);
            @synchronized(VIMActiveSnapshotPackages()){[VIMActiveSnapshotPackages() removeObject:key];}
            dispatch_async(dispatch_get_main_queue(),^{
                [NSNotificationCenter.defaultCenter postNotificationName:@"VIMSnapshotsChanged" object:package];
                completion(result,error);
            });
        };
        work(package,diskURL,nvramURL,finish);
    });
}

+ (void)createSnapshotForMachine:(VIMMachine *)machine name:(NSString *)name notes:(NSString *)notes qemuImage:(NSURL *)qemuImage completion:(void (^)(VIMSnapshot *, NSError *))completion {
    NSString *trimmedName=[name stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    NSString *trimmedNotes=[notes?:@"" stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if(!trimmedName.length){completion(nil,VIMSnapshotError(VIMLocalized(@"snapshots.enter-a-name", @"Enter a name for the snapshot.")));return;}
    if(!qemuImage){completion(nil,VIMSnapshotError(VIMLocalized(@"snapshots.disk-tool-missing", @"The disk snapshot tool is missing from this build.")));return;}
    [self runLockedOperationForMachine:machine block:^(NSURL *package, NSURL *diskURL, NSURL *nvramURL, void (^finish)(id, NSError *)) {
        NSFileManager *fm=NSFileManager.defaultManager;
        if(![fm fileExistsAtPath:diskURL.path]){finish(nil,VIMSnapshotError(VIMLocalized(@"snapshots.disk-missing", @"This virtual Mac’s disk image is missing.")));return;}
        NSString *identifier=NSUUID.UUID.UUIDString;
        NSString *cleanHex=[[identifier stringByReplacingOccurrencesOfString:@"-" withString:@""] lowercaseString];
        NSString *tag=[@"vim-" stringByAppendingString:[cleanHex substringToIndex:MIN(12,cleanHex.length)]];
        NSError *error=nil;
        if(!VIMRunQemuImg(qemuImage, @[@"snapshot",@"-c",tag,diskURL.path], &error)){finish(nil,error);return;}
        NSString *nvramRel=@"";
        if([fm fileExistsAtPath:nvramURL.path]) {
            NSURL *snapDir=VIMSnapshotsDirectoryURL(package);
            if([fm createDirectoryAtURL:snapDir withIntermediateDirectories:YES attributes:nil error:&error]) {
                nvramRel=[NSString stringWithFormat:@"State/Snapshots/%@-NVRAM.fd",identifier];
                NSURL *nvramCopy=[package URLByAppendingPathComponent:nvramRel];
                [fm removeItemAtURL:nvramCopy error:nil];
                if(![fm copyItemAtURL:nvramURL toURL:nvramCopy error:&error])nvramRel=@"";
            }
        }
        NSDictionary *existing=[NSDictionary dictionaryWithContentsOfURL:VIMSnapshotsPlistURL(package)];
        NSString *parent=[existing[@"CurrentSnapshotIdentifier"] isKindOfClass:NSString.class]?existing[@"CurrentSnapshotIdentifier"]:@"";
        NSMutableArray *entries=[existing[@"Snapshots"] isKindOfClass:NSArray.class]?[existing[@"Snapshots"] mutableCopy]:[NSMutableArray array];
        NSDate *now=[NSDate date];
        NSDictionary *record=@{
            @"Identifier":identifier,
            @"ParentIdentifier":parent,
            @"Name":trimmedName,
            @"Notes":trimmedNotes,
            @"CreatedAt":now,
            @"Tag":tag,
            @"NVRAMFile":nvramRel
        };
        [entries addObject:record];
        NSDictionary *updated=@{@"FormatVersion":@1,@"CurrentSnapshotIdentifier":identifier,@"Snapshots":entries};
        if(!VIMWriteSnapshotPlist(updated, VIMSnapshotsPlistURL(package), &error)) {
            VIMRunQemuImg(qemuImage, @[@"snapshot",@"-d",tag,diskURL.path], NULL);
            if(nvramRel.length)[fm removeItemAtURL:[package URLByAppendingPathComponent:nvramRel] error:nil];
            finish(nil,error);return;
        }
        VIMSnapshot *snap=[VIMSnapshot new];
        snap.identifier=identifier;snap.parentIdentifier=parent;snap.name=trimmedName;snap.notes=trimmedNotes;
        snap.createdAt=now;snap.tag=tag;snap.nvramFile=nvramRel;snap.isCurrent=YES;
        finish(snap,nil);
    } completion:^(id result, NSError *error) {
        completion((VIMSnapshot *)result, error);
    }];
}

+ (void)restoreSnapshot:(VIMSnapshot *)snapshot forMachine:(VIMMachine *)machine qemuImage:(NSURL *)qemuImage completion:(void (^)(NSError *))completion {
    if(!snapshot.tag.length){completion(VIMSnapshotError(VIMLocalized(@"snapshots.invalid-snapshot", @"This snapshot record is invalid.")));return;}
    if(!qemuImage){completion(VIMSnapshotError(VIMLocalized(@"snapshots.disk-tool-missing", @"The disk snapshot tool is missing from this build.")));return;}
    [self runLockedOperationForMachine:machine block:^(NSURL *package, NSURL *diskURL, NSURL *nvramURL, void (^finish)(id, NSError *)) {
        NSFileManager *fm=NSFileManager.defaultManager;
        NSError *error=nil;
        if(!VIMRunQemuImg(qemuImage, @[@"snapshot",@"-a",snapshot.tag,diskURL.path], &error)){finish(nil,error);return;}
        if(snapshot.nvramFile.length) {
            NSURL *savedNVRAM=[package URLByAppendingPathComponent:snapshot.nvramFile];
            if([fm fileExistsAtPath:savedNVRAM.path]) {
                NSData *nvramData=[NSData dataWithContentsOfURL:savedNVRAM options:0 error:&error];
                if(nvramData)[nvramData writeToURL:nvramURL options:NSDataWritingAtomic error:nil];
            }
        }
        NSMutableDictionary *doc=[[NSDictionary dictionaryWithContentsOfURL:VIMSnapshotsPlistURL(package)] mutableCopy]?:[NSMutableDictionary dictionary];
        doc[@"FormatVersion"]=@1;
        doc[@"CurrentSnapshotIdentifier"]=snapshot.identifier;
        if(!VIMWriteSnapshotPlist(doc, VIMSnapshotsPlistURL(package), &error)){finish(nil,error);return;}
        finish(@YES,nil);
    } completion:^(id result, NSError *error) {
        completion(error);
    }];
}

+ (void)deleteSnapshot:(VIMSnapshot *)snapshot forMachine:(VIMMachine *)machine qemuImage:(NSURL *)qemuImage completion:(void (^)(NSError *))completion {
    if(!snapshot.tag.length){completion(VIMSnapshotError(VIMLocalized(@"snapshots.invalid-snapshot", @"This snapshot record is invalid.")));return;}
    if(!qemuImage){completion(VIMSnapshotError(VIMLocalized(@"snapshots.disk-tool-missing", @"The disk snapshot tool is missing from this build.")));return;}
    [self runLockedOperationForMachine:machine block:^(NSURL *package, NSURL *diskURL, NSURL *nvramURL, void (^finish)(id, NSError *)) {
        (void)nvramURL;
        NSFileManager *fm=NSFileManager.defaultManager;
        NSError *error=nil;
        if([fm fileExistsAtPath:diskURL.path]) {
            if(!VIMRunQemuImg(qemuImage, @[@"snapshot",@"-d",snapshot.tag,diskURL.path], &error)) {
                // If the tag is already gone from the qcow2 header, still clean up metadata.
                if(![error.localizedDescription localizedCaseInsensitiveContainsString:@"does not exist"] &&
                   ![error.localizedDescription localizedCaseInsensitiveContainsString:@"not found"]) {
                    finish(nil,error);return;
                }
            }
        }
        if(snapshot.nvramFile.length)[fm removeItemAtURL:[package URLByAppendingPathComponent:snapshot.nvramFile] error:nil];
        NSDictionary *existing=[NSDictionary dictionaryWithContentsOfURL:VIMSnapshotsPlistURL(package)];
        NSArray *entries=[existing[@"Snapshots"] isKindOfClass:NSArray.class]?existing[@"Snapshots"]:@[];
        NSString *parentOfDeleted=@"";
        for(NSDictionary *entry in entries) {
            if([entry[@"Identifier"] isEqual:snapshot.identifier]) {
                parentOfDeleted=[entry[@"ParentIdentifier"] isKindOfClass:NSString.class]?entry[@"ParentIdentifier"]:@"";
                break;
            }
        }
        NSMutableArray *updatedEntries=[NSMutableArray array];
        for(NSDictionary *entry in entries) {
            if([entry[@"Identifier"] isEqual:snapshot.identifier])continue;
            if([entry[@"ParentIdentifier"] isEqual:snapshot.identifier]) {
                NSMutableDictionary *reparented=[entry mutableCopy];
                reparented[@"ParentIdentifier"]=parentOfDeleted;
                [updatedEntries addObject:reparented];
            } else [updatedEntries addObject:entry];
        }
        NSString *current=[existing[@"CurrentSnapshotIdentifier"] isKindOfClass:NSString.class]?existing[@"CurrentSnapshotIdentifier"]:@"";
        if([current isEqual:snapshot.identifier])current=parentOfDeleted;
        NSDictionary *updated=@{@"FormatVersion":@1,@"CurrentSnapshotIdentifier":current,@"Snapshots":updatedEntries};
        if(!VIMWriteSnapshotPlist(updated, VIMSnapshotsPlistURL(package), &error)){finish(nil,error);return;}
        finish(@YES,nil);
    } completion:^(id result, NSError *error) {
        completion(error);
    }];
}

+ (BOOL)updateSnapshotIdentifier:(NSString *)identifier name:(NSString *)name notes:(NSString *)notes forMachine:(VIMMachine *)machine error:(NSError **)error {
    NSString *trimmedName=[name stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    NSString *trimmedNotes=[notes?:@"" stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if(!trimmedName.length){if(error)*error=VIMSnapshotError(VIMLocalized(@"snapshots.enter-a-name", @"Enter a name for the snapshot."));return NO;}
    NSURL *package=machine.URL.URLByResolvingSymlinksInPath;
    int lock=VIMAcquireFileLock([package URLByAppendingPathComponent:@"State/Configuration.lock"]);
    if(lock<0){if(error)*error=VIMSnapshotError(VIMLocalized(@"ui.this-mac-s-settings-are-being-saved-please-try-again", @"This Mac’s settings are being saved. Please try again."));return NO;}
    NSDictionary *existing=[NSDictionary dictionaryWithContentsOfURL:VIMSnapshotsPlistURL(package)];
    NSArray *entries=[existing[@"Snapshots"] isKindOfClass:NSArray.class]?existing[@"Snapshots"]:@[];
    NSMutableArray *updatedEntries=[NSMutableArray arrayWithCapacity:entries.count];
    BOOL found=NO;
    for(NSDictionary *entry in entries) {
        if([entry[@"Identifier"] isEqual:identifier]) {
            NSMutableDictionary *copy=[entry mutableCopy];
            copy[@"Name"]=trimmedName;copy[@"Notes"]=trimmedNotes;
            [updatedEntries addObject:copy];found=YES;
        } else [updatedEntries addObject:entry];
    }
    BOOL ok=NO;
    if(found) {
        NSMutableDictionary *doc=[existing mutableCopy];doc[@"Snapshots"]=updatedEntries;
        ok=VIMWriteSnapshotPlist(doc, VIMSnapshotsPlistURL(package), error);
    } else if(error)*error=VIMSnapshotError(VIMLocalized(@"snapshots.invalid-snapshot", @"This snapshot record is invalid."));
    close(lock);
    if(ok)[NSNotificationCenter.defaultCenter postNotificationName:@"VIMSnapshotsChanged" object:package];
    return ok;
}

@end
