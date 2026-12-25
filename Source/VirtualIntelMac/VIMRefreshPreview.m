#import "VIMRefreshPreview.h"
@import QuartzCore;

static const CGFloat VIMPreviewHeight=100,VIMPreviewDiameter=60,VIMPreviewSpacing=42,VIMPreviewSpeed=420;

@interface VIMRefreshPreview ()
@property CALayer *stage;
@property NSArray<CAShapeLayer *> *circles;
@property id link;
@property CFTimeInterval start,due;
@end
@implementation VIMRefreshPreview
- (instancetype)initWithFrame:(NSRect)frame {
    if((self=[super initWithFrame:frame])) {
        self.wantsLayer=YES;
        self.stage=[CALayer layer];self.stage.masksToBounds=YES;self.stage.cornerRadius=8;self.stage.backgroundColor=NSColor.blackColor.CGColor;
        NSMutableArray *circles=[NSMutableArray new];
        CGPathRef path=CGPathCreateWithEllipseInRect(CGRectMake(-VIMPreviewDiameter/2,-VIMPreviewDiameter/2,VIMPreviewDiameter,VIMPreviewDiameter),NULL);
        for(NSNumber *white in @[@1,@.45,@.22,@.1]) {
            CAShapeLayer *circle=[CAShapeLayer layer];circle.path=path;circle.fillColor=[NSColor colorWithSRGBRed:white.doubleValue green:white.doubleValue blue:white.doubleValue alpha:1].CGColor;
            [self.stage insertSublayer:circle atIndex:0];[circles addObject:circle];
        }
        CGPathRelease(path);self.circles=circles;[self.layer addSublayer:self.stage];
        self.accessibilityElement=YES;self.accessibilityRole=NSAccessibilityImageRole;
        [NSWorkspace.sharedWorkspace.notificationCenter addObserver:self selector:@selector(restart) name:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification object:nil];
    }return self;
}
- (void)dealloc {[NSWorkspace.sharedWorkspace.notificationCenter removeObserver:self];}
- (NSSize)intrinsicContentSize {return NSMakeSize(NSViewNoIntrinsicMetric,VIMPreviewHeight);}
- (void)layout {
    [super layout];
    [CATransaction begin];CATransaction.disableActions=YES;
    self.stage.frame=self.bounds;
    for(CAShapeLayer *circle in self.circles)circle.contentsScale=self.window.backingScaleFactor?:2;
    [CATransaction commit];
    if(!self.link)[self park];
}
- (void)park {
    BOOL still=NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
    [self placeCirclesAt:still?NSMidX(self.bounds)+VIMPreviewSpacing*1.5:-VIMPreviewDiameter];
}
- (void)placeCirclesAt:(CGFloat)x {
    [CATransaction begin];CATransaction.disableActions=YES;
    for(CAShapeLayer *circle in self.circles){circle.position=CGPointMake(x,NSMidY(self.bounds));x-=VIMPreviewSpacing;}
    [CATransaction commit];
}
- (void)viewDidMoveToWindow {[super viewDidMoveToWindow];[self restart];}
- (void)setRate:(NSInteger)rate {if(rate==_rate)return;_rate=rate;self.due=0;}
- (void)restart {
    [self.link invalidate];self.link=nil;self.start=self.due=0;[self park];
    if(!self.window||NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion)return;
    if(@available(macOS 14.0,*)) {
        CADisplayLink *link=[self displayLinkWithTarget:self selector:@selector(linkFired:)];
        float rate=VIMHostRefreshRate(self.window.screen);link.preferredFrameRateRange=CAFrameRateRangeMake(rate,rate,rate);
        [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];self.link=link;
    } else {
        __weak VIMRefreshPreview *preview=self;
        NSTimer *timer=[NSTimer timerWithTimeInterval:1.0/VIMHostRefreshRate(self.window.screen) repeats:YES block:^(NSTimer *fired){[preview showFrameAt:CACurrentMediaTime() interval:fired.timeInterval];}];
        [NSRunLoop.mainRunLoop addTimer:timer forMode:NSRunLoopCommonModes];self.link=timer;
    }
}
- (void)linkFired:(CADisplayLink *)link API_AVAILABLE(macos(14.0)) {
    [self showFrameAt:link.targetTimestamp interval:link.targetTimestamp-link.timestamp];
}
- (void)showFrameAt:(CFTimeInterval)now interval:(CFTimeInterval)interval {
    if(self.rate<=0||now+interval/2<self.due)return;
    CFTimeInterval step=1.0/self.rate;
    self.due=self.due+step>now?self.due+step:now+step;
    if(!self.start)self.start=now;
    CGFloat span=NSWidth(self.bounds)+VIMPreviewDiameter+VIMPreviewSpacing*(self.circles.count-1);
    [self placeCirclesAt:fmod((now-self.start)*VIMPreviewSpeed,span)-VIMPreviewDiameter/2];
}
@end
