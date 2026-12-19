#import <Foundation/Foundation.h>
NS_ASSUME_NONNULL_BEGIN
FOUNDATION_EXPORT NSString *const VIMInstallerHTTPStatusKey;
FOUNDATION_EXPORT NSString *const VIMInstallerRetryAfterKey;
/// Compiled host/protocol policy; asset locations and verification values live
/// in the remotely configurable catalog, not duplicated in executable code.
@interface VIMInstallerSource : NSObject
+ (BOOL)isMainlandChinaTimeZone:(NSString *)timeZone;
+ (BOOL)isApprovedURL:(NSURL *)URL;
+ (BOOL)isMavericksRecoveryAsset:(NSURL *)URL;
+ (BOOL)isSnowLeopardRestoreAsset:(NSURL *)URL;
+ (BOOL)isRestoreDVDAsset:(NSURL *)URL forGuest:(NSString *)guest;
/// Error-path guidance only; never blocks a download or reclassifies disk errors.
+ (BOOL)shouldExplainArchiveFailure:(NSError *)error source:(NSURL *)URL guest:(NSString *)guest
    region:(NSString *)region timeZone:(NSString *)timeZone;
/// Worker-only. Session cookies/tokens are ephemeral, never written to a receipt.
+ (nullable NSDictionary<NSString *,NSString *> *)headersForURL:(NSURL *)URL error:(NSError **)error;
+ (nullable NSDictionary<NSString *,NSString *> *)headersForURL:(NSURL *)URL
    cancelled:(nullable BOOL (^)(void))cancelled error:(NSError **)error;
/// Transport candidates retain the original catalog identity and digest.
+ (NSURL *)transportURLForSourceURL:(NSURL *)URL retryAttempt:(NSUInteger)retry;
+ (BOOL)isRecoveryTransportURL:(NSURL *)URL forSourceURL:(NSURL *)source;
+ (NSDictionary *)errorInfoForHTTPResponse:(nullable NSHTTPURLResponse *)response message:(NSString *)message;
/// Validates the pinned recovery payload. Other assets use their recipe's
/// signature/version validation. Reads in bounded chunks, not a whole-file NSData.
+ (BOOL)verifyFile:(NSURL *)file source:(NSURL *)URL error:(NSError **)error;
@end
@interface VIMInstallerSource (ArchiveServers)
/// For an Internet Archive download, the fastest server for the same file:
/// the transport URL or one of the item's own servers, listed in its public
/// metadata. Each candidate is timed with a short ranged request at once, and
/// only a candidate serving the same file (ETag and length, from the arguments
/// or else from the transport's response) can be chosen. If the transport gives
/// no usable response and nothing is saved, the item's servers are used when
/// all that answer agree on ETag and length. Completes on an
/// arbitrary queue, with the transport URL whenever nothing verifiably better
/// is found. Speeds maps each candidate host to bytes per second.
+ (BOOL)isArchiveDownload:(NSURL *)URL;
+ (void)fastestArchiveURLForSource:(NSURL *)source transport:(NSURL *)transport
                               etag:(nullable NSString *)etag length:(int64_t)length
                          cancelled:(nullable BOOL (^)(void))cancelled
                         completion:(void (^)(NSURL *URL,NSDictionary<NSString *,NSNumber *> *speeds))completion;
@end
NS_ASSUME_NONNULL_END
