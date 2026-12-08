#import <Foundation/Foundation.h>
NS_ASSUME_NONNULL_BEGIN
/// Zero-config loopback WebDAV Class 1 server for guest shared folders.
/// Works natively with macOS /sbin/mount_webdav from Tiger 10.4 through Tahoe 26.
@interface VIMSharedFolderServer : NSObject
@property(nonatomic, readonly) uint16_t port;
@property(nonatomic, copy) NSArray<NSDictionary *> *folders;
- (instancetype)initWithFolders:(NSArray<NSDictionary *> *)folders;
- (BOOL)start:(NSError **)error;
- (void)stop;
@end
NS_ASSUME_NONNULL_END
