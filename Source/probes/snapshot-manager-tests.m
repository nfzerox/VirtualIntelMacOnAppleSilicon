#import <Foundation/Foundation.h>
#import "VIMSnapshotManager.h"
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

@interface VIMMachine ()
@property (readwrite, strong) NSURL *URL;
@property (readwrite, strong) NSMutableDictionary *configuration;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wincomplete-implementation"
@implementation VIMMachine
@end
#pragma clang diagnostic pop

NSString *VIMDevelopmentSourceRoot(void) { return nil; }

static NSURL *tool;
static NSFileManager *fm;

static NSString *Run(NSArray<NSString *> *arguments) {
    NSTask *task = [NSTask new];
    task.executableURL = tool;
    task.arguments = arguments;
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = pipe;
    NSError *error = nil;
    NSCAssert([task launchAndReturnError:&error], @"Launch qemu-img: %@", error);
    NSData *output = [pipe.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    NSString *text = [[NSString alloc] initWithData:output encoding:NSUTF8StringEncoding] ?: @"";
    NSCAssert(task.terminationStatus == 0, @"qemu-img %@ failed: %@", arguments, text);
    return text;
}

static VIMMachine *MakeFixture(NSURL *root, NSString *name) {
    NSURL *pkg = [root URLByAppendingPathComponent:[name stringByAppendingString:@".vintelmac"] isDirectory:YES];
    for (NSString *dir in @[@"Disks", @"Firmware", @"State"]) {
        NSError *err = nil;
        NSCAssert([fm createDirectoryAtURL:[pkg URLByAppendingPathComponent:dir] withIntermediateDirectories:YES attributes:nil error:&err], @"mkdir %@: %@", dir, err);
    }
    NSURL *disk = [pkg URLByAppendingPathComponent:@"Disks/System.qcow2"];
    Run(@[@"create", @"-f", @"qcow2", disk.path, @"16M"]);
    NSData *nvram = [@"NVRAM-INITIAL" dataUsingEncoding:NSUTF8StringEncoding];
    NSCAssert([nvram writeToURL:[pkg URLByAppendingPathComponent:@"Firmware/NVRAM.fd"] atomically:YES], @"write nvram");
    VIMMachine *m = [VIMMachine new];
    m.URL = pkg;
    m.configuration = [@{@"Identifier": NSUUID.UUID.UUIDString, @"Disk": @"Disks/System.qcow2", @"NVRAM": @"Firmware/NVRAM.fd"} mutableCopy];
    return m;
}

static VIMSnapshot *CreateSnap(VIMMachine *m, NSString *name, NSString *notes, BOOL expectOK) {
    __block BOOL done = NO;
    __block VIMSnapshot *out = nil;
    __block NSError *err = nil;
    [VIMSnapshotManager createSnapshotForMachine:m name:name notes:notes qemuImage:tool completion:^(VIMSnapshot *snap, NSError *error) {
        NSCAssert(NSThread.isMainThread, @"completion on main thread");
        out = snap; err = error; done = YES;
    }];
    NSDate *dl = [NSDate dateWithTimeIntervalSinceNow:30];
    while (!done && dl.timeIntervalSinceNow > 0) [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    NSCAssert(done, @"createSnapshot timed out");
    NSCAssert(expectOK ? (out != nil && err == nil) : (out == nil && err != nil), @"create(%@) expectOK=%d err=%@", name, expectOK, err);
    return out;
}

static void RestoreSnap(VIMMachine *m, VIMSnapshot *snap, BOOL expectOK) {
    __block BOOL done = NO;
    __block NSError *err = nil;
    [VIMSnapshotManager restoreSnapshot:snap forMachine:m qemuImage:tool completion:^(NSError *error) {
        NSCAssert(NSThread.isMainThread, @"completion on main thread");
        err = error; done = YES;
    }];
    NSDate *dl = [NSDate dateWithTimeIntervalSinceNow:30];
    while (!done && dl.timeIntervalSinceNow > 0) [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    NSCAssert(done, @"restoreSnapshot timed out");
    NSCAssert(expectOK ? (err == nil) : (err != nil), @"restore(%@) expectOK=%d err=%@", snap.name, expectOK, err);
}

static void DeleteSnap(VIMMachine *m, VIMSnapshot *snap, BOOL expectOK) {
    __block BOOL done = NO;
    __block NSError *err = nil;
    [VIMSnapshotManager deleteSnapshot:snap forMachine:m qemuImage:tool completion:^(NSError *error) {
        NSCAssert(NSThread.isMainThread, @"completion on main thread");
        err = error; done = YES;
    }];
    NSDate *dl = [NSDate dateWithTimeIntervalSinceNow:30];
    while (!done && dl.timeIntervalSinceNow > 0) [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    NSCAssert(done, @"deleteSnapshot timed out");
    NSCAssert(expectOK ? (err == nil) : (err != nil), @"delete(%@) expectOK=%d err=%@", snap.name, expectOK, err);
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        NSCAssert(argc == 2, @"Usage: snapshot-manager-tests /path/to/qemu-img");
        tool = [NSURL fileURLWithPath:@(argv[1])];
        fm = NSFileManager.defaultManager;
        NSURL *root = [fm.temporaryDirectory URLByAppendingPathComponent:[@"vim-snap-tests-" stringByAppendingString:NSUUID.UUID.UUIDString]];
        [fm createDirectoryAtURL:root withIntermediateDirectories:YES attributes:nil error:nil];
        @try {
            VIMMachine *m = MakeFixture(root, @"BranchTest");
            NSURL *nvramURL = [m.URL URLByAppendingPathComponent:@"Firmware/NVRAM.fd"];
            NSURL *diskURL = [m.URL URLByAppendingPathComponent:@"Disks/System.qcow2"];

            // 1. Reject blank name
            CreateSnap(m, @"   ", @"", NO);

            // 2. Create Root snapshot
            VIMSnapshot *sRoot = CreateSnap(m, @"Clean Install", @"Base state", YES);
            NSCAssert(sRoot.parentIdentifier.length == 0, @"Root has empty parent");
            NSCAssert(sRoot.isCurrent, @"Root is current");
            NSCAssert(sRoot.nvramFile.length > 0 && [fm fileExistsAtPath:[m.URL URLByAppendingPathComponent:sRoot.nvramFile].path], @"Root NVRAM saved");

            // 3. Mutate NVRAM and create Branch A
            NSCAssert([[@"NVRAM-BRANCH-A" dataUsingEncoding:NSUTF8StringEncoding] writeToURL:nvramURL atomically:YES], @"write NVRAM A");
            VIMSnapshot *sA = CreateSnap(m, @"Branch A", @"First experiment", YES);
            NSCAssert([sA.parentIdentifier isEqual:sRoot.identifier], @"Branch A parent is Root");

            // 4. Restore Root -> verify NVRAM restored and current updated
            RestoreSnap(m, sRoot, YES);
            NSString *nvText = [[NSString alloc] initWithData:[NSData dataWithContentsOfURL:nvramURL] encoding:NSUTF8StringEncoding];
            NSCAssert([nvText isEqual:@"NVRAM-INITIAL"], @"Root NVRAM restored, got %@", nvText);

            // 5. Mutate NVRAM and create Branch B (sibling of A under Root!)
            NSCAssert([[@"NVRAM-BRANCH-B" dataUsingEncoding:NSUTF8StringEncoding] writeToURL:nvramURL atomically:YES], @"write NVRAM B");
            VIMSnapshot *sB = CreateSnap(m, @"Branch B", @"Second experiment", YES);
            NSCAssert([sB.parentIdentifier isEqual:sRoot.identifier], @"Branch B parent is Root");

            // 6. Verify branching tree structure
            NSString *currentID = nil;
            NSArray<VIMSnapshot *> *roots = [VIMSnapshotManager treeForMachineURL:m.URL currentIdentifier:&currentID];
            NSCAssert(roots.count == 1 && [roots.firstObject.identifier isEqual:sRoot.identifier], @"Single root");
            NSCAssert(roots.firstObject.children.count == 2, @"Root has 2 branching children, got %lu", (unsigned long)roots.firstObject.children.count);
            NSCAssert([currentID isEqual:sB.identifier], @"Current is Branch B");

            // 7. Restore Branch A -> verify Branch A NVRAM returns
            RestoreSnap(m, sA, YES);
            nvText = [[NSString alloc] initWithData:[NSData dataWithContentsOfURL:nvramURL] encoding:NSUTF8StringEncoding];
            NSCAssert([nvText isEqual:@"NVRAM-BRANCH-A"], @"Branch A NVRAM restored, got %@", nvText);

            // 8. Rename + update notes
            NSError *err = nil;
            NSCAssert([VIMSnapshotManager updateSnapshotIdentifier:sA.identifier name:@"Branch A Renamed" notes:@"Updated notes" forMachine:m error:&err], @"rename: %@", err);
            NSArray<VIMSnapshot *> *flat = [VIMSnapshotManager snapshotsForMachineURL:m.URL currentIdentifier:&currentID];
            BOOL foundRenamed = NO;
            for (VIMSnapshot *s in flat) {
                if ([s.identifier isEqual:sA.identifier]) {
                    NSCAssert([s.name isEqual:@"Branch A Renamed"] && [s.notes isEqual:@"Updated notes"], @"rename persisted");
                    foundRenamed = YES;
                }
            }
            NSCAssert(foundRenamed, @"renamed snapshot present");

            // 9. Verify Session.lock blocks snapshot mutations while VM is running
            int lockFD = open([m.URL URLByAppendingPathComponent:@"State/Session.lock"].fileSystemRepresentation, O_RDWR | O_CREAT, 0600);
            NSCAssert(lockFD >= 0 && flock(lockFD, LOCK_EX | LOCK_NB) == 0, @"acquire session lock");
            CreateSnap(m, @"While Running", @"", NO);
            RestoreSnap(m, sB, NO);
            DeleteSnap(m, sB, NO);
            close(lockFD);

            // 10. Delete Root -> verify both Branch A and Branch B are reparented cleanly to roots
            DeleteSnap(m, sRoot, YES);
            NSCAssert(![fm fileExistsAtPath:[m.URL URLByAppendingPathComponent:sRoot.nvramFile].path], @"Root NVRAM deleted");
            roots = [VIMSnapshotManager treeForMachineURL:m.URL currentIdentifier:&currentID];
            NSCAssert(roots.count == 2, @"Both branches reparented to top-level roots, got %lu", (unsigned long)roots.count);
            NSCAssert([currentID isEqual:sA.identifier], @"Current stays Branch A");

            // 11. Delete remaining snapshots -> verify qcow2 snapshot table is completely empty
            DeleteSnap(m, sA, YES);
            DeleteSnap(m, sB, YES);
            flat = [VIMSnapshotManager snapshotsForMachineURL:m.URL currentIdentifier:&currentID];
            NSCAssert(flat.count == 0 && currentID.length == 0, @"All snapshots cleared");
            NSString *infoJSON = Run(@[@"info", @"--output=json", @"-f", @"qcow2", diskURL.path]);
            NSDictionary *info = [NSJSONSerialization JSONObjectWithData:[infoJSON dataUsingEncoding:NSUTF8StringEncoding] options:0 error:&err];
            NSCAssert(info && (!info[@"snapshots"] || [info[@"snapshots"] count] == 0), @"qcow2 snapshots cleared: %@", info[@"snapshots"]);

            NSLog(@"snapshot-manager-tests: ALL 11 CHECKS PASSED");
        } @finally {
            [fm removeItemAtURL:root error:nil];
        }
    }
    return 0;
}
