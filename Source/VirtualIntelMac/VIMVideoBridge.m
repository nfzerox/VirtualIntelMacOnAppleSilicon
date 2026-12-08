#import "VIMVideoBridge.h"
@import VideoToolbox;
@import CoreMedia;
@import CoreVideo;

#define VIM_VIDEO_HOST_STANDALONE 1
#include "../PassthroughVideo/passthrough-video-host.c"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define VIM_VB_MAX_CHANS 32

typedef struct VIMVideoBridgeChan {
    int in_use;
    uint32_t id;
    int got_hello;
    struct VIMVideoHostState state;
    unsigned char *rx_buf;
    size_t rx_len;
    size_t rx_cap;
} VIMVideoBridgeChan;

static int VIMVBReadExact(int fd, void *buf, size_t n, volatile int *stopping)
{
    unsigned char *p = (unsigned char *)buf;
    while (n > 0 && !*stopping) {
        ssize_t r = recv(fd, p, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { fd, POLLIN, 0 };
            int pr = poll(&pfd, 1, 250);
            if (pr < 0 && errno != EINTR) return -1;
            continue;
        }
        if (r <= 0) return -1;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return (*stopping) ? -1 : 0;
}

static int VIMVBWriteExact(int fd, const void *buf, size_t n, volatile int *stopping)
{
    const unsigned char *p = (const unsigned char *)buf;
    while (n > 0 && !*stopping) {
        ssize_t w = send(fd, p, n, 0);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { fd, POLLOUT, 0 };
            int pr = poll(&pfd, 1, 250);
            if (pr < 0 && errno != EINTR) return -1;
            continue;
        }
        if (w <= 0) return -1;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return (*stopping) ? -1 : 0;
}

static int VIMVBSendMux(int fd, pthread_mutex_t *wlock, volatile int *stopping,
                        uint32_t kind, uint32_t channel,
                        const void *hdr2, size_t hdr2_len,
                        const void *body, size_t body_len)
{
    struct VIMVideoMuxHdr m;
    m.magic = VIM_VIDEO_MUX_MAGIC;
    m.kind = kind;
    m.channel = channel;
    m.length = (uint32_t)(hdr2_len + body_len);
    pthread_mutex_lock(wlock);
    int err = VIMVBWriteExact(fd, &m, sizeof(m), stopping);
    if (!err && hdr2_len > 0 && hdr2) err = VIMVBWriteExact(fd, hdr2, hdr2_len, stopping);
    if (!err && body_len > 0 && body) err = VIMVBWriteExact(fd, body, body_len, stopping);
    pthread_mutex_unlock(wlock);
    return err;
}

static void VIMVBChanReset(VIMVideoBridgeChan *ch)
{
    if (!ch->in_use) return;
    VIMVideoHostCleanup(&ch->state);
    free(ch->rx_buf);
    memset(ch, 0, sizeof(*ch));
}

static void VIMVBProcessChannelData(VIMVideoBridgeChan *ch, int fd,
                                    pthread_mutex_t *wlock, volatile int *stopping)
{
    for (;;) {
        if (!ch->got_hello) {
            if (ch->rx_len < sizeof(struct VIMVideoHelloHeader)) return;
            struct VIMVideoHelloHeader hello;
            memcpy(&hello, ch->rx_buf, sizeof(hello));
            ch->rx_len -= sizeof(hello);
            if (ch->rx_len > 0) memmove(ch->rx_buf, ch->rx_buf + sizeof(hello), ch->rx_len);

            memset(&ch->state, 0, sizeof(ch->state));
            ch->state.next_id = 1;
            struct VIMVideoResp hresp;
            VIMVideoHostBuildHelloResp(&hello, &hresp);
            VIMVBSendMux(fd, wlock, stopping, VIM_VID_MUX_DATA, ch->id,
                         &hresp, sizeof(hresp), NULL, 0);
            if (hresp.status != noErr) {
                VIMVBSendMux(fd, wlock, stopping, VIM_VID_MUX_CLOSE, ch->id, NULL, 0, NULL, 0);
                VIMVBChanReset(ch);
                return;
            }
            ch->got_hello = 1;
            continue;
        }
        if (ch->rx_len < sizeof(struct VIMVideoReq)) return;
        struct VIMVideoReq req;
        memcpy(&req, ch->rx_buf, sizeof(req));
        if (req.payload_bytes > VIM_VIDEO_MAX_PAYLOAD) {
            VIMVBSendMux(fd, wlock, stopping, VIM_VID_MUX_CLOSE, ch->id, NULL, 0, NULL, 0);
            VIMVBChanReset(ch);
            return;
        }
        size_t need = sizeof(req) + req.payload_bytes;
        if (ch->rx_len < need) return;

        const unsigned char *in_ptr = req.payload_bytes ? (ch->rx_buf + sizeof(req)) : NULL;
        struct VIMVideoResp resp;
        unsigned char *out_buf = NULL;
        VIMVideoHostHandleInMemory(&ch->state, &req, in_ptr, &resp, &out_buf);

        ch->rx_len -= need;
        if (ch->rx_len > 0) memmove(ch->rx_buf, ch->rx_buf + need, ch->rx_len);

        VIMVBSendMux(fd, wlock, stopping, VIM_VID_MUX_DATA, ch->id,
                     &resp, sizeof(resp), out_buf, resp.payload_bytes);
        free(out_buf);
    }
}

@interface VIMVideoBridge () {
@public
    int _fd;
    volatile int _stopping;
    pthread_t _thread;
    BOOL _started;
    pthread_mutex_t _wlock;
}
@end

static int VIMVBReadMuxHeader(int fd, struct VIMVideoMuxHdr *hdr, volatile int *stopping)
{
    static const unsigned char kMagic[4] = {
        (unsigned char)(VIM_VIDEO_MUX_MAGIC & 0xffu),
        (unsigned char)((VIM_VIDEO_MUX_MAGIC >> 8) & 0xffu),
        (unsigned char)((VIM_VIDEO_MUX_MAGIC >> 16) & 0xffu),
        (unsigned char)((VIM_VIDEO_MUX_MAGIC >> 24) & 0xffu),
    };
    unsigned char buf[sizeof(*hdr)];
    size_t matched = 0;
    while (!*stopping) {
        if (matched < 4) {
            unsigned char b = 0;
            if (VIMVBReadExact(fd, &b, 1, stopping) != 0) return -1;
            if (b == kMagic[matched]) {
                buf[matched++] = b;
            } else {
                matched = (b == kMagic[0]) ? 1 : 0;
                if (matched) buf[0] = b;
            }
            continue;
        }
        if (VIMVBReadExact(fd, buf + 4, sizeof(buf) - 4, stopping) != 0) return -1;
        memcpy(hdr, buf, sizeof(*hdr));
        if (hdr->magic == VIM_VIDEO_MUX_MAGIC &&
            hdr->length <= VIM_VIDEO_MAX_PAYLOAD + 4096u) {
            return 0;
        }
        matched = 0;
    }
    return -1;
}

static void *VIMVideoBridgeWorker(void *opaque)
{
    @autoreleasepool {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        VIMVideoBridge *bridge = (__bridge_transfer VIMVideoBridge *)opaque;
        int fd = bridge->_fd;
        volatile int *stopping = &bridge->_stopping;
        pthread_mutex_t *wlock = &bridge->_wlock;

        VIMVideoBridgeChan chans[VIM_VB_MAX_CHANS];
        memset(chans, 0, sizeof(chans));

        unsigned char *tmp = NULL;
        size_t tmp_cap = 0;

        while (!*stopping) {
            struct VIMVideoMuxHdr hdr;
            if (VIMVBReadMuxHeader(fd, &hdr, stopping) != 0) break;
            if (hdr.length > tmp_cap) {
                unsigned char *nt = (unsigned char *)realloc(tmp, hdr.length);
                if (!nt) break;
                tmp = nt;
                tmp_cap = hdr.length;
            }
            if (hdr.length > 0 && VIMVBReadExact(fd, tmp, hdr.length, stopping) != 0) break;

            if (hdr.kind == VIM_VID_MUX_PING) {
                VIMVBSendMux(fd, wlock, stopping, VIM_VID_MUX_PONG, 0, NULL, 0, NULL, 0);
                continue;
            }
            if (hdr.kind == VIM_VID_MUX_OPEN) {
                VIMVideoBridgeChan *ch = NULL;
                for (int i = 0; i < VIM_VB_MAX_CHANS; ++i) {
                    if (chans[i].in_use && chans[i].id == hdr.channel) { VIMVBChanReset(&chans[i]); ch = &chans[i]; break; }
                }
                if (!ch) {
                    for (int i = 0; i < VIM_VB_MAX_CHANS; ++i) {
                        if (!chans[i].in_use) { ch = &chans[i]; break; }
                    }
                }
                if (ch) {
                    memset(ch, 0, sizeof(*ch));
                    ch->in_use = 1;
                    ch->id = hdr.channel;
                } else {
                    VIMVBSendMux(fd, wlock, stopping, VIM_VID_MUX_CLOSE, hdr.channel, NULL, 0, NULL, 0);
                }
                continue;
            }
            if (hdr.kind == VIM_VID_MUX_CLOSE) {
                for (int i = 0; i < VIM_VB_MAX_CHANS; ++i) {
                    if (chans[i].in_use && chans[i].id == hdr.channel) {
                        VIMVBChanReset(&chans[i]);
                        break;
                    }
                }
                continue;
            }
            if (hdr.kind == VIM_VID_MUX_DATA && hdr.length > 0) {
                VIMVideoBridgeChan *ch = NULL;
                for (int i = 0; i < VIM_VB_MAX_CHANS; ++i) {
                    if (chans[i].in_use && chans[i].id == hdr.channel) { ch = &chans[i]; break; }
                }
                if (!ch) continue;
                size_t need_cap = ch->rx_len + hdr.length;
                if (need_cap > VIM_VIDEO_MAX_PAYLOAD + 4096u) {
                    VIMVBSendMux(fd, wlock, stopping, VIM_VID_MUX_CLOSE, ch->id, NULL, 0, NULL, 0);
                    VIMVBChanReset(ch);
                    continue;
                }
                if (need_cap > ch->rx_cap) {
                    size_t grow = ch->rx_cap ? ch->rx_cap * 2 : 65536;
                    while (grow < need_cap) grow *= 2;
                    unsigned char *nb = (unsigned char *)realloc(ch->rx_buf, grow);
                    if (!nb) { VIMVBChanReset(ch); continue; }
                    ch->rx_buf = nb;
                    ch->rx_cap = grow;
                }
                memcpy(ch->rx_buf + ch->rx_len, tmp, hdr.length);
                ch->rx_len += hdr.length;
                VIMVBProcessChannelData(ch, fd, wlock, stopping);
            }
        }

        for (int i = 0; i < VIM_VB_MAX_CHANS; ++i) VIMVBChanReset(&chans[i]);
        free(tmp);
        return NULL;
    }
}

@implementation VIMVideoBridge

- (instancetype)init {
    if ((self = [super init])) {
        _fd = -1;
        pthread_mutex_init(&_wlock, NULL);
    }
    return self;
}

- (BOOL)startWithSocketPath:(NSString *)path error:(NSError **)error {
    if (_started) return YES;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (!path.isAbsolutePath || [path lengthOfBytesUsingEncoding:NSUTF8StringEncoding] >= sizeof(addr.sun_path)) {
        if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:nil];
        return NO;
    }
    strlcpy(addr.sun_path, path.fileSystemRepresentation, sizeof(addr.sun_path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil];
        return NO;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int saved = errno;
        close(fd);
        if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:saved userInfo:nil];
        return NO;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    _fd = fd;
    _stopping = 0;
    void *retained = (__bridge_retained void *)self;
    if (pthread_create(&_thread, NULL, VIMVideoBridgeWorker, retained) != 0) {
        CFRelease(retained);
        close(_fd);
        _fd = -1;
        if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:ENOMEM userInfo:nil];
        return NO;
    }
    _started = YES;
    return YES;
}

- (void)stop {
    if (!_started) return;
    _stopping = 1;
    if (_fd >= 0) shutdown(_fd, SHUT_RDWR);
    pthread_join(_thread, NULL);
    if (_fd >= 0) { close(_fd); _fd = -1; }
    _started = NO;
}

- (void)dealloc {
    [self stop];
    pthread_mutex_destroy(&_wlock);
}

@end
