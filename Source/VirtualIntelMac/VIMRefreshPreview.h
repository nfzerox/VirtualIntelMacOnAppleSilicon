#import <Cocoa/Cocoa.h>

static inline NSInteger VIMHostRefreshRate(NSScreen *screen) {
    NSInteger rate=0;
    if(@available(macOS 12.0,*))rate=(screen?:NSScreen.mainScreen).maximumFramesPerSecond;
    return rate>=24?rate:60;
}

@interface VIMRefreshPreview : NSView
@property(nonatomic) NSInteger rate;
- (void)restart;
@end
