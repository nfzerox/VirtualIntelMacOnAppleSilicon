#import <Cocoa/Cocoa.h>
#import "VIMMachine.h"

NS_ASSUME_NONNULL_BEGIN

@interface VIMSnapshotWindow : NSWindowController
+ (void)showForMachine:(VIMMachine *)machine;
@end

NS_ASSUME_NONNULL_END
