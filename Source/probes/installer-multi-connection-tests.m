// Drives VIMDownload against scripts/installer-mock-server.py.
// Usage: installer-multi-connection-tests SERVER DIRECTORY SOURCE-URL EXPECTED-FILE MODE [CONNECTIONS]
// EXPECTED-FILE may be - for a real server: byte checks are then left to the caller.
// MODE: complete       download (or resume) to the end and compare every byte
//       pause:BYTES    pause once BYTES are saved; check the journal of a split transfer
//       crash:BYTES    exit without pausing once BYTES are saved, as a crash or force quit would
#import <Foundation/Foundation.h>
#import "VIMDownload.h"
static int Fail(NSString *message) { printf("FAIL: %s\n",message.UTF8String);return 1; }
int main(int argc,char **argv) { @autoreleasepool {
    if(argc<6||argc>7)return 64;
    NSMutableDictionary *arguments=[@{@"VIMDebugMode":@YES,@"VIMDownloadServer":@(argv[1])} mutableCopy];
    if(argc==7)arguments[@"VIMDownloadConnections"]=@(atoi(argv[6]));
    // A loopback server for Internet Archive item metadata, for server selection.
    if(getenv("VIM_TEST_ARCHIVE_METADATA"))arguments[@"VIMArchiveMetadataServer"]=@(getenv("VIM_TEST_ARCHIVE_METADATA"));
    [NSUserDefaults.standardUserDefaults setVolatileDomain:arguments forName:NSArgumentDomain];
    NSURL *directory=[NSURL fileURLWithPath:@(argv[2])];
    NSURL *source=[NSURL URLWithString:@(argv[3])];
    BOOL compare=strcmp(argv[4],"-")!=0;
    NSData *expected=compare?[NSData dataWithContentsOfFile:@(argv[4]) options:NSDataReadingMappedAlways error:NULL]:nil;
    NSString *mode=@(argv[5]);
    if(compare&&!expected.length)return Fail(@"no expected file");
    long long stopAt=-1;BOOL crash=NO;
    if([mode hasPrefix:@"pause:"])stopAt=[mode substringFromIndex:6].longLongValue;
    else if([mode hasPrefix:@"crash:"]){stopAt=[mode substringFromIndex:6].longLongValue;crash=YES;}
    else if(![mode isEqual:@"complete"])return 64;

    __block BOOL finished=NO,requested=NO,monotonic=YES;__block int64_t last=-1,firstReport=-1;__block int result=1;
    __block NSURL *file=nil;__block NSError *failure=nil;__block BOOL paused=NO;
    VIMDownload *download=[[VIMDownload alloc] initWithSourceURL:source directory:directory error:NULL];
    if(!download)return Fail(@"download refused the source URL");
    __weak VIMDownload *weakDownload=download;
    CFAbsoluteTime started=CFAbsoluteTimeGetCurrent();
    download.progress=^(int64_t received,int64_t total){
        if(firstReport<0)firstReport=received;
        if(received<last)monotonic=NO;last=received;
        if(compare && total!=(int64_t)expected.length && total!=-1)monotonic=NO;
        if(stopAt>=0 && received>=stopAt && !requested) {
            requested=YES;
            if(crash) {
                // No pause, no flush: whatever the journal says must be true on disk.
                printf("CRASH at %lld bytes\n",received);fflush(stdout);_exit(0);
            }
            [weakDownload pause];
        }
    };
    [download startWithCompletion:^(NSURL *result,NSError *error,BOOL wasPaused){
        file=result;failure=error;paused=wasPaused;finished=YES;
    }];
    NSDate *deadline=[NSDate dateWithTimeIntervalSinceNow:120];
    while(!finished && deadline.timeIntervalSinceNow>0)[NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    double seconds=CFAbsoluteTimeGetCurrent()-started;
    if(!finished)return Fail(@"timed out");
    if(getenv("VIM_TEST_EXPECT_FAILURE")) {
        if(!failure)return Fail(@"expected the download to fail");
        printf("FAILED AS EXPECTED: %s\n",failure.localizedDescription.UTF8String);return 0;
    }
    if(failure)return Fail([NSString stringWithFormat:@"download failed: %@",failure]);
    // A restart from zero is the intended outcome when the file changed or
    // ranges stopped working; the caller says when that is expected.
    if(!monotonic&&!getenv("VIM_TEST_EXPECT_RESTART"))return Fail(@"progress went backwards or reported the wrong total");
    if(getenv("VIM_TEST_EXPECT_NO_RESTART")&&firstReport<=0)return Fail(@"expected to resume from the saved bytes");
    if(getenv("VIM_TEST_EXPECT_RESTART")&&firstReport!=0)return Fail(@"expected the transfer to restart from the beginning");
    NSDictionary *metadata=[NSDictionary dictionaryWithContentsOfURL:[directory URLByAppendingPathComponent:@"Download.plist"]];
    if(stopAt>=0) {
        if(!paused)return Fail(@"expected a paused transfer");
        printf("PAUSED at %lld bytes after %.2f s (resumed from %lld), FormatVersion %s, %lu ranges remaining\n",last,seconds,firstReport,
               [[metadata[@"FormatVersion"] description] UTF8String],(unsigned long)[metadata[@"Remaining"] count]);
        NSArray *remaining=metadata[@"Remaining"];
        if(remaining&&!compare) {
            if(![metadata[@"FormatVersion"] isEqual:@2])return Fail(@"a split journal must be format 2");
        } else if(remaining) {
            if(![metadata[@"FormatVersion"] isEqual:@2])return Fail(@"a split journal must be format 2");
            // Every byte outside Remaining must already match the source.
            NSData *partial=[NSData dataWithContentsOfURL:[directory URLByAppendingPathComponent:@"Payload.partial"] options:NSDataReadingMappedAlways error:NULL];
            int64_t position=0,missing=0;
            NSMutableArray *holes=[remaining mutableCopy];[holes addObject:@[@(expected.length),@(expected.length)]];
            for(NSArray *hole in holes) {
                int64_t from=[hole[0] longLongValue],to=[hole[1] longLongValue];
                int64_t have=from-position;
                if(have>0&&from>(int64_t)partial.length)
                    return Fail(@"journal claims bytes beyond the end of the partial file");
                if(have>0&&memcmp((const uint8_t *)partial.bytes+position,(const uint8_t *)expected.bytes+position,(size_t)have))
                    return Fail([NSString stringWithFormat:@"saved bytes before offset %lld do not match the source",from]);
                missing+=to-from;position=to;
            }
            printf("  journal verified: %lld bytes saved and correct, %lld missing\n",(long long)expected.length-missing,missing);
        } else if(![metadata[@"FormatVersion"] isEqual:@1]) return Fail(@"a contiguous journal must stay format 1");
        result=0;
    } else {
        if(!file||paused)return Fail(@"expected a finished file");
        NSData *data=[NSData dataWithContentsOfURL:file options:NSDataReadingMappedAlways error:NULL];
        if(compare&&![data isEqualToData:expected])return Fail(@"downloaded bytes differ from the source");
        if(metadata[@"Remaining"]||![metadata[@"FormatVersion"] isEqual:@1]||![metadata[@"Complete"] isEqual:@YES])
            return Fail(@"completed journal should be format 1 without Remaining");
        printf("COMPLETE: %lu bytes%s in %.2f s (resumed from %lld), %.1f MB/s\n",(unsigned long)data.length,compare?" identical to the source":"",
               seconds,firstReport,(data.length-firstReport)/seconds/1e6);
        result=0;
    }
    return result;
} }
