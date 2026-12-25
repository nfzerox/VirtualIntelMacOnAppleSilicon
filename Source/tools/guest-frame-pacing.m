#import <Cocoa/Cocoa.h>
#include <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>

#define CAPACITY 8192

static uint64_t draws[CAPACITY], ticks[CAPACITY];
static unsigned drawCount, tickCount;
static volatile int pending;

@interface PacingView : NSView {
    unsigned frame;
}
- (void)step;
@end

@implementation PacingView
- (BOOL)isOpaque { return YES; }
- (void)drawRect:(NSRect)rect {
    NSRect bounds = [self bounds];
    float t = (frame % 120) / 120.0f;
    (void)rect;
    [[NSColor colorWithCalibratedRed:t green:1.0f - t blue:(frame % 7) / 7.0f alpha:1.0f] set];
    NSRectFill(bounds);
    [[NSColor whiteColor] set];
    NSRectFill(NSMakeRect((bounds.size.width - 32) * t, 0, 32, bounds.size.height));
    if (drawCount < CAPACITY) draws[drawCount++] = mach_absolute_time();
}
- (void)step {
    frame++;
    pending = 0;
    [self display];
}
@end

static PacingView *view;

static CVReturn tick(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *output,
                     CVOptionFlags flags, CVOptionFlags *outFlags, void *context)
{
    NSAutoreleasePool *pool;
    (void)link; (void)now; (void)output; (void)flags; (void)outFlags; (void)context;
    if (tickCount < CAPACITY) ticks[tickCount++] = mach_absolute_time();
    if (pending) return kCVReturnSuccess;
    pending = 1;
    pool = [NSAutoreleasePool new];
    [view performSelectorOnMainThread:@selector(step) withObject:nil waitUntilDone:NO];
    [pool release];
    return kCVReturnSuccess;
}

static int compare(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void report(FILE *out, const char *name, const uint64_t *times, unsigned count,
                   uint64_t from, double period, int last)
{
    static double gaps[CAPACITY];
    mach_timebase_info_data_t tb;
    unsigned i, n = 0, slow = 0, hitches = 0;
    double sum = 0, longest = 0;
    mach_timebase_info(&tb);
    for (i = 1; i < count; i++) {
        double gap;
        if (times[i - 1] < from) continue;
        gap = (times[i] - times[i - 1]) * (double)tb.numer / tb.denom / 1e6;
        gaps[n++] = gap;
        sum += gap;
        if (gap > period * 1.5) slow++;
        if (gap > 50.0) hitches++;
        if (gap > longest) longest = gap;
    }
    if (!n) { fprintf(out, "\"%s\":{\"Frames\":0}%s", name, last ? "" : ","); return; }
    qsort(gaps, n, sizeof *gaps, compare);
    fprintf(out, "\"%s\":{\"Frames\":%u,\"Hz\":%.3f,\"P50\":%.3f,\"P90\":%.3f,\"P99\":%.3f,\"Max\":%.3f,"
            "\"Slow\":%u,\"Hitches\":%u}%s",
            name, n, 1000.0 * n / sum, gaps[n / 2], gaps[n * 9 / 10], gaps[n * 99 / 100], longest,
            slow, hitches, last ? "" : ",");
}

static NSRect finderWindow(void)
{
    CFArrayRef (*list)(uint32_t, uint32_t) = dlsym(RTLD_DEFAULT, "CGWindowListCopyWindowInfo");
    if (list) {
        NSArray *windows = [(NSArray *)list(1 | 16, 0) autorelease];
        unsigned i;
        for (i = 0; i < [windows count]; i++) {
            NSDictionary *window = [windows objectAtIndex:i], *bounds = [window objectForKey:@"kCGWindowBounds"];
            if ([[window objectForKey:@"kCGWindowOwnerName"] isEqual:@"Finder"] &&
                ![[window objectForKey:@"kCGWindowLayer"] intValue] && [[bounds objectForKey:@"Width"] intValue] > 200)
                return NSMakeRect([[bounds objectForKey:@"X"] floatValue], [[bounds objectForKey:@"Y"] floatValue],
                                  [[bounds objectForKey:@"Width"] floatValue], [[bounds objectForKey:@"Height"] floatValue]);
        }
        return NSZeroRect;
    }
    NSAppleScript *script = [[[NSAppleScript alloc] initWithSource:
        @"tell application \"Finder\" to get bounds of Finder window 1"] autorelease];
    NSAppleEventDescriptor *edges = [script executeAndReturnError:NULL];
    if ([edges numberOfItems] != 4) return NSZeroRect;
    int left = [[edges descriptorAtIndex:1] int32Value], top = [[edges descriptorAtIndex:2] int32Value];
    return NSMakeRect(left, top - 22, [[edges descriptorAtIndex:3] int32Value] - left,
                      [[edges descriptorAtIndex:4] int32Value] - top + 22);
}

int main(void)
{
    NSAutoreleasePool *pool = [NSAutoreleasePool new];
    double seconds, period;
    FILE *args = fopen("/tmp/vim-frame-pacing.args", "r");
    CVDisplayLinkRef link = 0;
    CVTime nominal;
    NSRect screen, frame, finder;
    NSWindow *window;
    uint64_t start;
    mach_timebase_info_data_t tb;
    FILE *out;
    int tries;
    if (!args || fscanf(args, "%lf", &seconds) != 1) seconds = 10;
    if (args) fclose(args);
    [NSApplication sharedApplication];
    [[NSWorkspace sharedWorkspace] openFile:@"/Applications" withApplication:@"Finder"];
    for (tries = 0; tries < 20; tries++) {
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:tries ? 0.5 : 3.0]];
        finder = finderWindow();
        if (finder.size.width) break;
    }
    screen = [[NSScreen mainScreen] frame];
    frame = NSMakeRect(NSMidX(screen) - 320, NSMidY(screen) - 180, 640, 360);
    window = [[NSWindow alloc] initWithContentRect:frame styleMask:NSBorderlessWindowMask
                                           backing:NSBackingStoreBuffered defer:NO];
    [window setLevel:NSFloatingWindowLevel];
    [window setOpaque:YES];
    view = [[PacingView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
    [window setContentView:view];
    [window orderFrontRegardless];
    if (CVDisplayLinkCreateWithCGDisplay(CGMainDisplayID(), &link) || !link) return 1;
    nominal = CVDisplayLinkGetNominalOutputVideoRefreshPeriod(link);
    period = nominal.timeValue ? 1000.0 * nominal.timeValue / nominal.timeScale : 1000.0 / 60;
    CVDisplayLinkSetOutputCallback(link, tick, NULL);
    CVDisplayLinkStart(link);
    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1.0]];
    mach_timebase_info(&tb);
    start = mach_absolute_time();
    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
    CVDisplayLinkStop(link);
    CVDisplayLinkRelease(link);
    out = fopen("/tmp/vim-frame-pacing.json", "w");
    if (!out) return 1;
    fprintf(out, "{\"Seconds\":%.3f,\"PeriodMilliseconds\":%.3f,\"MeasuredFrom\":%.6f,", seconds, period,
            start * (double)tb.numer / tb.denom / 1e9);
    fprintf(out, "\"Finder\":[%g,%g,%g,%g],\"Screen\":[%g,%g],", finder.origin.x, finder.origin.y,
            finder.size.width, finder.size.height, screen.size.width, screen.size.height);
    report(out, "Ticks", ticks, tickCount, start, period, 0);
    report(out, "Draws", draws, drawCount, start, period, 1);
    fprintf(out, "}\n");
    fclose(out);
    [window orderOut:nil];
    [pool release];
    return 0;
}
