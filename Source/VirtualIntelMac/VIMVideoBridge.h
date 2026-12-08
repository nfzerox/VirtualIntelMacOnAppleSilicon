#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/// Host-side hardware VideoToolbox bridge for macOS 10.14–26 PVG guests.
/// Connects to QEMU's virtio-serial Unix socket ("org.vim.video"), demultiplexes
/// guest client channels, and runs decode/encode directly on the host Media Engine.
@interface VIMVideoBridge : NSObject
- (BOOL)startWithSocketPath:(NSString *)path error:(NSError * _Nullable * _Nullable)error;
- (void)stop;
@end

NS_ASSUME_NONNULL_END
