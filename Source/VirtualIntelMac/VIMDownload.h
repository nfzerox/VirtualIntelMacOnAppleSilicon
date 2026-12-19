#import <Foundation/Foundation.h>
NS_ASSUME_NONNULL_BEGIN
typedef NS_ENUM(NSUInteger,VIMDownloadState) {
    VIMDownloadStateAuthorizing,
    VIMDownloadStateWaitingToRetry,
    VIMDownloadStateVerifying,
};
/// One persistent, app-owned transfer directory per Apple URL. Payload validity
/// here means complete HTTP transfer; installer signature validation is separate.
/// When the server serves byte ranges of a known, validated file, the payload is
/// fetched over several connections at once (VIMDownloadConnections, default 8;
/// 1 keeps a single connection), and the ranges still missing are journaled so
/// a pause, quit or crash resumes them.
@interface VIMDownload : NSObject
@property(nonatomic, readonly) NSURL *directory;
@property(nonatomic, readonly) NSURL *sourceURL;
/// Main-thread callbacks. Progress uses -1 total when the server gives no size.
@property(nonatomic, copy, nullable) void (^progress)(int64_t received,int64_t total);
/// Main-thread authorization, retry-wait and verification state changes.
@property(nonatomic, copy, nullable) void (^stateChanged)(VIMDownloadState state,NSTimeInterval delay);
- (nullable instancetype)initWithSourceURL:(NSURL *)URL directory:(NSURL *)directory error:(NSError **)error;
- (void)startWithCompletion:(void (^)(NSURL *_Nullable file,NSError *_Nullable error,BOOL paused))completion;
- (void)pause;
@end
NS_ASSUME_NONNULL_END
