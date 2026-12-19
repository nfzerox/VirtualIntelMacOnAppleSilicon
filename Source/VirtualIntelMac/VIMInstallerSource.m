#import "VIMLocalization.h"
#import "VIMInstallerSource.h"
#import "VIMInstallerCatalog.h"
#import <CommonCrypto/CommonDigest.h>
#import <Security/Security.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

NSString *const VIMInstallerHTTPStatusKey=@"HTTPStatus";
NSString *const VIMInstallerRetryAfterKey=@"RetryAfter";

static NSString *Hex(NSData *data) {
    NSMutableString *value=[NSMutableString new];
    const unsigned char *bytes=data.bytes;
    for(NSUInteger i=0;i<data.length;i++)[value appendFormat:@"%02X",bytes[i]];
    return value;
}
static NSData *Unhex(NSString *text) {
    if(!text.length||text.length%2||[text rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdefABCDEF"].invertedSet].location!=NSNotFound)return nil;
    NSMutableData *data=[NSMutableData dataWithLength:text.length/2];unsigned char *bytes=data.mutableBytes;
    for(NSUInteger i=0;i<data.length;i++){unsigned value=0;[[NSScanner scannerWithString:[text substringWithRange:NSMakeRange(i*2,2)]] scanHexInt:&value];bytes[i]=value;}
    return data;
}
static NSData *SHA(NSData *data) {unsigned char digest[CC_SHA256_DIGEST_LENGTH];CC_SHA256(data.bytes,(CC_LONG)data.length,digest);return [NSData dataWithBytes:digest length:sizeof(digest)];}
static BOOL SourceFailure(NSError **error,NSString *message) {
    if(error)*error=[NSError errorWithDomain:@"VirtualIntelMac.InstallerSource" code:1 userInfo:@{NSLocalizedDescriptionKey:message}];return NO;
}
// Only small recovery control messages use this blocking worker bridge. Large
// downloads always use VIMDownload's streaming, cancellable persistent transfer.
static NSData *RecoveryRequest(NSURLSession *session,NSMutableURLRequest *request,NSHTTPURLResponse **response,BOOL (^cancelled)(void),NSError **error) {
    __block NSData *body;__block NSHTTPURLResponse *http;__block NSError *failure;
    dispatch_semaphore_t done=dispatch_semaphore_create(0);
    [[session dataTaskWithRequest:request completionHandler:^(NSData *data,NSURLResponse *reply,NSError *issue){
        body=data;http=[reply isKindOfClass:NSHTTPURLResponse.class]?(id)reply:nil;failure=issue;dispatch_semaphore_signal(done);
    }] resume];
    while(dispatch_semaphore_wait(done,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/10))) {
        if(cancelled&&cancelled()) {
            [session invalidateAndCancel];
            if(error)*error=[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorCancelled userInfo:nil];
            return nil;
        }
    }
    if(failure||http.statusCode!=200||body.length>65536){
        NSMutableDictionary *info=[[VIMInstallerSource errorInfoForHTTPResponse:http
            message:VIMLocalized(@"installersource.apple-s-recovery-service-could-not-authorize-the-mavericks-download", @"Apple’s recovery service could not authorize the Mavericks download. Your partial download is saved; try again later.")] mutableCopy];
        if(failure)info[NSUnderlyingErrorKey]=failure;
        if(error)*error=[NSError errorWithDomain:@"VirtualIntelMac.InstallerSource" code:1 userInfo:info];
        return nil;
    }
    if(response)*response=http;return body;
}
@implementation VIMInstallerSource
+ (NSDictionary *)errorInfoForHTTPResponse:(NSHTTPURLResponse *)response message:(NSString *)message {
    NSMutableDictionary *info=[@{NSLocalizedDescriptionKey:message} mutableCopy];
    if(response)info[VIMInstallerHTTPStatusKey]=@(response.statusCode);
    NSString *value=[response valueForHTTPHeaderField:@"Retry-After"];
    if(value.length) {
        NSScanner *scanner=[NSScanner scannerWithString:value];long long seconds=0;
        if([scanner scanLongLong:&seconds]&&scanner.isAtEnd&&seconds>=0)
            info[VIMInstallerRetryAfterKey]=[NSDate dateWithTimeIntervalSinceNow:MIN((double)seconds,86400.*365)];
        else {
            NSDateFormatter *formatter=[NSDateFormatter new];formatter.locale=[[NSLocale alloc] initWithLocaleIdentifier:@"en_US_POSIX"];
            formatter.timeZone=[NSTimeZone timeZoneForSecondsFromGMT:0];formatter.dateFormat=@"EEE, dd MMM yyyy HH:mm:ss z";
            NSDate *date=[formatter dateFromString:value];if(date)info[VIMInstallerRetryAfterKey]=date;
        }
    }
    return info;
}
+ (NSURL *)transportURLForSourceURL:(NSURL *)URL retryAttempt:(NSUInteger)retry {
    if(![self isMavericksRecoveryAsset:URL]||retry%2==0)return URL;
    NSURLComponents *candidate=[NSURLComponents componentsWithURL:URL resolvingAgainstBaseURL:NO];
    candidate.host=@"oscdn.apple.com.edgesuite.net";return candidate.URL;
}
+ (BOOL)isRecoveryTransportURL:(NSURL *)URL forSourceURL:(NSURL *)source {
    return [self isMavericksRecoveryAsset:source]&&[URL.scheme isEqual:@"http"]&&
        [@[@"oscdn.apple.com",@"oscdn.apple.com.edgesuite.net"] containsObject:URL.host?:@""]&&
        !URL.user&&!URL.password&&!URL.port&&!URL.query&&!URL.fragment&&
        [[NSURLComponents componentsWithURL:URL resolvingAgainstBaseURL:NO].percentEncodedPath
            isEqual:[NSURLComponents componentsWithURL:source resolvingAgainstBaseURL:NO].percentEncodedPath];
}
+ (BOOL)isMainlandChinaTimeZone:(NSString *)timeZone {
    return [@[@"Asia/Shanghai",@"Asia/Chongqing",@"Asia/Chungking",@"Asia/Harbin",@"Asia/Urumqi",@"Asia/Kashgar",@"PRC"] containsObject:timeZone];
}
+ (BOOL)shouldExplainArchiveFailure:(NSError *)error source:(NSURL *)URL guest:(NSString *)guest
    region:(NSString *)region timeZone:(NSString *)timeZone {
    if(![@[@"tiger",@"leopard",@"snowleopard"] containsObject:guest]||
       !([URL.host.lowercaseString isEqual:@"archive.org"]||[URL.host.lowercaseString hasSuffix:@".archive.org"]))return NO;
    BOOL mainland=[region.uppercaseString isEqual:@"CN"]||
        [self isMainlandChinaTimeZone:timeZone];
    if(!mainland)return NO;
    if([error.domain isEqual:@"VirtualIntelMac.Download"]&&error.code==2)return YES; // HTTP response failure.
    if(![error.domain isEqual:NSURLErrorDomain])return NO;
    switch(error.code){
        case NSURLErrorTimedOut:case NSURLErrorCannotFindHost:case NSURLErrorCannotConnectToHost:
        case NSURLErrorNetworkConnectionLost:case NSURLErrorDNSLookupFailed:case NSURLErrorResourceUnavailable:
        case NSURLErrorNotConnectedToInternet:case NSURLErrorBadServerResponse:
        case NSURLErrorInternationalRoamingOff:case NSURLErrorCallIsActive:case NSURLErrorDataNotAllowed:
        case NSURLErrorSecureConnectionFailed:case NSURLErrorServerCertificateHasBadDate:
        case NSURLErrorServerCertificateUntrusted:case NSURLErrorServerCertificateHasUnknownRoot:
        case NSURLErrorServerCertificateNotYetValid:return YES;
        default:return NO;
    }
}
+ (BOOL)isSnowLeopardRestoreAsset:(NSURL *)URL {
    return [self isRestoreDVDAsset:URL forGuest:@"snowleopard"];
}
+ (BOOL)isRestoreDVDAsset:(NSURL *)URL forGuest:(NSString *)guest {
    return [@[@"tiger",@"leopard",@"snowleopard"] containsObject:guest]&&
        [[VIMInstallerCatalog fileForGuest:guest role:@"diskimage"][@"URL"] isEqual:URL.absoluteString];
}
+ (BOOL)isMavericksRecoveryAsset:(NSURL *)URL {
    return [URL.scheme isEqual:@"http"]&&[URL.host isEqual:@"oscdn.apple.com"]&&
        [URL.path hasPrefix:@"/content/downloads/"]&&[URL.lastPathComponent isEqual:@"InstallESD.dmg"]&&
        !URL.query&&!URL.user&&!URL.password&&!URL.port&&!URL.fragment;
}
+ (BOOL)isApprovedURL:(NSURL *)URL {
    if(URL.user||URL.password||URL.fragment)return NO;
    if([self isMavericksRecoveryAsset:URL])return YES;
    if(![URL.scheme isEqual:@"https"])return NO;
    if([URL.host isEqual:@"archive.org"]||[URL.host hasSuffix:@".archive.org"])
        return ([URL.path hasPrefix:@"/download/"]||[URL.path hasPrefix:@"/0/items/"])&&[URL.pathExtension isEqual:@"dmg"];
    // Period Software Update delivers signed outer tarballs. Authentication
    // of their members belongs to the native installer, before OS mutation.
    NSString *host=URL.host.lowercaseString;
    if([host hasSuffix:@".apple.com"]||[host hasSuffix:@".cdn-apple.com"])
        return [@[@"pkg",@"tar",@"dmg",@"iso"] containsObject:URL.pathExtension.lowercaseString];
    return NO;
}
+ (NSDictionary<NSString *,NSString *> *)headersForURL:(NSURL *)URL error:(NSError **)error {
    return [self headersForURL:URL cancelled:nil error:error];
}
+ (NSDictionary<NSString *,NSString *> *)headersForURL:(NSURL *)URL cancelled:(BOOL (^)(void))cancelled error:(NSError **)error {
    NSAssert(!NSThread.isMainThread,@"Recovery authorization is worker-only");
    if(cancelled&&cancelled()) {
        if(error)*error=[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorCancelled userInfo:nil];return nil;
    }
    if(![self isApprovedURL:URL]){SourceFailure(error,VIMLocalized(@"installersource.this-installer-download-location-is-not-supported", @"This installer download location is not supported."));return nil;}
    if(![self isMavericksRecoveryAsset:URL])return @{};
    NSURLSessionConfiguration *config=NSURLSessionConfiguration.ephemeralSessionConfiguration;
    config.timeoutIntervalForRequest=30;config.timeoutIntervalForResource=60;
    config.HTTPShouldSetCookies=NO;config.URLCache=nil;
    NSURLSession *session=[NSURLSession sessionWithConfiguration:config];
    NSHTTPURLResponse *response=nil;
    NSDictionary *recovery=[VIMInstallerCatalog installerForURL:URL][@"Recovery"];
    NSURL *sessionURL=[NSURL URLWithString:recovery[@"SessionURL"]?:@""],*payloadURL=[NSURL URLWithString:recovery[@"PayloadURL"]?:@""];
    if(!sessionURL||!payloadURL){[session invalidateAndCancel];SourceFailure(error,VIMLocalized(@"installersource.the-installer-catalog-has-no-recovery-service-for-this-download", @"The installer catalog has no recovery service for this download."));return nil;}
    NSMutableURLRequest *request=[NSMutableURLRequest requestWithURL:sessionURL];
    if(!RecoveryRequest(session,request,&response,cancelled,error)){[session invalidateAndCancel];return nil;}
    NSString *server=nil;
    for(NSHTTPCookie *cookie in [NSHTTPCookie cookiesWithResponseHeaderFields:response.allHeaderFields forURL:request.URL])
        if([cookie.name isEqual:@"session"])server=cookie.value;
    NSArray *parts=[server componentsSeparatedByString:@"~"];
    NSData *challenge=parts.count==2?Unhex(parts[1]):nil;
    unsigned char random[8];
    if(!challenge.length||SecRandomCopyBytes(kSecRandomDefault,sizeof(random),random)!=errSecSuccess){[session invalidateAndCancel];SourceFailure(error,VIMLocalized(@"installersource.apple-s-recovery-service-returned-an-invalid-challenge", @"Apple’s recovery service returned an invalid challenge."));return nil;}
    NSData *client=[NSData dataWithBytes:random length:sizeof(random)];
    // Public recovery-compatible identifiers supplied by Mavericks Forever,
    // not this host's hardware identity.
    NSString *board=@"Mac-3CBD00234E554E41",*serial=@"C0243070168G3M91F";
    NSMutableData *key=[client mutableCopy];[key appendData:challenge];[key appendData:Unhex(@"003EE1E6AC14")];
    [key appendData:SHA([[serial stringByAppendingString:board] dataUsingEncoding:NSUTF8StringEncoding])];
    const unsigned char suffix[10]={0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc};[key appendBytes:suffix length:sizeof(suffix)];
    request=[NSMutableURLRequest requestWithURL:payloadURL];
    request.HTTPMethod=@"POST";[request setValue:@"text/plain" forHTTPHeaderField:@"Content-Type"];
    [request setValue:[@"session=" stringByAppendingString:server] forHTTPHeaderField:@"Cookie"];
    request.HTTPBody=[[NSString stringWithFormat:@"cid=%@\nsn=%@\nbid=%@\nk=%@",Hex(client),serial,board,Hex(SHA(key))] dataUsingEncoding:NSUTF8StringEncoding];
    NSData *data=RecoveryRequest(session,request,NULL,cancelled,error);[session finishTasksAndInvalidate];if(!data)return nil;
    NSString *body=[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    NSMutableDictionary *fields=[NSMutableDictionary new];
    for(NSString *line in [body componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
        NSRange colon=[line rangeOfString:@": "];if(colon.location==NSNotFound)continue;
        fields[[line substringToIndex:colon.location]]=[line substringFromIndex:NSMaxRange(colon)];
    }
    NSURLComponents *asset=[NSURLComponents componentsWithString:fields[@"AU"]?:@""];
    // The legacy CDN has no valid HTTPS certificate for oscdn.apple.com.
    // Retain Apple's exact HTTP asset, never disable certificate validation.
    // The configurable catalog's full-payload SHA-256 is mandatory before use.
    NSString *token=fields[@"AT"];
    if(![self isMavericksRecoveryAsset:asset.URL]||![asset.URL isEqual:URL]||!token.length||token.length>8192||
       [token rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound) {
        SourceFailure(error,VIMLocalized(@"installersource.apple-s-recovery-service-did-not-provide-the-expected-mavericks", @"Apple’s recovery service did not provide the expected Mavericks installer."));return nil;
    }
    return @{@"Cookie":[@"AssetToken=" stringByAppendingString:token]};
}
+ (BOOL)verifyFile:(NSURL *)file source:(NSURL *)URL error:(NSError **)error {
    // HTTPS authenticates the current server response. Do not reject a valid
    // replacement merely because a remote plist still pins an older file.
    // The Mavericks HTTP exception still requires its integrity pin.
    if([URL.scheme.lowercaseString isEqual:@"https"])return YES;
    NSString *expected=[VIMInstallerCatalog fileForURL:URL][@"SHA256"];
    if([self isMavericksRecoveryAsset:URL]&&!expected)
        return SourceFailure(error,VIMLocalized(@"installersource.the-recovery-download-has-no-matching-verification-record-in-the", @"The recovery download has no matching verification record in the installer catalog."));
    if(!expected)return YES;
    int fd=open(file.fileSystemRepresentation,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return SourceFailure(error,VIMLocalized(@"installersource.the-downloaded-installer-could-not-be-read", @"The downloaded installer could not be read."));
    CC_SHA256_CTX hash;CC_SHA256_Init(&hash);unsigned char bytes[65536];ssize_t n;
    do{n=read(fd,bytes,sizeof(bytes));if(n>0)CC_SHA256_Update(&hash,bytes,(CC_LONG)n);}while(n>0||(n<0&&errno==EINTR));
    close(fd);if(n<0)return SourceFailure(error,VIMLocalized(@"installersource.the-downloaded-installer-could-not-be-verified", @"The downloaded installer could not be verified."));
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];CC_SHA256_Final(digest,&hash);
    if(![Hex([NSData dataWithBytes:digest length:sizeof(digest)]) isEqual:expected.uppercaseString])
        return SourceFailure(error,VIMLocalized(@"installersource.the-download-did-not-match-the-expected-apple-installer-it", @"The download did not match the expected Apple installer. It was not used. Remove the saved download and try again."));
    return YES;
}
@end

#pragma mark - Internet Archive servers
// The Internet Archive redirects a download to whichever server it chooses,
// often a cache far from the user. Each item also names the servers holding
// the file itself. They serve identical bytes, ETag and length, so a transfer
// may use the fastest of them, including when resuming saved ranges.
static const NSTimeInterval VIMArchiveProbeWindow=2.5;
static const int64_t VIMArchiveProbeBytes=64LL*1024*1024;
@interface VIMArchiveProbe : NSObject <NSURLSessionDataDelegate>
@property(nonatomic) NSURL *URL;
@property(nonatomic) NSURLSession *session;
@property(atomic) int64_t bytes;
@property(atomic) NSInteger status;
@property(atomic,copy) NSString *etag;
@property(atomic) int64_t total;
@property(atomic) BOOL done;
@property(nonatomic,copy) void (^finished)(void);
@end
@implementation VIMArchiveProbe
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveResponse:(NSURLResponse *)response completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    NSHTTPURLResponse *http=[response isKindOfClass:NSHTTPURLResponse.class]?(id)response:nil;
    self.status=http.statusCode;self.etag=[http valueForHTTPHeaderField:@"ETag"];
    long long first=-1,last=-1,total=-1;char extra;NSString *range=[http valueForHTTPHeaderField:@"Content-Range"];
    if(range&&sscanf(range.UTF8String,"bytes %lld-%lld/%lld%c",&first,&last,&total,&extra)==3)self.total=total;
    NSString *encoding=[http valueForHTTPHeaderField:@"Content-Encoding"];
    BOOL usable=http.statusCode==206&&self.total>0&&!(encoding.length&&![encoding.lowercaseString isEqual:@"identity"]);
    completionHandler(usable?NSURLSessionResponseAllow:NSURLSessionResponseCancel);
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data {
    if(!self.done)self.bytes+=data.length;
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error { [self finish]; }
- (void)finish {
    @synchronized(self){ if(self.done)return;self.done=YES; }
    [self.session invalidateAndCancel];
    if(self.finished)self.finished();
}
@end
static BOOL ArchiveHostName(NSString *host) {
    host=host.lowercaseString;
    return [host isEqual:@"archive.org"]||[host hasSuffix:@".archive.org"];
}
/// Development tests only: a loopback metadata server, honoured in debug mode.
static NSURL *ArchiveMetadataOverride(void) {
    NSUserDefaults *defaults=NSUserDefaults.standardUserDefaults;
    if(![defaults boolForKey:@"VIMDebugMode"])return nil;
    NSURL *URL=[NSURL URLWithString:[defaults stringForKey:@"VIMArchiveMetadataServer"]?:@""];
    return [URL.scheme isEqual:@"http"]&&[@[@"127.0.0.1",@"localhost"] containsObject:URL.host?:@""]?URL:nil;
}
/// Patterns are anchored with ^ and $, so a match covers the whole text.
static BOOL Matches(NSString *text,NSString *pattern) {
    return text&&[text rangeOfString:pattern options:NSRegularExpressionSearch].location!=NSNotFound;
}
/// The item identifier and percent-encoded file path of an Internet Archive
/// download URL: /download/ITEM/FILE or /NUMBER/items/ITEM/FILE.
static BOOL ArchiveItem(NSURL *URL,NSString **item,NSString **file) {
    if(!ArchiveHostName(URL.host?:@"")||URL.query||URL.user||URL.password)return NO;
    NSArray<NSString *> *parts=[[NSURLComponents componentsWithURL:URL resolvingAgainstBaseURL:NO].percentEncodedPath componentsSeparatedByString:@"/"];
    NSUInteger start=NSNotFound;
    if(parts.count>=4&&!parts[0].length&&[parts[1] isEqual:@"download"])start=2;
    else if(parts.count>=5&&!parts[0].length&&Matches(parts[1],@"^[0-9]{1,4}$")&&[parts[2] isEqual:@"items"])start=3;
    if(start==NSNotFound||!Matches(parts[start],@"^[A-Za-z0-9][A-Za-z0-9._-]{0,99}$"))return NO;
    NSArray *rest=[parts subarrayWithRange:NSMakeRange(start+1,parts.count-start-1)];
    for(NSString *component in rest)if(!component.length||[component isEqual:@"."]||[component isEqual:@".."])return NO;
    *item=parts[start];*file=[rest componentsJoinedByString:@"/"];
    return YES;
}
@implementation VIMInstallerSource (ArchiveServers)
+ (BOOL)isArchiveDownload:(NSURL *)URL {
    NSString *item,*file;return [URL.scheme isEqual:@"https"]&&ArchiveItem(URL,&item,&file);
}
/// The item's own servers for this file, from its public metadata.
+ (NSArray<NSURL *> *)archiveServersForItem:(NSString *)item file:(NSString *)file timeout:(NSTimeInterval)timeout {
    NSURL *override=ArchiveMetadataOverride();
    NSURLComponents *metadata=[NSURLComponents componentsWithString:override?override.absoluteString:@"https://archive.org"];
    metadata.percentEncodedPath=[@"/metadata/" stringByAppendingString:item];
    NSURLSessionConfiguration *configuration=NSURLSessionConfiguration.ephemeralSessionConfiguration;
    configuration.timeoutIntervalForRequest=timeout;configuration.timeoutIntervalForResource=timeout;configuration.URLCache=nil;
    NSURLSession *session=[NSURLSession sessionWithConfiguration:configuration];
    __block NSData *body=nil;dispatch_semaphore_t done=dispatch_semaphore_create(0);
    [[session dataTaskWithURL:metadata.URL completionHandler:^(NSData *data,NSURLResponse *response,NSError *error){
        if(!error&&[(NSHTTPURLResponse *)response statusCode]==200&&data.length<16*1024*1024)body=data;
        dispatch_semaphore_signal(done);
    }] resume];
    dispatch_semaphore_wait(done,dispatch_time(DISPATCH_TIME_NOW,(int64_t)((timeout+1)*NSEC_PER_SEC)));
    [session invalidateAndCancel];
    NSDictionary *record=body?[NSJSONSerialization JSONObjectWithData:body options:0 error:nil]:nil;
    if(![record isKindOfClass:NSDictionary.class])return @[];
    NSString *directory=record[@"dir"];
    if(![directory isKindOfClass:NSString.class]||!Matches(directory,[NSString stringWithFormat:@"^/[0-9]{1,4}/items/%@$",[NSRegularExpression escapedPatternForString:item]]))return @[];
    NSMutableOrderedSet *hosts=[NSMutableOrderedSet orderedSet];
    for(id value in @[record[@"d1"]?:@"",record[@"d2"]?:@""])if([value isKindOfClass:NSString.class])[hosts addObject:value];
    if([record[@"workable_servers"] isKindOfClass:NSArray.class])for(id value in record[@"workable_servers"])if([value isKindOfClass:NSString.class])[hosts addObject:value];
    NSMutableArray *servers=[NSMutableArray array];
    for(NSString *host in hosts) {
        NSURLComponents *candidate=[NSURLComponents new];
        if(override) {
            // Loopback test servers, written as 127.0.0.1:PORT.
            if(!Matches(host,@"^127\\.0\\.0\\.1:[0-9]{1,5}$"))continue;
            candidate.scheme=@"http";candidate.host=@"127.0.0.1";candidate.port=@([host componentsSeparatedByString:@":"].lastObject.integerValue);
        } else {
            if(!Matches(host,@"^[a-z0-9-]+(\\.[a-z0-9-]+)*\\.archive\\.org$"))continue;
            candidate.scheme=@"https";candidate.host=host;
        }
        candidate.percentEncodedPath=[NSString stringWithFormat:@"%@/%@",directory,file];
        if(candidate.URL&&servers.count<4)[servers addObject:candidate.URL];
    }
    return servers;
}
+ (void)fastestArchiveURLForSource:(NSURL *)source transport:(NSURL *)transport etag:(NSString *)etag length:(int64_t)length
                         cancelled:(BOOL (^)(void))cancelled completion:(void (^)(NSURL *,NSDictionary<NSString *,NSNumber *> *))completion {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
        NSString *item,*file;
        if(!ArchiveItem(source,&item,&file)||(cancelled&&cancelled())){completion(transport,@{});return;}
        NSMutableArray<NSURL *> *candidates=[NSMutableArray arrayWithObject:transport];
        for(NSURL *server in [self archiveServersForItem:item file:file timeout:8])
            if(![server isEqual:transport])[candidates addObject:server];
        if(candidates.count<2||(cancelled&&cancelled())){completion(transport,@{});return;}
        // Time every candidate at once over the same range, from the middle of a
        // known file, so their result is comparable and arrives in one window.
        int64_t offset=length>2*VIMArchiveProbeBytes?(length/2)&~(int64_t)0xFFFFF:0;
        NSMutableArray<VIMArchiveProbe *> *probes=[NSMutableArray array];
        dispatch_group_t group=dispatch_group_create();
        for(NSURL *URL in candidates) {
            VIMArchiveProbe *probe=[VIMArchiveProbe new];probe.URL=URL;
            NSURLSessionConfiguration *configuration=NSURLSessionConfiguration.ephemeralSessionConfiguration;
            configuration.URLCache=nil;configuration.HTTPShouldSetCookies=NO;configuration.timeoutIntervalForRequest=VIMArchiveProbeWindow+2;
            NSOperationQueue *queue=[NSOperationQueue new];queue.maxConcurrentOperationCount=1;
            probe.session=[NSURLSession sessionWithConfiguration:configuration delegate:probe delegateQueue:queue];
            NSMutableURLRequest *request=[NSMutableURLRequest requestWithURL:URL];
            [request setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
            [request setValue:[NSString stringWithFormat:@"bytes=%lld-%lld",offset,offset+VIMArchiveProbeBytes-1] forHTTPHeaderField:@"Range"];
            dispatch_group_enter(group);probe.finished=^{dispatch_group_leave(group);};
            [probes addObject:probe];[[probe.session dataTaskWithRequest:request] resume];
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(VIMArchiveProbeWindow*NSEC_PER_SEC)),dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
            for(VIMArchiveProbe *probe in probes)[probe finish];
        });
        dispatch_group_wait(group,DISPATCH_TIME_FOREVER);
        // The file is known from the saved download, or else from the transport.
        // When the transport gives nothing usable, as when its cache server is
        // gone, the item's own servers may stand in, but only if every one
        // that answers reports the same file: they then are that item's file.
        VIMArchiveProbe *original=probes.firstObject;
        NSString *expectedTag=[etag hasPrefix:@"\""]?etag:(original.status==206?original.etag:nil);
        int64_t expectedLength=length>0?length:(original.status==206?original.total:-1);
        if(!expectedTag.length&&original.status!=206&&!(length>0)) {
            NSString *agreedTag=nil;int64_t agreedLength=-1;BOOL agree=YES;
            for(VIMArchiveProbe *probe in [probes subarrayWithRange:NSMakeRange(1,probes.count-1)]) {
                if(probe.status!=206||![probe.etag hasPrefix:@"\""]||probe.total<=0)continue;
                if(!agreedTag){agreedTag=probe.etag;agreedLength=probe.total;}
                else if(![probe.etag isEqual:agreedTag]||probe.total!=agreedLength)agree=NO;
            }
            if(agree&&agreedTag){expectedTag=agreedTag;expectedLength=agreedLength;}
        }
        NSMutableDictionary *speeds=[NSMutableDictionary dictionary];
        VIMArchiveProbe *best=nil;
        for(VIMArchiveProbe *probe in probes) {
            BOOL same=probe.status==206&&expectedTag.length&&[probe.etag isEqual:expectedTag]&&expectedLength>0&&probe.total==expectedLength;
            NSString *name=probe.URL.port?[NSString stringWithFormat:@"%@:%@",probe.URL.host,probe.URL.port]:probe.URL.host;
            speeds[name]=@(same?probe.bytes/VIMArchiveProbeWindow:-1);
            if(same&&probe.bytes>0&&(!best||probe.bytes>best.bytes))best=probe;
        }
        completion(!cancelled||!cancelled()?(best.URL?:transport):transport,speeds);
    });
}
@end
