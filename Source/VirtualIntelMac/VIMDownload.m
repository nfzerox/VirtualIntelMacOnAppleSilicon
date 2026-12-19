#import "VIMLocalization.h"
#import "VIMDownload.h"
#import "VIMInstallerCatalog.h"
#import "VIMInstallerSource.h"
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
static NSError *DownloadError(NSString *message) {
    return [NSError errorWithDomain:@"VirtualIntelMac.Download" code:1 userInfo:@{NSLocalizedDescriptionKey:message}];
}
static const int64_t VIMDownloadMaximumLength=100LL*1024*1024*1024;
// Smallest piece a connection is split into. Each split costs a request, and
// on a new connection a TLS handshake, so tiny tails are not worth stealing.
static const int64_t VIMDownloadMinimumPiece=2LL*1024*1024;
static const NSUInteger VIMDownloadDefaultConnections=8,VIMDownloadMaximumConnections=16;
static const CFAbsoluteTime VIMDownloadCheckpointInterval=3;

/// Bytes [next,end) of the payload still to fetch. end is -1 only for a single
/// connection whose server has not (yet) given a length.
@class VIMDownloadWorker;
@interface VIMDownloadRange : NSObject
@property(nonatomic) int64_t next;
@property(nonatomic) int64_t end;
@property(nonatomic,weak) VIMDownloadWorker *worker;
@end
@implementation VIMDownloadRange
@end

/// One HTTP connection. Each worker owns its own session, so that HTTP/2
/// servers cannot multiplex every worker onto one TCP connection.
@interface VIMDownloadWorker : NSObject
@property(nonatomic) NSURLSession *session;
@property(nonatomic) NSURLSessionDataTask *task;
/// nil once the worker has written its whole range and only waits for its task to end.
@property(nonatomic) VIMDownloadRange *range;
/// Exclusive end the current request asked for, or -1 for an open-ended request.
@property(nonatomic) int64_t requestedEnd;
@property(nonatomic) BOOL accepted;
/// The server has accepted at least one request on this connection.
@property(nonatomic) BOOL served;
/// Failures since this connection last had a request accepted.
@property(nonatomic) NSUInteger retries;
/// Waiting to retry its range after a temporary failure.
@property(nonatomic) BOOL waiting;
@property(nonatomic) NSError *failure;
@end
@implementation VIMDownloadWorker
@end

@interface VIMDownload () <NSURLSessionDataDelegate>
@property(nonatomic) NSURL *directory;
@property(nonatomic) NSURL *sourceURL;
@property(nonatomic) NSMutableArray<VIMDownloadWorker *> *workers;
/// Bytes still to fetch. While segmented this is persisted as Remaining.
@property(nonatomic) NSMutableArray<VIMDownloadRange *> *ranges;
@property(nonatomic) NSDictionary *authorizationHeaders;
@property(nonatomic) NSURL *requestURL;
/// The Internet Archive server chosen for this start; cleared on a retry.
@property(nonatomic) NSURL *archiveURL;
@property(nonatomic) NSOperationQueue *queue;
@property(nonatomic) int file;
@property(nonatomic) int lockFile;
@property(nonatomic) int64_t received;
@property(nonatomic) int64_t total;
@property(nonatomic) NSMutableDictionary *metadata;
@property(nonatomic) NSError *failure;
@property(nonatomic) BOOL pausing;
@property(nonatomic) BOOL accepted;
@property(nonatomic) BOOL active;
@property(atomic) BOOL pauseRequested;
@property(atomic) NSUInteger generation;
@property(nonatomic) BOOL finished;
@property(nonatomic) NSUInteger consecutiveRetries;
@property(nonatomic) NSUInteger totalRetries;
@property(nonatomic) BOOL refreshedAuthorization;
@property(nonatomic) BOOL authorizedRecovery;
@property(nonatomic) int64_t attemptOffset;
@property(nonatomic) CFAbsoluteTime lastProgress;
@property(nonatomic) CFAbsoluteTime lastCheckpoint;
/// The payload is fetched as several ranges at once, tracked in Remaining.
@property(nonatomic) BOOL segmented;
/// Set for the rest of a start when ranges proved unusable on this server.
@property(nonatomic) BOOL multipleConnectionsDisabled;
@property(nonatomic) NSUInteger connectionLimit;
@property(nonatomic) NSUInteger workerFailures;
@property(nonatomic) NSUInteger restarts;
/// Connections a server was seen to accept at once, kept across retries.
@property(nonatomic) NSUInteger learnedLimit;
@property(nonatomic,copy) void (^completion)(NSURL *,NSError *,BOOL);
@end
@implementation VIMDownload
- (instancetype)initWithSourceURL:(NSURL *)URL directory:(NSURL *)directory error:(NSError **)error {
    if(![VIMInstallerSource isApprovedURL:URL]||!directory.isFileURL) {
        if(error)*error=DownloadError(VIMLocalized(@"download.invalid-installer-download-location", @"Invalid installer download location."));return nil;
    }
    if((self=[super init])) {
        _sourceURL=URL;_directory=directory.URLByResolvingSymlinksInPath;_file=-1;_lockFile=-1;_total=-1;
        _workers=[NSMutableArray new];_ranges=[NSMutableArray new];
        _queue=[NSOperationQueue new];_queue.maxConcurrentOperationCount=1;
        _queue.qualityOfService=NSQualityOfServiceUtility;
    }
    return self;
}
+ (NSUInteger)configuredConnections {
    // VIMDownloadConnections=1 restores the single-connection transfer.
    NSInteger value=[NSUserDefaults.standardUserDefaults integerForKey:@"VIMDownloadConnections"];
    if(value<=0)return VIMDownloadDefaultConnections;
    return MIN((NSUInteger)value,VIMDownloadMaximumConnections);
}
- (NSURL *)metadataURL { return [self.directory URLByAppendingPathComponent:@"Download.plist"]; }
- (NSURL *)partialURL { return [self.directory URLByAppendingPathComponent:@"Payload.partial"]; }
- (NSURL *)finishedURL { return [self.directory URLByAppendingPathComponent:@"Payload.pkg"]; }
- (BOOL)saveMetadata:(NSError **)error {
    // Version 2 marks a payload with holes. Earlier releases refuse it rather
    // than resume from its size, which would keep the zeros in those holes.
    self.metadata[@"FormatVersion"]=self.metadata[@"Remaining"]?@2:@1;
    NSData *data=[NSPropertyListSerialization dataWithPropertyList:self.metadata format:NSPropertyListXMLFormat_v1_0 options:0 error:error];
    return data && [data writeToURL:self.metadataURL options:NSDataWritingAtomic error:error];
}
/// Persist which ranges are still missing. Bytes are flushed first, so the
/// journal never claims a range the disk does not hold.
- (BOOL)checkpoint:(NSError **)error {
    self.lastCheckpoint=CFAbsoluteTimeGetCurrent();
    if(!self.segmented||self.file<0)return YES;
    if(fsync(self.file)) {
        if(error)*error=DownloadError(VIMLocalized(@"download.partial-save-failed", @"Could not save the partial download to disk."));return NO;
    }
    NSMutableArray *remaining=[NSMutableArray arrayWithCapacity:self.ranges.count];
    NSArray *sorted=[self.ranges sortedArrayUsingComparator:^NSComparisonResult(VIMDownloadRange *a,VIMDownloadRange *b){
        return a.next<b.next?NSOrderedAscending:a.next>b.next?NSOrderedDescending:NSOrderedSame;
    }];
    for(VIMDownloadRange *range in sorted)if(range.next<range.end)[remaining addObject:@[@(range.next),@(range.end)]];
    self.metadata[@"Remaining"]=remaining;
    return [self saveMetadata:error];
}
- (void)startWithCompletion:(void (^)(NSURL *,NSError *,BOOL))completion {
    NSAssert(NSThread.isMainThread,@"Download lifecycle is main-thread owned");
    if(self.active) { completion(nil,DownloadError(VIMLocalized(@"download.this-download-is-already-running", @"This download is already running.")),NO);return; }
    self.active=YES;self.completion=completion;self.pauseRequested=NO;
    [self.queue addOperationWithBlock:^{
        self.finished=NO;self.pausing=NO;self.failure=nil;self.accepted=NO;
        self.consecutiveRetries=0;self.totalRetries=0;self.refreshedAuthorization=NO;
        self.multipleConnectionsDisabled=NO;self.restarts=0;self.learnedLimit=0;self.archiveURL=nil;
        [self beginTransfer];
    }];
}
- (void)reportState:(VIMDownloadState)state delay:(NSTimeInterval)delay {
    NSUInteger generation=self.generation;
    dispatch_async(dispatch_get_main_queue(),^{
        if(self.active&&!self.pauseRequested&&generation==self.generation&&self.stateChanged)self.stateChanged(state,delay);
    });
}
- (void)reportProgress {
    int64_t received=self.received,total=self.total;NSUInteger generation=self.generation;
    dispatch_async(dispatch_get_main_queue(),^{
        if(self.active&&!self.pauseRequested&&generation==self.generation&&self.progress)self.progress(received,total);
    });
}
- (void)beginTransfer {
    NSError *error=nil;NSFileManager *fm=NSFileManager.defaultManager;
    if(![fm createDirectoryAtURL:self.directory withIntermediateDirectories:YES attributes:nil error:&error]) { [self finish:nil error:error];return; }
    self.lockFile=open([[self.directory URLByAppendingPathComponent:@"Download.lock"] fileSystemRepresentation],O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if(self.lockFile<0 || flock(self.lockFile,LOCK_EX|LOCK_NB)) { [self finish:nil error:DownloadError(VIMLocalized(@"download.another-process-is-using-this-download", @"Another process is using this download."))];return; }
    NSDictionary *stored=[NSDictionary dictionaryWithContentsOfURL:self.metadataURL];
    if(stored && (![@[@1,@2] containsObject:stored[@"FormatVersion"]?:@0] || ![stored[@"SourceURL"] isEqual:self.sourceURL.absoluteString])) {
        [self finish:nil error:DownloadError(VIMLocalized(@"download.this-download-folder-belongs-to-another-file", @"This download folder belongs to another file."))];return;
    }
    self.metadata=stored?[stored mutableCopy]:[@{@"FormatVersion":@1,@"SourceURL":self.sourceURL.absoluteString} mutableCopy];
    for(NSString *key in @[@"Length",@"Complete"])if(self.metadata[key] && ![self.metadata[key] isKindOfClass:NSNumber.class]) {
        [self finish:nil error:DownloadError(VIMLocalized(@"download.invalid-download-state", @"Invalid download state."))];return;
    }
    // Recover an interruption between the final rename and completion journal.
    NSDictionary *finished=[fm attributesOfItemAtPath:self.finishedURL.path error:NULL];
    if(![self.metadata[@"Complete"] boolValue] && [finished[NSFileType] isEqual:NSFileTypeRegular] &&
        [finished[NSFileSize] longLongValue]>0 && [finished[NSFileSize] isEqual:self.metadata[@"Length"]]) {
        self.metadata[@"Complete"]=@YES;[self.metadata removeObjectForKey:@"Remaining"];
        if(![self saveMetadata:&error]) { [self finish:nil error:error];return; }
    }
    if([self.metadata[@"Complete"] boolValue]) {
        NSDictionary *attributes=[fm attributesOfItemAtPath:self.finishedURL.path error:NULL];
        if([attributes[NSFileType] isEqual:NSFileTypeRegular] && [attributes[NSFileSize] longLongValue]>0 &&
            [attributes[NSFileSize] isEqual:self.metadata[@"Length"]]) {
            [self reportState:VIMDownloadStateVerifying delay:0];
            BOOL verified=[VIMInstallerSource verifyFile:self.finishedURL source:self.sourceURL error:&error];
            if(self.pauseRequested){self.pausing=YES;[self finish:nil error:nil];}
            else [self finish:verified?self.finishedURL:nil error:error];return;
        }
        if(!finished) {
            // Preparation retired the completed payload. A crash between its
            // unlink and metadata removal must not make this URL unresumable.
            [self.metadata removeObjectsForKeys:@[@"Complete",@"Length",@"ETag",@"LastModified",@"Remaining"]];
            if(![self saveMetadata:&error]){[self finish:nil error:error];return;}
        } else { [self finish:nil error:DownloadError(VIMLocalized(@"download.the-cached-installer-is-incomplete-remove-this-download-through-the", @"The cached installer is incomplete. Remove this download through the app before retrying."))];return; }
    }
    self.file=open(self.partialURL.fileSystemRepresentation,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    struct stat st;
    if(self.file<0||flock(self.file,LOCK_EX|LOCK_NB)||fstat(self.file,&st)||!S_ISREG(st.st_mode)) {
        [self finish:nil error:DownloadError(VIMLocalized(@"download.cannot-open-this-download-or-another-process-is-using-it", @"Cannot open this download, or another process is using it."))];return;
    }
    self.received=st.st_size;self.segmented=NO;[self.ranges removeAllObjects];
    if(self.metadata[@"Remaining"] && ![self restoreRanges:st.st_size]) {
        // An unreadable journal cannot say which bytes are real: start over.
        [self.metadata removeObjectsForKeys:@[@"Remaining",@"Length",@"ETag",@"LastModified"]];
        if(ftruncate(self.file,0)) { [self finish:nil error:DownloadError(VIMLocalized(@"download.could-not-restart-the-partial-download", @"Could not restart the partial download."))];return; }
        self.received=0;
    }
    [self beginAttempt];
}
- (BOOL)restoreRanges:(int64_t)size {
    NSArray *remaining=self.metadata[@"Remaining"];
    int64_t length=[self.metadata[@"Length"] longLongValue];
    if(![remaining isKindOfClass:NSArray.class]||![self resumeValidator].length||length<=0||length>VIMDownloadMaximumLength||size>length)return NO;
    int64_t previous=0,missing=0;NSMutableArray *ranges=[NSMutableArray array];
    for(NSArray *pair in remaining) {
        if(![pair isKindOfClass:NSArray.class]||pair.count!=2||![pair[0] isKindOfClass:NSNumber.class]||![pair[1] isKindOfClass:NSNumber.class])return NO;
        int64_t next=[pair[0] longLongValue],end=[pair[1] longLongValue];
        if(next<previous||next>=end||end>length)return NO;
        VIMDownloadRange *range=[VIMDownloadRange new];range.next=next;range.end=end;[ranges addObject:range];
        previous=end;missing+=end-next;
    }
    self.ranges=ranges;self.segmented=YES;self.total=length;self.received=length-missing;
    return YES;
}
- (NSString *)resumeValidator {
    NSString *etag=self.metadata[@"ETag"],*modified=self.metadata[@"LastModified"];
    return [etag isKindOfClass:NSString.class]&&etag.length&&![etag hasPrefix:@"W/"]?etag:
        ([modified isKindOfClass:NSString.class]?modified:nil);
}
- (void)beginAttempt {
    if(self.finished)return;
    if(self.pauseRequested){self.pausing=YES;[self finish:nil error:nil];return;}
    self.failure=nil;self.accepted=NO;self.attemptOffset=self.received;self.workerFailures=0;
    NSUInteger generation=++self.generation;
    NSError *error=nil;
    if(self.segmented) {
        if(!self.ranges.count) { self.accepted=YES;[self completeTransferWithError:nil];return; }
    } else {
        if(self.received>0 && self.received==[self.metadata[@"Length"] longLongValue]) {
            self.accepted=YES;self.total=self.received;
            [self completeTransferWithError:nil];return;
        }
        NSString *validator=[self resumeValidator];
        if(self.received && !validator.length) {
            if(ftruncate(self.file,0)) { [self finish:nil error:DownloadError(VIMLocalized(@"download.could-not-restart-the-partial-download", @"Could not restart the partial download."))];return; }
            self.received=0;
        }
        // A single connection appends from the end of the contiguous file.
        VIMDownloadRange *range=[VIMDownloadRange new];range.next=self.received;range.end=-1;
        [self.ranges removeAllObjects];[self.ranges addObject:range];
    }
    if(![self saveMetadata:&error]) { [self finish:nil error:error];return; }
    NSURL *mapped=[VIMInstallerCatalog downloadURLForAppleURL:self.sourceURL];
    BOOL mirror=![mapped isEqual:self.sourceURL];
    self.authorizedRecovery=!mirror&&[VIMInstallerSource isMavericksRecoveryAsset:self.sourceURL];
    NSURL *actual=mirror?mapped:[VIMInstallerSource transportURLForSourceURL:self.sourceURL retryAttempt:self.totalRetries];
    [self reportState:VIMDownloadStateAuthorizing delay:0];
    __weak typeof(self) weakSelf=self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
        NSError *failure=nil;
        NSDictionary *headers=mirror?@{}:[VIMInstallerSource headersForURL:self.sourceURL cancelled:^BOOL{
            typeof(self) current=weakSelf;
            return !current||current.pauseRequested||current.generation!=generation;
        } error:&failure];
        [self.queue addOperationWithBlock:^{
            if(self.finished||generation!=self.generation)return;
            if(self.pauseRequested){self.pausing=YES;[self finish:nil error:nil];return;}
            if(!headers){[self completeTransferWithError:failure];return;}
            // Development mirrors keep to the mirror unless a test serves metadata.
            BOOL archive=[VIMInstallerSource isArchiveDownload:self.sourceURL]&&!self.authorizedRecovery&&
                (!mirror||[NSUserDefaults.standardUserDefaults stringForKey:@"VIMArchiveMetadataServer"].length);
            if(!archive||self.archiveURL){[self startRequestsAtURL:self.archiveURL?:actual headers:headers];return;}
            [self startRequestsAtFastestArchiveServer:actual headers:headers generation:generation];
        }];
    });
}
/// The Internet Archive often redirects to a distant cache. Use whichever of
/// it and the item's own servers is fastest now for the same file.
- (void)startRequestsAtFastestArchiveServer:(NSURL *)transport headers:(NSDictionary *)headers generation:(NSUInteger)generation {
    NSString *etag=self.metadata[@"ETag"];int64_t length=[self.metadata[@"Length"] longLongValue];
    __weak typeof(self) weakSelf=self;
    [VIMInstallerSource fastestArchiveURLForSource:self.sourceURL transport:transport
        etag:[etag isKindOfClass:NSString.class]&&![etag hasPrefix:@"W/"]?etag:nil length:length>0?length:-1
        cancelled:^BOOL{ typeof(self) current=weakSelf;return !current||current.pauseRequested||current.generation!=generation; }
        completion:^(NSURL *URL,NSDictionary *speeds){
            typeof(self) current=weakSelf;
            [current.queue addOperationWithBlock:^{
                if(current.finished||generation!=current.generation)return;
                if(current.pauseRequested){current.pausing=YES;[current finish:nil error:nil];return;}
                current.archiveURL=URL;
                [current startRequestsAtURL:URL headers:headers];
            }];
        }];
}
/// Whether this transfer may open more than one connection at all.
- (BOOL)allowsMultipleConnections {
    // Authorized recovery tokens are bound to one request flow, and cookies
    // must not be replayed beyond the redirects the single transfer vets.
    return !self.multipleConnectionsDisabled&&!self.authorizedRecovery&&![self.authorizationHeaders[@"Cookie"] length]&&
        [VIMDownload configuredConnections]>1;
}
- (void)startRequestsAtURL:(NSURL *)actual headers:(NSDictionary *)headers {
    self.authorizationHeaders=[headers copy];self.requestURL=actual;
    self.connectionLimit=self.allowsMultipleConnections?[VIMDownload configuredConnections]:1;
    if(self.learnedLimit)self.connectionLimit=MIN(self.connectionLimit,self.learnedLimit);
    if(self.segmented) { [self scheduleWorkers];return; }
    [self startWorker:[self newWorker] range:self.ranges.firstObject];
}
- (VIMDownloadWorker *)newWorker {
    NSURLSessionConfiguration *configuration=NSURLSessionConfiguration.ephemeralSessionConfiguration;
    configuration.URLCache=nil;configuration.timeoutIntervalForRequest=30;
    configuration.HTTPShouldSetCookies=NO;
    configuration.timeoutIntervalForResource=7*24*3600;
    VIMDownloadWorker *worker=[VIMDownloadWorker new];
    worker.session=[NSURLSession sessionWithConfiguration:configuration delegate:self delegateQueue:self.queue];
    [self.workers addObject:worker];
    return worker;
}
- (VIMDownloadWorker *)workerForSession:(NSURLSession *)session {
    for(VIMDownloadWorker *worker in self.workers)if(worker.session==session)return worker;
    return nil;
}
- (void)retireWorker:(VIMDownloadWorker *)worker {
    if(worker.range.worker==worker)worker.range.worker=nil;
    worker.range=nil;worker.task=nil;
    [worker.session invalidateAndCancel];worker.session=nil;
    [self.workers removeObject:worker];
}
- (void)cancelWorkers {
    for(VIMDownloadWorker *worker in [self.workers copy])[self retireWorker:worker];
}
- (void)startWorker:(VIMDownloadWorker *)worker range:(VIMDownloadRange *)range {
    worker.range=range;range.worker=worker;worker.accepted=NO;worker.failure=nil;
    // A split range's requested end is fixed now. If a later split shrinks the
    // range, the worker stops at the new end and cancels the rest.
    worker.requestedEnd=self.segmented?range.end:-1;
    NSMutableURLRequest *request=[NSMutableURLRequest requestWithURL:self.requestURL cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:30];
    [request setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
    // A debug loopback mirror serves already cached bytes, so it neither
    // needs nor should receive an Apple recovery token. The original source
    // remains authoritative for approval, resumability and digest checking.
    for(NSString *key in self.authorizationHeaders)[request setValue:self.authorizationHeaders[key] forHTTPHeaderField:key];
    if(self.segmented) {
        [request setValue:[NSString stringWithFormat:@"bytes=%lld-%lld",range.next,range.end-1] forHTTPHeaderField:@"Range"];
        [request setValue:[self resumeValidator] forHTTPHeaderField:@"If-Range"];
    } else if(range.next) {
        [request setValue:[NSString stringWithFormat:@"bytes=%lld-",range.next] forHTTPHeaderField:@"Range"];
        [request setValue:[self resumeValidator] forHTTPHeaderField:@"If-Range"];
    }
    worker.task=[worker.session dataTaskWithRequest:request];[worker.task resume];
}
/// A range for a free connection: an unclaimed one first, otherwise the back
/// half of the largest range another connection is still fetching.
- (VIMDownloadRange *)nextRange {
    VIMDownloadRange *unclaimed=nil,*largest=nil;
    for(VIMDownloadRange *range in self.ranges) {
        if(range.end<0)continue;
        if(!range.worker) { if(!unclaimed||range.end-range.next>unclaimed.end-unclaimed.next)unclaimed=range; }
        else if(!largest||range.end-range.next>largest.end-largest.next)largest=range;
    }
    if(unclaimed)return unclaimed;
    if(!largest||largest.end-largest.next<2*VIMDownloadMinimumPiece)return nil;
    int64_t middle=largest.next+(largest.end-largest.next)/2;
    VIMDownloadRange *split=[VIMDownloadRange new];split.next=middle;split.end=largest.end;
    largest.end=middle;[self.ranges addObject:split];
    return split;
}
- (void)scheduleWorkers {
    if(self.finished)return;
    for(VIMDownloadWorker *worker in [self.workers copy]) {
        if(worker.task||worker.waiting)continue;
        VIMDownloadRange *range=self.workers.count<=self.connectionLimit?[self nextRange]:nil;
        if(range)[self startWorker:worker range:range];else [self retireWorker:worker];
    }
    while(self.workers.count<self.connectionLimit) {
        VIMDownloadRange *range=[self nextRange];if(!range)break;
        [self startWorker:[self newWorker] range:range];
    }
    if(!self.workers.count) {
        if(!self.ranges.count)[self completeTransferWithError:nil];
        else [self completeTransferWithError:[NSError errorWithDomain:@"VirtualIntelMac.Download" code:3 userInfo:@{NSLocalizedDescriptionKey:VIMLocalized(@"download.the-installer-download-did-not-finish-completely", @"The installer download did not finish completely.")}]];
    }
}
/// Start fetching the payload in ranges once the first response proves the
/// server can serve them and identifies the exact file to combine.
- (BOOL)canSplitAfterResponse:(NSHTTPURLResponse *)http {
    if(!self.allowsMultipleConnections||self.total<0||![self resumeValidator].length)return NO;
    if(self.total-self.received<2*VIMDownloadMinimumPiece)return NO;
    NSString *ranges=[http valueForHTTPHeaderField:@"Accept-Ranges"].lowercaseString;
    return http.statusCode==206||[ranges containsString:@"bytes"];
}
/// The payload changed, or the server ignored ranges: keep nothing from the
/// split transfer and fetch the whole file again. A server that ignores
/// ranges, or a second restart, leaves the rest to one connection.
- (void)restartFromBeginning:(BOOL)rangesIgnored {
    [self cancelWorkers];[self.ranges removeAllObjects];
    self.segmented=NO;
    if(rangesIgnored||++self.restarts>1)self.multipleConnectionsDisabled=YES;
    [self.metadata removeObjectsForKeys:@[@"Remaining",@"Length",@"ETag",@"LastModified"]];
    if(ftruncate(self.file,0)) { [self finish:nil error:DownloadError(VIMLocalized(@"download.could-not-restart-the-partial-download", @"Could not restart the partial download."))];return; }
    self.received=0;self.total=-1;
    [self beginAttempt];
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveResponse:(NSURLResponse *)response completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    VIMDownloadWorker *worker=[self workerForSession:session];
    if(!worker||task!=worker.task||!worker.range||self.finished||self.pauseRequested||self.failure){completionHandler(NSURLSessionResponseCancel);return;}
    NSHTTPURLResponse *http=[response isKindOfClass:NSHTTPURLResponse.class]?(id)response:nil;
    if(self.segmented){[self acceptRangeResponse:http worker:worker completionHandler:completionHandler];return;}
    int64_t offset=self.received;
    BOOL valid=http && (http.statusCode==200||http.statusCode==206);
    self.total=response.expectedContentLength;
    if(valid && http.statusCode==206) {
        NSString *range=[http valueForHTTPHeaderField:@"Content-Range"];
        long long first=-1,last=-1,total=-1;char extra;
        valid=range && sscanf(range.UTF8String,"bytes %lld-%lld/%lld%c",&first,&last,&total,&extra)==3 &&
            first==offset && last>=first && total>last && total<=VIMDownloadMaximumLength && last==total-1;
        self.total=total;
        NSString *previous=self.metadata[@"ETag"],*current=[http valueForHTTPHeaderField:@"ETag"];
        if([previous isKindOfClass:NSString.class] && previous.length && ![previous hasPrefix:@"W/"] && current && ![previous isEqual:current])valid=NO;
    } else if(valid) {
        // If-Range mismatch or ignored Range: replace, never append a full body.
        if(offset && ftruncate(self.file,0))valid=NO;
        self.received=0;
    }
    NSString *encoding=[http valueForHTTPHeaderField:@"Content-Encoding"];
    if(encoding.length && ![encoding.lowercaseString isEqual:@"identity"])valid=NO;
    if(self.total>VIMDownloadMaximumLength)valid=NO;
    if(!valid) {
        self.failure=[NSError errorWithDomain:@"VirtualIntelMac.Download" code:2 userInfo:
            [VIMInstallerSource errorInfoForHTTPResponse:http message:
                [NSString stringWithFormat:VIMLocalized(@"download.the-server-returned-an-invalid-download-response-http-ld", @"The server returned an invalid download response (HTTP %ld)."),http.statusCode]]];
        completionHandler(NSURLSessionResponseCancel);return;
    }
    NSString *etag=[http valueForHTTPHeaderField:@"ETag"],*modified=[http valueForHTTPHeaderField:@"Last-Modified"];
    if(etag)self.metadata[@"ETag"]=etag;else [self.metadata removeObjectForKey:@"ETag"];
    if(modified)self.metadata[@"LastModified"]=modified;else [self.metadata removeObjectForKey:@"LastModified"];
    self.metadata[@"Length"]=@(self.total);
    worker.range.next=self.received;worker.range.end=self.total>=0?self.total:-1;
    BOOL split=[self canSplitAfterResponse:http];
    if(split) {
        // Later connections go straight to where any redirect led, so that
        // every range comes from the same server and copy of the file.
        if(http.URL && [http.URL.scheme isEqual:self.requestURL.scheme])self.requestURL=http.URL;
        self.segmented=YES;
    }
    NSError *error=nil;
    if(!(split?[self checkpoint:&error]:[self saveMetadata:&error])) { self.failure=error;completionHandler(NSURLSessionResponseCancel);return; }
    self.accepted=worker.accepted=worker.served=YES;worker.retries=0;
    // Publish the accepted size/resume offset before waiting for body bytes.
    // Authentication and CDN headers can arrive well before a large payload.
    [self reportProgress];
    completionHandler(NSURLSessionResponseAllow);
    if(split)[self scheduleWorkers];
}
- (void)acceptRangeResponse:(NSHTTPURLResponse *)http worker:(VIMDownloadWorker *)worker completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    VIMDownloadRange *range=worker.range;
    NSString *previousTag=self.metadata[@"ETag"],*currentTag=[http valueForHTTPHeaderField:@"ETag"];
    NSString *previousDate=self.metadata[@"LastModified"],*currentDate=[http valueForHTTPHeaderField:@"Last-Modified"];
    BOOL strong=[previousTag isKindOfClass:NSString.class]&&previousTag.length&&![previousTag hasPrefix:@"W/"];
    BOOL changed=strong?(currentTag&&![previousTag isEqual:currentTag]):
        ([previousDate isKindOfClass:NSString.class]&&currentDate&&![previousDate isEqual:currentDate]);
    if(http.statusCode==200||changed) {
        // If-Range found a different file, or ranges are not honoured: the
        // bytes already saved cannot be combined with this response.
        completionHandler(NSURLSessionResponseCancel);[self restartFromBeginning:!changed];return;
    }
    BOOL valid=http.statusCode==206;
    if(valid) {
        NSString *contentRange=[http valueForHTTPHeaderField:@"Content-Range"];
        long long first=-1,last=-1,total=-1;char extra;
        valid=contentRange && sscanf(contentRange.UTF8String,"bytes %lld-%lld/%lld%c",&first,&last,&total,&extra)==3 &&
            first==range.next && last>=first && total==self.total && last<worker.requestedEnd;
    }
    NSString *encoding=[http valueForHTTPHeaderField:@"Content-Encoding"];
    if(encoding.length && ![encoding.lowercaseString isEqual:@"identity"])valid=NO;
    if(!valid) {
        worker.failure=[NSError errorWithDomain:@"VirtualIntelMac.Download" code:2 userInfo:
            [VIMInstallerSource errorInfoForHTTPResponse:http message:
                [NSString stringWithFormat:VIMLocalized(@"download.the-server-returned-an-invalid-download-response-http-ld", @"The server returned an invalid download response (HTTP %ld)."),http.statusCode]]];
        completionHandler(NSURLSessionResponseCancel);return;
    }
    worker.accepted=worker.served=YES;worker.retries=0;
    if(!self.accepted) { self.accepted=YES;[self reportProgress]; }
    completionHandler(NSURLSessionResponseAllow);
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data {
    VIMDownloadWorker *worker=[self workerForSession:session];
    if(!worker||task!=worker.task||self.finished||self.pauseRequested||!worker.accepted||worker.failure||self.failure)return;
    VIMDownloadRange *range=worker.range;if(!range)return;
    size_t remaining=data.length;
    if(self.segmented) {
        // A split may have moved this range's end below what was requested.
        remaining=(size_t)MIN((int64_t)remaining,range.end-range.next);
    } else if(self.received>VIMDownloadMaximumLength-(int64_t)data.length ||
        (self.total>=0 && (int64_t)data.length>self.total-self.received)) {
        self.failure=DownloadError(VIMLocalized(@"download.the-download-exceeded-its-expected-length", @"The download exceeded its expected length."));[task cancel];return;
    }
    const uint8_t *bytes=data.bytes;
    while(remaining) {
        ssize_t n=pwrite(self.file,bytes,remaining,range.next);
        if(n<0&&errno==EINTR)continue;
        if(n<=0) {
            NSError *error=DownloadError(VIMLocalized(@"download.could-not-save-the-download-check-available-disk-space", @"Could not save the download. Check available disk space."));
            if(!self.segmented){self.failure=error;[task cancel];return;}
            // A full disk fails every connection: stop the whole transfer.
            [self cancelWorkers];[self completeTransferWithError:error];return;
        }
        bytes+=n;remaining-=n;self.received+=n;range.next+=n;
    }
    CFAbsoluteTime now=CFAbsoluteTimeGetCurrent();
    if(now-self.lastProgress>=0.2) { self.lastProgress=now;[self reportProgress]; }
    if(!self.segmented)return;
    if(range.next>=range.end) {
        [self.ranges removeObject:range];range.worker=nil;worker.range=nil;
        // A bounded request that ends here completes on its own; otherwise
        // stop the server sending bytes another connection now owns.
        if(worker.requestedEnd!=range.end)[task cancel];
    }
    if(now-self.lastCheckpoint>=VIMDownloadCheckpointInterval) {
        NSError *error=nil;
        if(![self checkpoint:&error]) { [self cancelWorkers];[self completeTransferWithError:error];return; }
    }
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
    completionHandler:(void (^)(NSURLRequest *))completionHandler {
    VIMDownloadWorker *worker=[self workerForSession:session];
    if(!worker||task!=worker.task||self.finished||self.pauseRequested){completionHandler(nil);return;}
    if(self.authorizedRecovery||[self.authorizationHeaders[@"Cookie"] length]) {
        if(![VIMInstallerSource isRecoveryTransportURL:request.URL forSourceURL:self.sourceURL]) {
            self.failure=DownloadError(VIMLocalized(@"download.unsupported-redirect", @"The download server redirected to an unsupported location."));
            completionHandler(nil);return;
        }
        NSMutableURLRequest *redirect=[request mutableCopy];
        [redirect setValue:self.authorizationHeaders[@"Cookie"] forHTTPHeaderField:@"Cookie"];
        completionHandler(redirect);return;
    }
    completionHandler(request);
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    VIMDownloadWorker *worker=[self workerForSession:session];
    if(!worker||task!=worker.task||self.finished)return;
    if(!self.segmented) { [self completeTransferWithError:error];return; }
    worker.task=nil;
    if(!worker.range) { [self scheduleWorkers];return; } // Its range is complete.
    VIMDownloadRange *range=worker.range;range.worker=nil;worker.range=nil;
    error=worker.failure?:error;
    if(!error) { [self scheduleWorkers];return; } // A short but valid response: fetch the rest.
    if(self.pauseRequested||self.pausing) { [self completeTransferWithError:nil];return; }
    self.workerFailures++;
    BOOL budget=self.workerFailures<=4*[VIMDownload configuredConnections];
    if(worker.served&&budget&&[self isRetryableError:error]) {
        // A connection that was transferring hit a dropped connection, or a
        // server still counting its last request: keep its range and retry.
        [self retryWorker:worker range:range error:error];return;
    }
    [self retireWorker:worker];
    if(!self.workers.count) {
        // Every connection failed: retry the whole attempt with backoff.
        [self completeTransferWithError:error];return;
    }
    // Others are still transferring. A server refusing a new connection is
    // limiting connections per client: stay at the number it serves.
    self.connectionLimit=self.learnedLimit=MAX((NSUInteger)1,self.workers.count);
    [self scheduleWorkers];
}
- (void)retryWorker:(VIMDownloadWorker *)worker range:(VIMDownloadRange *)range error:(NSError *)error {
    worker.retries++;worker.waiting=YES;worker.range=range;range.worker=worker;
    NSTimeInterval delay=MIN(10.,[self retryDelayForError:error consecutiveRetry:worker.retries]);
    NSUInteger generation=self.generation;
    __weak typeof(self) weakSelf=self;__weak VIMDownloadWorker *weakWorker=worker;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(delay*NSEC_PER_SEC)),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
        typeof(self) self=weakSelf;if(!self)return;
        [self.queue addOperationWithBlock:^{
            VIMDownloadWorker *worker=weakWorker;
            if(self.finished||generation!=self.generation||!worker||![self.workers containsObject:worker]||!worker.waiting)return;
            worker.waiting=NO;
            // The range may have been finished meanwhile by another connection's split.
            if(worker.range&&[self.ranges containsObject:worker.range]&&worker.range.next<worker.range.end)
                [self startWorker:worker range:worker.range];
            else { worker.range=nil;[self scheduleWorkers]; }
        }];
    });
}
- (BOOL)isRetryableError:(NSError *)error {
    for(NSUInteger depth=0;error&&depth<8;depth++,error=error.userInfo[NSUnderlyingErrorKey]) {
        if([error.domain isEqual:NSURLErrorDomain]) {
            switch(error.code) {
                case NSURLErrorTimedOut:case NSURLErrorNetworkConnectionLost:case NSURLErrorCannotConnectToHost:
                case NSURLErrorCannotFindHost:case NSURLErrorDNSLookupFailed:case NSURLErrorNotConnectedToInternet:return YES;
                default:break;
            }
        }
        NSInteger status=[error.userInfo[VIMInstallerHTTPStatusKey] integerValue];
        if([@[@408,@429,@500,@502,@503,@504] containsObject:@(status)])return YES;
        if([error.domain isEqual:@"VirtualIntelMac.Download"]&&error.code==3)return YES;
    }
    return NO;
}
- (NSTimeInterval)retryDelayForError:(NSError *)error consecutiveRetry:(NSUInteger)retry {
    NSTimeInterval delay=MIN(30.,pow(2.,MIN(retry-1,(NSUInteger)5)))*(.8+arc4random_uniform(401)/1000.);
    delay=MIN(30.,delay);
    for(NSUInteger depth=0;error&&depth<8;depth++,error=error.userInfo[NSUnderlyingErrorKey]) {
        NSDate *date=error.userInfo[VIMInstallerRetryAfterKey];
        if([date isKindOfClass:NSDate.class])delay=MAX(delay,date.timeIntervalSinceNow);
    }
    return delay;
}
- (BOOL)recoverFromError:(NSError *)error {
    BOOL refresh=[error.domain isEqual:@"VirtualIntelMac.Download"]&&
        [error.userInfo[VIMInstallerHTTPStatusKey] integerValue]==403&&
        self.authorizedRecovery&&!self.refreshedAuthorization;
    if(!refresh&&![self isRetryableError:error])return NO;
    if(self.received-self.attemptOffset>=1024*1024)self.consecutiveRetries=0;
    if(self.consecutiveRetries>=6||self.totalRetries>=20)return NO;
    NSTimeInterval delay=[self retryDelayForError:error consecutiveRetry:self.consecutiveRetries+1];
    if(!isfinite(delay)||delay<0||delay>300)return NO;
    [self cancelWorkers];
    NSError *saveError=nil;
    if(self.file>=0&&(self.segmented?![self checkpoint:&saveError]:fsync(self.file)!=0)) {
        [self finish:nil error:DownloadError(VIMLocalized(@"download.partial-save-failed", @"Could not save the partial download to disk."))];return YES;
    }
    if(refresh)self.refreshedAuthorization=YES;
    self.consecutiveRetries++;self.totalRetries++;
    self.archiveURL=nil; // The chosen server may be the one failing: choose again.
    self.authorizationHeaders=nil;
    self.failure=nil;self.accepted=NO;
    NSUInteger generation=++self.generation;
    [self reportState:VIMDownloadStateWaitingToRetry delay:delay];
    __weak typeof(self) weakSelf=self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(delay*NSEC_PER_SEC)),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
        typeof(self) self=weakSelf;if(!self)return;
        [self.queue addOperationWithBlock:^{
            if(!self.finished&&generation==self.generation)[self beginAttempt];
        }];
    });
    return YES;
}
- (void)completeTransferWithError:(NSError *)error {
    if(self.finished)return;
    error=self.failure?:error;
    if(self.pauseRequested||self.pausing) {self.pausing=YES;[self finish:nil error:nil];return;}
    if(!error && (!self.accepted || !self.received || (self.total>=0&&self.received!=self.total) || (self.segmented&&self.ranges.count)))
        error=[NSError errorWithDomain:@"VirtualIntelMac.Download" code:3 userInfo:@{NSLocalizedDescriptionKey:VIMLocalized(@"download.the-installer-download-did-not-finish-completely", @"The installer download did not finish completely.")}];
    if(error&&[self recoverFromError:error])return;
    [self cancelWorkers];
    if(!error && fsync(self.file))error=DownloadError(VIMLocalized(@"download.could-not-flush-the-completed-download-to-disk", @"Could not flush the completed download to disk."));
    if(!error)[self reportState:VIMDownloadStateVerifying delay:0];
    BOOL verified=!error&&[VIMInstallerSource verifyFile:self.partialURL source:self.sourceURL error:&error];
    if(self.pauseRequested){self.pausing=YES;[self finish:nil error:nil];return;}
    if(!verified) {
        // Retain the failed bytes for diagnosis; never publish them as complete.
        [self finish:nil error:error];return;
    }
    if(!error) {
        if(![NSFileManager.defaultManager moveItemAtURL:self.partialURL toURL:self.finishedURL error:&error]) { [self finish:nil error:error];return; }
        self.segmented=NO;[self.ranges removeAllObjects];[self.metadata removeObjectForKey:@"Remaining"];
        self.metadata[@"Complete"]=@YES;self.metadata[@"Length"]=@(self.received);
        [self saveMetadata:&error];
    }
    [self finish:error?nil:self.finishedURL error:error];
}
- (void)pause {
    NSAssert(NSThread.isMainThread,@"Download lifecycle is main-thread owned");
    if(!self.active)return;
    self.pauseRequested=YES;
    [self.queue addOperationWithBlock:^{
        if(self.finished)return;
        self.pausing=YES;[self finish:nil error:nil];
    }];
}
- (void)finish:(NSURL *)file error:(NSError *)error {
    if(self.finished)return;
    self.finished=YES;self.generation++;
    [self cancelWorkers];
    if(self.file>=0) {
        // Record the ranges still missing so the next start resumes them.
        if(self.segmented)[self checkpoint:NULL];else fsync(self.file);
        close(self.file);self.file=-1;
    }
    if(self.lockFile>=0) { close(self.lockFile);self.lockFile=-1; }
    self.authorizationHeaders=nil;
    BOOL paused=self.pausing;
    dispatch_async(dispatch_get_main_queue(), ^{
        self.active=NO;void (^completion)(NSURL *,NSError *,BOOL)=self.completion;self.completion=nil;
        if(completion)completion(file,error,paused);
    });
}
@end
