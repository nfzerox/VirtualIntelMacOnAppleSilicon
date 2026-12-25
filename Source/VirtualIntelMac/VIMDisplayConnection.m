#import "VIMLocalization.h"
#import "VIMDisplayConnection.h"
#import "VIMMetalView.h"
#import "VIMRefreshPreview.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <servers/bootstrap.h>
#include <time.h>
#include <mach/mach_time.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreVideo/CoreVideo.h>
#include "../PassthroughOpenGL/display-surface-message.h"

// Matches QEMU hw/display/apple-gfx-app-wire.h, private same-host ABI v1.
typedef struct {
    uint32_t magic, operation;
    uint64_t sequence;
    uint32_t width, height, stride, reserved;
} VIMDisplayMessage;
_Static_assert(sizeof(VIMDisplayMessage) == 32, "Display wire ABI");
static const uint32_t VIMDisplayMagic = 0x56494d31;
static BOOL VIMTransfer(int fd, void *bytes, size_t length, BOOL writing) {
    uint8_t *cursor = bytes;
    while (length) {
        ssize_t n = writing ? write(fd, cursor, length) : read(fd, cursor, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return NO;
        cursor += n; length -= n;
    }
    return YES;
}
static NSError *VIMDisplayError(NSString *message) {
    return [NSError errorWithDomain:@"VirtualIntelMac.Display" code:3
        userInfo:@{NSLocalizedDescriptionKey:message}];
}
@interface VIMDisplayConnection ()
@property(nonatomic) NSString *socketPath;
@property(nonatomic) NSString *directory;
@property(nonatomic) dispatch_source_t listener;
@property(nonatomic) NSLock *lock;
@property(nonatomic) int peer;
@property(nonatomic) BOOL stopped;
@property(nonatomic, weak) VIMMetalView *view;
@property(nonatomic, copy) void (^failure)(NSError *);
@property(nonatomic) dispatch_queue_t writer;
@property(nonatomic) NSUInteger requestedWidth;
@property(nonatomic) NSUInteger requestedHeight;
@property(nonatomic) NSUInteger requestedDensity;
@property(nonatomic) uint32_t powerEpoch;
@property(nonatomic) dispatch_source_t surfaceListener;
@property(nonatomic) dispatch_source_t surfaceProcessMonitor;
@property(nonatomic) NSString *surfaceServiceName;
@property(nonatomic) pid_t surfaceRendererPID;
@property(nonatomic) uint64_t surfaceGeneration;
@property(nonatomic) uint64_t surfaceTicket;
@property(nonatomic) NSUInteger surfaceEndpointEpoch;
@property(nonatomic) BOOL surfaceActive;
@property(nonatomic) BOOL vsyncRequested;
@property(nonatomic) id displayLink;
@property(nonatomic) CVDisplayLinkRef fallbackLink;
@property(nonatomic) CFTimeInterval lastGuestFrameAt;
@property(nonatomic) double guestFrameInterval;
@property(nonatomic) float requestedFrameRate;
@property(nonatomic) NSUInteger vsyncTicks, vsyncSent, guestFrames;
@property(nonatomic) double lastVsyncInterval;
- (void)hostVsync:(uint64_t)target interval:(double)interval;
@end

static CVReturn VIMFallbackVsync(CVDisplayLinkRef link,const CVTimeStamp *now,const CVTimeStamp *output,
                                 CVOptionFlags flags,CVOptionFlags *outFlags,void *context) {
    VIMDisplayConnection *connection=(__bridge VIMDisplayConnection *)context;
    double period=CVDisplayLinkGetActualOutputVideoRefreshPeriod(link);
    mach_timebase_info_data_t base;mach_timebase_info(&base);
    uint64_t target=output->hostTime*base.numer/base.denom;
    dispatch_async(dispatch_get_main_queue(),^{[connection hostVsync:target interval:period];});
    return kCVReturnSuccess;
}

@implementation VIMDisplayConnection
- (void)updateDisplayLink {
    NSAssert(NSThread.isMainThread,@"Main-thread lifecycle");
    BOOL wanted=!self.stopped&&self.peer>=0&&(self.vsyncRequested||self.adaptiveRefresh||self.preferredRefreshRate>0);
    if(!wanted) {
        [self.displayLink invalidate];self.displayLink=nil;
        if(self.fallbackLink){CVDisplayLinkStop(self.fallbackLink);CVDisplayLinkRelease(self.fallbackLink);self.fallbackLink=NULL;}
        return;
    }
    if(@available(macOS 14.0,*)) {
        if(!self.displayLink&&self.view) {
            CADisplayLink *link=[self.view displayLinkWithTarget:self selector:@selector(displayLinkFired:)];
            [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
            self.displayLink=link;
        }
        [self updateFrameRateRange];
    } else if(!self.fallbackLink&&self.vsyncRequested) {
        CVDisplayLinkRef link=NULL;
        if(CVDisplayLinkCreateWithActiveCGDisplays(&link)==kCVReturnSuccess) {
            CVDisplayLinkSetOutputCallback(link,VIMFallbackVsync,(__bridge void *)self);
            CVDisplayLinkStart(link);self.fallbackLink=link;
        }
    }
}
- (void)updateFrameRateRange {
    if(@available(macOS 14.0,*)) {
        CADisplayLink *link=self.displayLink;if(!link)return;
        float maximum=(float)VIMHostRefreshRate(self.view.window.screen);
        float preferred=(float)MIN(self.preferredRefreshRate>0?self.preferredRefreshRate:maximum,maximum);
        float minimum=preferred;
        if(self.adaptiveRefresh) {
            minimum=MIN(24.f,maximum);
            preferred=self.guestFrameInterval>0?(float)MIN(MAX(1.0/self.guestFrameInterval,minimum),maximum):maximum;
            if(self.vsyncRequested)preferred=maximum;
        }
        if(fabsf(preferred-self.requestedFrameRate)<MAX(2.f,preferred*0.08f)&&link.preferredFrameRateRange.maximum==maximum)return;
        self.requestedFrameRate=preferred;
        link.preferredFrameRateRange=CAFrameRateRangeMake(minimum,maximum,preferred);
    }
}
- (void)displayLinkFired:(CADisplayLink *)link API_AVAILABLE(macos(14.0)) {
    [self hostVsync:(uint64_t)(link.targetTimestamp*1e9) interval:link.targetTimestamp-link.timestamp];
}
- (void)hostVsync:(uint64_t)target interval:(double)interval {
    if(self.stopped)return;
    self.vsyncTicks++;self.lastVsyncInterval=interval;
    if(!self.vsyncRequested||interval<=0)return;
    uint32_t shortest=(uint32_t)(1e9/VIMHostRefreshRate(self.view.window.screen));
    uint32_t current=(uint32_t)MIN(MAX(interval*1e9,1e6),1e9);
    self.vsyncSent++;
    dispatch_async(self.writer,^{
        VIMDisplayMessage message={.magic=VIMDisplayMagic,.operation=11,.sequence=target,.width=current,.height=shortest};
        [self sendMessage:message];
    });
}
- (void)noteGuestFrame {
    CFTimeInterval now=CACurrentMediaTime();
    double gap=now-self.lastGuestFrameAt;self.lastGuestFrameAt=now;self.guestFrames++;
    if(gap<=0||gap>0.25)return;
    self.guestFrameInterval=self.guestFrameInterval>0?self.guestFrameInterval*0.85+gap*0.15:gap;
    if(self.adaptiveRefresh)[self updateFrameRateRange];
}
- (NSDictionary *)refreshDiagnostics {
    NSAssert(NSThread.isMainThread,@"Main-thread lifecycle");
    return @{@"PreferredRefreshRate":@(self.preferredRefreshRate),@"Adaptive":@(self.adaptiveRefresh),
             @"HostMaximumRefreshRate":@(VIMHostRefreshRate(self.view.window.screen)),@"VsyncRequested":@(self.vsyncRequested),
             @"HostVsyncTicks":@(self.vsyncTicks),@"HostVsyncSent":@(self.vsyncSent),
             @"HostVsyncInterval":@(self.lastVsyncInterval),@"RequestedFrameRate":@(self.requestedFrameRate),
             @"GuestFrames":@(self.guestFrames),
             @"GuestFrameRate":@(self.guestFrameInterval>0?1.0/self.guestFrameInterval:0)};
}
- (NSString *)enableSurfaceTransportForRendererPID:(pid_t)pid error:(NSError **)error {
    NSAssert(NSThread.isMainThread,@"Main-thread lifecycle");
    if(self.stopped || pid<=0 || (self.surfaceListener && pid!=self.surfaceRendererPID))return nil;
    if(self.surfaceListener)return self.surfaceServiceName;
    mach_port_t port=MACH_PORT_NULL;
    kern_return_t kr=mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&port);
    if(!kr)kr=mach_port_insert_right(mach_task_self(),port,port,MACH_MSG_TYPE_MAKE_SEND);
    NSString *name=[@"com.mac.virtualintelmac.surface." stringByAppendingString:NSUUID.UUID.UUIDString];
    if(!kr)kr=bootstrap_register(bootstrap_port,(char *)name.UTF8String,port);
    if(kr){
        if(port)mach_port_destroy(mach_task_self(),port);
        if(error)*error=VIMDisplayError(VIMLocalized(@"displayconnection.the-gpu-display-connection-could-not-be-created", @"The GPU display connection could not be created."));
        return nil;
    }
    self.surfaceRendererPID=pid;self.surfaceServiceName=name;
    self.surfaceListener=dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV,port,0,dispatch_get_main_queue());
    if(!self.surfaceListener){mach_port_destroy(mach_task_self(),port);return nil;}
    __weak VIMDisplayConnection *weakSelf=self;
    NSUInteger endpointEpoch=self.surfaceEndpointEpoch;
    self.surfaceProcessMonitor=dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,(uintptr_t)pid,
        DISPATCH_PROC_EXIT,dispatch_get_main_queue());
    if(!self.surfaceProcessMonitor){
        dispatch_source_set_cancel_handler(self.surfaceListener,^{mach_port_destroy(mach_task_self(),port);});
        dispatch_resume(self.surfaceListener);[self disableSurfaceTransport];return nil;
    }
    dispatch_source_set_event_handler(self.surfaceProcessMonitor,^{
        VIMDisplayConnection *connection=weakSelf;
        if(connection && connection.surfaceEndpointEpoch==endpointEpoch)[connection disableSurfaceTransport];
    });
    dispatch_resume(self.surfaceProcessMonitor);
    dispatch_source_set_event_handler(self.surfaceListener,^{[weakSelf receiveSurface:port];});
    dispatch_source_set_cancel_handler(self.surfaceListener,^{mach_port_destroy(mach_task_self(),port);});
    dispatch_resume(self.surfaceListener);return name;
}
- (void)receiveSurface:(mach_port_t)port {
    if(self.stopped)return;
    __block struct VIMSurfaceFrameMessage frame;
    IOSurfaceRef surface=NULL;
    kern_return_t kr=VIMSurfaceFrameReceive(port,geteuid(),self.surfaceRendererPID,&frame,&surface,0);
    if(kr==MACH_RCV_TIMED_OUT)return;
    if(kr){
        // An oversized message remains queued. Close this endpoint instead of
        // repeatedly waking on it. Invalid messages have already lost rights.
        if(kr==MACH_RCV_TOO_LARGE)[self disableSurfaceTransport];
        return;
    }
    if(frame.generation<self.surfaceGeneration ||
       (frame.generation==self.surfaceGeneration && frame.ticket<=self.surfaceTicket)){
        CFRelease(surface);VIMSurfaceFrameRelease(&frame,VIMSurfaceSkipped,0);return;
    }
    self.surfaceGeneration=frame.generation;self.surfaceTicket=frame.ticket;
    [self noteGuestFrame];
    VIMMetalView *view=self.view;
    if(!view){CFRelease(surface);VIMSurfaceFrameRelease(&frame,VIMSurfaceSkipped,0);return;}
    NSUInteger endpointEpoch=self.surfaceEndpointEpoch;
    [view presentSurface:surface width:frame.width height:frame.height completion:^(BOOL completed){
        if(completed && !self.stopped && endpointEpoch==self.surfaceEndpointEpoch)self.surfaceActive=YES;
        VIMSurfaceFrameRelease(&frame,completed?VIMSurfaceGPUCompleted:VIMSurfaceSkipped,0);
    }];
    CFRelease(surface);
}
- (void)disableSurfaceTransport {
    NSAssert(NSThread.isMainThread,@"Main-thread lifecycle");
    if(self.surfaceListener){dispatch_source_cancel(self.surfaceListener);self.surfaceListener=nil;}
    if(self.surfaceProcessMonitor){dispatch_source_cancel(self.surfaceProcessMonitor);self.surfaceProcessMonitor=nil;}
    self.surfaceEndpointEpoch++;self.surfaceActive=NO;
    self.surfaceGeneration=0;self.surfaceTicket=0;self.surfaceRendererPID=0;self.surfaceServiceName=nil;
    [self.view invalidatePresentation];
}
- (instancetype)initWithView:(VIMMetalView *)view failure:(void (^)(NSError *))failure error:(NSError **)error {
    NSAssert(NSThread.isMainThread, @"Main-thread lifecycle");
    if (!(self = [super init])) return nil;
    _peer = -1; _lock = [NSLock new]; _view = view; _failure = [failure copy];
    _writer = dispatch_queue_create("com.mac.virtualintelmac.display.requests",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    // Short path avoids sockaddr_un's 104-byte limit even with long home paths.
    char directory[] = "/tmp/vim-display.XXXXXX";
    if (!mkdtemp(directory)) {
        if (error) *error = VIMDisplayError(VIMLocalized(@"displayconnection.could-not-create-a-private-display-connection", @"Could not create a private display connection."));
        return nil;
    }
    _directory = @(directory); _socketPath = [_directory stringByAppendingPathComponent:@"display"];
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family=AF_UNIX};
    strlcpy(address.sun_path, _socketPath.fileSystemRepresentation, sizeof(address.sun_path));
    if (fd < 0 || bind(fd, (struct sockaddr *)&address, sizeof(address)) || listen(fd, 1)) {
        if (fd >= 0) close(fd);
        unlink(_socketPath.fileSystemRepresentation); rmdir(directory);
        if (error) *error = VIMDisplayError(VIMLocalized(@"displayconnection.could-not-listen-for-the-guest-display", @"Could not listen for the guest display."));
        return nil;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    _listener = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, fd, 0,
        dispatch_get_main_queue());
    __weak VIMDisplayConnection *weakSelf = self;
    dispatch_source_set_event_handler(_listener, ^{ [weakSelf acceptFrom:fd]; });
    dispatch_source_set_cancel_handler(_listener, ^{ close(fd); });
    dispatch_resume(_listener);
    return self;
}
- (void)acceptFrom:(int)listener {
    int fd = accept(listener, NULL, NULL);
    if (fd < 0) return;
    uid_t uid; gid_t gid;
    if (getpeereid(fd, &uid, &gid) || uid != getuid()) { close(fd); return; }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, 0);
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval sendTimeout = {.tv_sec=2};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));
    [self.lock lock];
    if (self.stopped || self.peer >= 0) { [self.lock unlock]; close(fd); return; }
    self.peer = fd; [self.lock unlock];
    dispatch_source_cancel(self.listener); self.listener = nil;
    unlink(self.socketPath.fileSystemRepresentation);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        NSError *failure = [self receiveFrames:fd];
        [self.lock lock];
        self.peer = -1; close(fd); BOOL stopped = self.stopped;
        [self.lock unlock];
        if (!stopped) dispatch_async(dispatch_get_main_queue(), ^{
            if (!self.stopped) { [self stop]; self.failure(failure); }
        });
    });
}
- (NSError *)receiveFrames:(int)fd {
    struct timeval handshakeTimeout = {.tv_sec=30};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &handshakeTimeout, sizeof(handshakeTimeout));
    VIMDisplayMessage hello = {0};
    // Room for multiple descriptors so malformed peers cannot leak received FDs.
    char control[CMSG_SPACE(sizeof(int) * 8)] = {0};
    struct iovec iov = {&hello, sizeof(hello)};
    struct msghdr message = {.msg_iov=&iov, .msg_iovlen=1,
        .msg_control=control, .msg_controllen=sizeof(control)};
    ssize_t n;
    do { n = recvmsg(fd, &message, 0); } while (n < 0 && errno == EINTR);
    int frameFD = -1; unsigned descriptors = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&message); n > 0 && c; c = CMSG_NXTHDR(&message,c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0)) continue;
        size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        int *fds = (int *)CMSG_DATA(c);
        for (size_t i=0; i<count; i++) {
            if (++descriptors == 1) frameFD = fds[i]; else close(fds[i]);
        }
    }
    BOOL valid = n > 0 && !(message.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) && descriptors == 1;
    if (valid && (size_t)n < sizeof(hello)) valid = VIMTransfer(fd, (char *)&hello+n, sizeof(hello)-n, NO);
    valid = valid && hello.magic == VIMDisplayMagic && hello.operation == 1 &&
        !hello.sequence && !hello.width && !hello.height && !hello.stride && !hello.reserved;
    if (!valid) {
        if (frameFD >= 0) close(frameFD);
        return VIMDisplayError(VIMLocalized(@"displayconnection.the-guest-display-sent-an-invalid-connection-header", @"The guest display sent an invalid connection header."));
    }
    // A guest may remain idle indefinitely; only the handshake has a deadline.
    struct timeval noTimeout = {0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &noTimeout, sizeof(noTimeout));
    fcntl(frameFD, F_SETFD, FD_CLOEXEC);
    __block NSError *installationError = nil;
    __block BOOL installed = NO;
    dispatch_sync(dispatch_get_main_queue(), ^{
        VIMMetalView *view = self.view;
        if (!self.stopped && view) installed = [view installFrameDescriptor:frameFD
            length:8192ULL*8192*4 error:&installationError];
        else close(frameFD);
    });
    if (!installed) return installationError ?: VIMDisplayError(VIMLocalized(@"displayconnection.the-guest-display-was-closed", @"The guest display was closed."));
    if (self.pvgSurfaceTransportEnabled) {
        pid_t peerPID = 0; socklen_t pidLen = sizeof(peerPID);
        if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &peerPID, &pidLen) == 0 && peerPID > 0) {
            __block NSString *surfaceService = nil;
            dispatch_sync(dispatch_get_main_queue(), ^{
                if (!self.stopped && self.pvgSurfaceTransportEnabled && !self.surfaceListener)
                    surfaceService = [self enableSurfaceTransportForRendererPID:peerPID error:NULL];
            });
            NSData *nameData = [surfaceService dataUsingEncoding:NSUTF8StringEncoding];
            if (nameData.length > 0 && nameData.length <= 255) {
                dispatch_async(self.writer, ^{
                    VIMDisplayMessage msg = {.magic=VIMDisplayMagic, .operation=10, .width=(uint32_t)nameData.length};
                    [self.lock lock];
                    BOOL ok = !self.stopped && self.peer >= 0 &&
                        VIMTransfer(self.peer, &msg, sizeof(msg), YES) &&
                        VIMTransfer(self.peer, (void *)nameData.bytes, nameData.length, YES);
                    if (!ok && self.peer >= 0) shutdown(self.peer, SHUT_RDWR);
                    [self.lock unlock];
                });
            }
        }
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        if(self.requestedWidth)[self requestWidth:self.requestedWidth height:self.requestedHeight density:self.requestedDensity];
        [self updateDisplayLink];
    });
    uint64_t sequence = 0;
    VIMDisplayMessage frame;
    while (VIMTransfer(fd, &frame, sizeof(frame), NO)) {
        if(frame.magic==VIMDisplayMagic&&frame.operation==7&&frame.sequence&&frame.sequence<=UINT32_MAX&&
           frame.width<=1&&!frame.height&&!frame.stride&&!frame.reserved) {
            VIMDisplayMessage power=frame;
            dispatch_async(dispatch_get_main_queue(),^{
                if(self.stopped||power.sequence<=self.powerEpoch)return;
                self.powerEpoch=(uint32_t)power.sequence;
                self.view.guestDisplaySleeping=power.width!=0;
            });continue;
        }
        if(frame.magic==VIMDisplayMagic&&frame.operation==12&&!frame.sequence&&
           frame.width<=1&&!frame.height&&!frame.stride&&!frame.reserved) {
            BOOL wanted=frame.width!=0;
            dispatch_async(dispatch_get_main_queue(),^{
                if(self.stopped)return;
                self.vsyncRequested=wanted;[self updateDisplayLink];
            });continue;
        }
        if(frame.magic==VIMDisplayMagic && frame.operation==4 && !frame.sequence &&
            frame.width<=1 && !frame.reserved) {
            // height/stride carry the guest's own tracked cursor position
            // (SVGA_REG_CURSOR_X/Y), in current-mode guest pixels - see
            // apple-gfx-app-wire.h. Authoritative: already past whatever
            // pointer acceleration the guest OS applied, unlike any position
            // estimated host-side from raw input deltas.
            NSPoint position=NSMakePoint(frame.height,frame.stride);
            dispatch_async(dispatch_get_main_queue(), ^{
                if(self.stopped)return;
                [self.view setGuestCursorVisible:frame.width!=0];
                [self.view setGuestCursorTrackedPosition:position];
            });
            continue;
        }
        if(frame.magic==VIMDisplayMagic && frame.operation==5 && !frame.sequence && !frame.reserved &&
            frame.width && frame.width<=256 && frame.height && frame.height<=256 &&
            (frame.stride&0xffff)<frame.width && (frame.stride>>16)<frame.height) {
            NSMutableData *pixels=[NSMutableData dataWithLength:frame.width*frame.height*4];
            if(!VIMTransfer(fd,pixels.mutableBytes,pixels.length,NO))break;
            dispatch_async(dispatch_get_main_queue(), ^{
                if(!self.stopped)[self.view setGuestCursorPixels:pixels width:frame.width height:frame.height
                    hotspot:NSMakePoint(frame.stride&0xffff,frame.stride>>16)];
            });
            continue;
        }
        if (frame.magic != VIMDisplayMagic || (frame.operation != 2 && frame.operation != 8) ||
            frame.sequence <= sequence || (frame.operation==2&&frame.reserved) || frame.width < 320 || frame.width > 8192 ||
            frame.height < 200 || frame.height > 8192 || frame.stride < frame.width*4 ||
            frame.stride % 256 || frame.stride > (8192ULL*8192*4)/frame.height)
            return VIMDisplayError(VIMLocalized(@"displayconnection.the-guest-display-sent-an-invalid-frame", @"The guest display sent an invalid frame."));
        sequence = frame.sequence;
        dispatch_semaphore_t completed = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_main_queue(), ^{
            VIMMetalView *view = self.view;
            BOOL current=frame.operation==2?self.powerEpoch==0:frame.reserved==self.powerEpoch;
            if (self.stopped || !view || !current || self.surfaceActive) { dispatch_semaphore_signal(completed); return; }
            [self noteGuestFrame];
            [view presentWidth:frame.width height:frame.height stride:frame.stride completion:^(BOOL presented) {
                dispatch_semaphore_signal(completed);
            }];
        });
        dispatch_semaphore_wait(completed, DISPATCH_TIME_FOREVER);
        VIMDisplayMessage ack = {.magic=VIMDisplayMagic, .operation=3, .sequence=sequence};
        if (![self sendMessage:ack]) break;
    }
    return VIMDisplayError(VIMLocalized(@"displayconnection.the-guest-display-connection-ended", @"The guest display connection ended."));
}
- (BOOL)sendMessage:(VIMDisplayMessage)message {
    // Lock covers short writes and close. No main-thread caller performs I/O.
    [self.lock lock];
    BOOL sent=!self.stopped && self.peer>=0 && VIMTransfer(self.peer,&message,sizeof(message),YES);
    if(!sent && self.peer>=0)shutdown(self.peer,SHUT_RDWR);
    [self.lock unlock];return sent;
}
- (void)requestWidth:(NSUInteger)width height:(NSUInteger)height density:(NSUInteger)density {
    NSAssert(NSThread.isMainThread,@"Main-thread lifecycle");
    if(width<320||height<200||width>8192||height>8192||self.stopped)return;
    self.requestedWidth=width;self.requestedHeight=height;self.requestedDensity=density;
    dispatch_async(self.writer, ^{
        [self.lock lock];BOOL connected=self.peer>=0;[self.lock unlock];
        if(!connected)return;
        // The SVGA reader uses the otherwise unused mode-request stride for
        // logical density. PVG still receives zero and owns only pixel size.
        VIMDisplayMessage message={.magic=VIMDisplayMagic,.operation=6,.width=(uint32_t)width,.height=(uint32_t)height,.stride=(uint32_t)density};
        [self sendMessage:message];
    });
}
- (void)requestDisplaySleeping:(BOOL)sleeping {
    NSAssert(NSThread.isMainThread,@"Main-thread lifecycle");
    if(self.stopped)return;
    dispatch_async(self.writer,^{
        VIMDisplayMessage message={.magic=VIMDisplayMagic,.operation=9,.width=sleeping};
        [self sendMessage:message];
    });
}
- (void)stop {
    NSAssert(NSThread.isMainThread, @"Main-thread lifecycle");
    [self.lock lock]; self.stopped = YES;
    // Reader owns close. Shutdown wakes it without an FD-reuse race.
    if (self.peer >= 0) shutdown(self.peer, SHUT_RDWR);
    [self.lock unlock];
    if (self.listener) { dispatch_source_cancel(self.listener); self.listener = nil; }
    if (self.surfaceListener) [self disableSurfaceTransport];
    [self updateDisplayLink];
    unlink(self.socketPath.fileSystemRepresentation); rmdir(self.directory.fileSystemRepresentation);
}
- (void)dealloc {
    if (_fallbackLink) { CVDisplayLinkStop(_fallbackLink); CVDisplayLinkRelease(_fallbackLink); }
    if (_surfaceProcessMonitor) dispatch_source_cancel(_surfaceProcessMonitor);
    if (_surfaceListener) dispatch_source_cancel(_surfaceListener);
    if (_listener) dispatch_source_cancel(_listener);
    if (_socketPath) unlink(_socketPath.fileSystemRepresentation);
    if (_directory) rmdir(_directory.fileSystemRepresentation);
}
@end
