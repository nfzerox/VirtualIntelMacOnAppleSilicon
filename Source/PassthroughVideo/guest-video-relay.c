/* Guest-side multiplexing relay for PassthroughVideo on macOS 10.14–26 PVG guests.
 * Listens on /var/run/vim-video.sock and multiplexes client streams over the
 * AppleVirtIOConsole serial port "org.vim.video" to the host Mac's VideoToolbox
 * Media Engine (VIMVideoBridge inside Virtual Intel Mac.app). */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#include "passthrough-video-wire.h"
#include "passthrough-video-shm.h"

#define VIM_RELAY_SOCK_PATH "/var/run/vim-video.sock"
#define VIM_RELAY_TCP_HOST  "10.0.2.20"
#define VIM_RELAY_TCP_PORT  19420
#define VIM_RELAY_MAX_CHANS 48
#define VIM_RELAY_CHUNK     (256u * 1024u)

static int OpenHostTcpChannel(void)
{
    const char *host = getenv("VIM_VIDEO_TCP_HOST");
    if (!host || !host[0]) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(VIM_RELAY_TCP_PORT);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }

    int cr = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (cr != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (cr != 0) {
        struct pollfd pfd = { fd, POLLOUT, 0 };
        int pr = poll(&pfd, 1, 250);
        int soerr = 0;
        socklen_t slen = sizeof(soerr);
        if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) != 0 || soerr != 0) {
            close(fd);
            return -1;
        }
    }
    if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int sb = 4 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof(sb));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sb, sizeof(sb));
    struct timeval tv = { 15, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

struct VIMRelayShmSlot;

struct VIMRelayChan {
    int in_use;
    uint32_t id;
    int client_fd;
    struct VIMRelayShmSlot *shm_slot; /* non-NULL for direct zero-socketpair SHM slots */
    pthread_t thread;
};

struct VIMRelayShmSlot {
    int index;
    int fd;
    void *base;
    struct VIMVideoShmHdr *hdr;
    unsigned char *data;
    int worker_active; /* accessed via __atomic_* */
    pthread_mutex_t rx_lock;
    pthread_cond_t rx_cond;
    size_t rx_pos;
    int rx_closed;
    int rx_overflow;
};

static int g_serial_fd = -1;
static pthread_mutex_t g_serial_wlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_chan_lock = PTHREAD_MUTEX_INITIALIZER;
static struct VIMRelayChan g_chans[VIM_RELAY_MAX_CHANS];
static struct VIMRelayShmSlot g_shm_slots[VIM_VIDEO_SHM_SLOTS];
static uint32_t g_next_chan_id = 1;
static volatile sig_atomic_t g_running = 1;

static void HandleSignal(int sig)
{
    (void)sig;
    g_running = 0;
}

static int ReadExact(int fd, void *buf, size_t n)
{
    unsigned char *p = (unsigned char *)buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { fd, POLLIN, 0 };
            if (poll(&pfd, 1, 1000) < 0 && errno != EINTR) return -1;
            continue;
        }
        if (r <= 0) return -1;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return 0;
}

static int WriteExactTimeout(int fd, const void *buf, size_t n, int timeout_ms)
{
    const unsigned char *p = (const unsigned char *)buf;
    int waited_ms = 0;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { fd, POLLOUT, 0 };
            int pr = poll(&pfd, 1, 250);
            if (pr < 0 && errno != EINTR) return -1;
            if (pr == 0) {
                waited_ms += 250;
                if (timeout_ms > 0 && waited_ms >= timeout_ms) return -1;
            }
            continue;
        }
        if (w <= 0) return -1;
        p += (size_t)w;
        n -= (size_t)w;
        waited_ms = 0;
    }
    return 0;
}

static int WriteExact(int fd, const void *buf, size_t n)
{
    return WriteExactTimeout(fd, buf, n, 0);
}

static int ReadMuxHeader(int fd, struct VIMVideoMuxHdr *hdr)
{
    static const unsigned char kMagic[4] = {
        (unsigned char)(VIM_VIDEO_MUX_MAGIC & 0xffu),
        (unsigned char)((VIM_VIDEO_MUX_MAGIC >> 8) & 0xffu),
        (unsigned char)((VIM_VIDEO_MUX_MAGIC >> 16) & 0xffu),
        (unsigned char)((VIM_VIDEO_MUX_MAGIC >> 24) & 0xffu),
    };
    unsigned char buf[sizeof(*hdr)];
    size_t matched = 0;
    while (g_running) {
        if (matched < 4) {
            unsigned char b = 0;
            if (ReadExact(fd, &b, 1) != 0) return -1;
            if (b == kMagic[matched]) {
                buf[matched++] = b;
            } else {
                matched = (b == kMagic[0]) ? 1 : 0;
                if (matched) buf[0] = b;
            }
            continue;
        }
        if (ReadExact(fd, buf + 4, sizeof(buf) - 4) != 0) return -1;
        memcpy(hdr, buf, sizeof(*hdr));
        if (hdr->magic == VIM_VIDEO_MUX_MAGIC &&
            hdr->length <= VIM_VIDEO_MAX_PAYLOAD + 4096u) {
            return 0;
        }
        matched = 0;
    }
    return -1;
}

static int SendMuxFrame(uint32_t kind, uint32_t channel, const void *data, uint32_t len)
{
    struct VIMVideoMuxHdr hdr;
    hdr.magic = VIM_VIDEO_MUX_MAGIC;
    hdr.kind = kind;
    hdr.channel = channel;
    hdr.length = len;
    pthread_mutex_lock(&g_serial_wlock);
    int err = (g_serial_fd < 0) ? -1 : WriteExact(g_serial_fd, &hdr, sizeof(hdr));
    if (!err && len > 0 && data) {
        err = WriteExact(g_serial_fd, data, len);
    }
    pthread_mutex_unlock(&g_serial_wlock);
    return err;
}

static int FindVideoSerialPath(char *out, size_t out_sz)
{
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMasterPortDefault,
                                     IOServiceMatching("IOSerialBSDClient"), &it) != KERN_SUCCESS) {
        return -1;
    }
    int found = 0;
    for (io_service_t obj; (obj = IOIteratorNext(it)) != 0; IOObjectRelease(obj)) {
        CFTypeRef base = IORegistryEntryCreateCFProperty(obj, CFSTR("IOTTYBaseName"), kCFAllocatorDefault, 0);
        int match = 0;
        if (base && CFGetTypeID(base) == CFStringGetTypeID()) {
            match = CFEqual((CFStringRef)base, CFSTR("org.vim.video"));
        }
        if (base) CFRelease(base);
        if (!match) continue;

        io_registry_entry_t parent = 0, ctrl = 0;
        int is_virtio = 0;
        if (IORegistryEntryGetParentEntry(obj, kIOServicePlane, &parent) == KERN_SUCCESS) {
            if (IORegistryEntryGetParentEntry(parent, kIOServicePlane, &ctrl) == KERN_SUCCESS) {
                is_virtio = IOObjectConformsTo(ctrl, "AppleVirtIOConsole") ? 1 : 0;
                IOObjectRelease(ctrl);
            }
            IOObjectRelease(parent);
        }
        if (!is_virtio) continue;

        CFTypeRef callout = IORegistryEntryCreateCFProperty(obj, CFSTR("IOCalloutDevice"), kCFAllocatorDefault, 0);
        if (callout && CFGetTypeID(callout) == CFStringGetTypeID()) {
            if (CFStringGetCString((CFStringRef)callout, out, (CFIndex)out_sz, kCFStringEncodingUTF8)) {
                found = 1;
            }
        }
        if (callout) CFRelease(callout);
        if (found) { IOObjectRelease(obj); break; }
    }
    IOObjectRelease(it);
    return found ? 0 : -1;
}

static int OpenSerialPort(const char *path)
{
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);

    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        tio.c_cflag |= (CLOCAL | CREAD);
        tio.c_cc[VMIN] = 1;
        tio.c_cc[VTIME] = 0;
        tcsetattr(fd, TCSANOW, &tio);
    }
    return fd;
}

static void *ClientWorker(void *opaque)
{
    struct VIMRelayChan *ch = (struct VIMRelayChan *)opaque;
    uint32_t id = ch->id;
    int cfd = ch->client_fd;
    unsigned char *buf = (unsigned char *)malloc(VIM_RELAY_CHUNK);
    if (buf && SendMuxFrame(VIM_VID_MUX_OPEN, id, NULL, 0) == 0) {
        for (;;) {
            ssize_t n = recv(cfd, buf, VIM_RELAY_CHUNK, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            if (SendMuxFrame(VIM_VID_MUX_DATA, id, buf, (uint32_t)n) != 0) break;
        }
        SendMuxFrame(VIM_VID_MUX_CLOSE, id, NULL, 0);
    }
    free(buf);
    pthread_mutex_lock(&g_chan_lock);
    if (ch->in_use && ch->id == id) {
        shutdown(ch->client_fd, SHUT_RDWR);
        close(ch->client_fd);
        ch->client_fd = -1;
        ch->in_use = 0;
    }
    pthread_mutex_unlock(&g_chan_lock);
    return NULL;
}

static void *SerialReaderThread(void *unused)
{
    (void)unused;
    unsigned char *payload = NULL;
    size_t cap = 0;
    while (g_running) {
        struct VIMVideoMuxHdr hdr;
        if (ReadMuxHeader(g_serial_fd, &hdr) != 0) {
            usleep(100000);
            continue;
        }
        if (hdr.length > cap) {
            unsigned char *np = (unsigned char *)realloc(payload, hdr.length);
            if (!np) break;
            payload = np;
            cap = hdr.length;
        }
        if (hdr.length > 0 && ReadExact(g_serial_fd, payload, hdr.length) != 0) {
            break;
        }
        if (hdr.kind == VIM_VID_MUX_PING) {
            SendMuxFrame(VIM_VID_MUX_PONG, 0, NULL, 0);
            continue;
        }
        if (hdr.kind == VIM_VID_MUX_DATA || hdr.kind == VIM_VID_MUX_CLOSE) {
            int target_fd = -1;
            struct VIMRelayShmSlot *target_shm = NULL;
            pthread_mutex_lock(&g_chan_lock);
            for (int i = 0; i < VIM_RELAY_MAX_CHANS; ++i) {
                if (g_chans[i].in_use && g_chans[i].id == hdr.channel) {
                    target_fd = g_chans[i].client_fd;
                    target_shm = g_chans[i].shm_slot;
                    if (hdr.kind == VIM_VID_MUX_CLOSE && target_fd >= 0) {
                        shutdown(target_fd, SHUT_RDWR);
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&g_chan_lock);
            if (target_shm) {
                pthread_mutex_lock(&target_shm->rx_lock);
                if (hdr.kind == VIM_VID_MUX_DATA && hdr.length > 0) {
                    if (target_shm->rx_pos + hdr.length <= VIM_VIDEO_SHM_BUF_SIZE) {
                        memcpy(target_shm->data + target_shm->rx_pos, payload, hdr.length);
                        target_shm->rx_pos += hdr.length;
                    } else {
                        target_shm->rx_overflow = 1;
                    }
                } else if (hdr.kind == VIM_VID_MUX_CLOSE) {
                    target_shm->rx_closed = 1;
                }
                pthread_cond_signal(&target_shm->rx_cond);
                pthread_mutex_unlock(&target_shm->rx_lock);
            } else if (hdr.kind == VIM_VID_MUX_DATA && target_fd >= 0 && hdr.length > 0) {
                if (WriteExactTimeout(target_fd, payload, hdr.length, 3000) != 0) {
                    shutdown(target_fd, SHUT_RDWR);
                }
            }
        }
    }
    free(payload);
    return NULL;
}

static int RegisterClientChannel(int cfd)
{
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    int sockbuf = 256 * 1024;
    setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sockbuf, sizeof(sockbuf));
    setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &sockbuf, sizeof(sockbuf));

    pthread_mutex_lock(&g_chan_lock);
    int slot = -1;
    for (int i = 0; i < VIM_RELAY_MAX_CHANS; ++i) {
        if (!g_chans[i].in_use) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_chan_lock);
        return -1;
    }
    g_chans[slot].in_use = 1;
    g_chans[slot].id = g_next_chan_id++;
    if (g_next_chan_id == 0) g_next_chan_id = 1;
    g_chans[slot].client_fd = cfd;
    g_chans[slot].shm_slot = NULL;
    if (pthread_create(&g_chans[slot].thread, NULL, ClientWorker, &g_chans[slot]) == 0) {
        pthread_detach(g_chans[slot].thread);
    } else {
        g_chans[slot].client_fd = -1;
        g_chans[slot].in_use = 0;
        pthread_mutex_unlock(&g_chan_lock);
        return -1;
    }
    pthread_mutex_unlock(&g_chan_lock);
    return 0;
}

static int RegisterShmChannel(struct VIMRelayShmSlot *shm, uint32_t *out_id)
{
    pthread_mutex_lock(&g_chan_lock);
    int idx = -1;
    for (int i = 0; i < VIM_RELAY_MAX_CHANS; ++i) {
        if (!g_chans[i].in_use) { idx = i; break; }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&g_chan_lock);
        return -1;
    }
    uint32_t id = g_next_chan_id++;
    if (g_next_chan_id == 0) g_next_chan_id = 1;
    g_chans[idx].in_use = 1;
    g_chans[idx].id = id;
    g_chans[idx].client_fd = -1;
    g_chans[idx].shm_slot = shm;
    pthread_mutex_unlock(&g_chan_lock);
    *out_id = id;
    return 0;
}

static void UnregisterShmChannel(uint32_t id)
{
    pthread_mutex_lock(&g_chan_lock);
    for (int i = 0; i < VIM_RELAY_MAX_CHANS; ++i) {
        if (g_chans[i].in_use && g_chans[i].id == id) {
            g_chans[i].shm_slot = NULL;
            g_chans[i].client_fd = -1;
            g_chans[i].in_use = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_chan_lock);
}

static void WriteCapsFile(const char *path, const struct VIMVideoShmCaps *caps)
{
    char tmp[512];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    int ok = (WriteExact(fd, caps, sizeof(*caps)) == 0);
    close(fd);
    if (ok) {
        chmod(tmp, 0644);
        rename(tmp, path);
    } else {
        unlink(tmp);
    }
}

static void *PublishHostCapsThread(void *unused)
{
    (void)unused;
    for (int attempt = 0; attempt < 30 && g_running; ++attempt) {
        struct VIMVideoHelloHeader hello;
        memset(&hello, 0, sizeof(hello));
        hello.op = VIM_VIDEO_HELLO;
        hello.args[0] = VIM_VIDEO_WIRE_MAGIC;
        hello.args[1] = VIM_VIDEO_WIRE_VERSION;

        struct VIMVideoResp hresp;
        memset(&hresp, 0, sizeof(hresp));
        int ok = 0;

        int tfd = OpenHostTcpChannel();
        if (tfd >= 0) {
            ok = (WriteExact(tfd, &hello, sizeof(hello)) == 0 &&
                  ReadExact(tfd, &hresp, sizeof(hresp)) == 0 &&
                  hresp.status == 0 &&
                  hresp.results[0] == VIM_VIDEO_WIRE_MAGIC);
            close(tfd);
        } else if (g_serial_fd >= 0) {
            int sv[2] = { -1, -1 };
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
                int one = 1;
                setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
                if (RegisterClientChannel(sv[0]) == 0) {
                    ok = (WriteExact(sv[1], &hello, sizeof(hello)) == 0 &&
                          ReadExact(sv[1], &hresp, sizeof(hresp)) == 0 &&
                          hresp.status == 0 &&
                          hresp.results[0] == VIM_VIDEO_WIRE_MAGIC);
                    close(sv[1]);
                } else {
                    close(sv[0]);
                    close(sv[1]);
                }
            }
        }
        if (ok) {
            uint64_t host_caps = hresp.results[4];
            if (!host_caps) {
                if (hresp.results[2]) host_caps |= VIM_VID_CAP_H264_DEC | VIM_VID_CAP_H264_ENC;
                if (hresp.results[3]) host_caps |= VIM_VID_CAP_HEVC_DEC | VIM_VID_CAP_HEVC_ENC;
            }
            struct VIMVideoShmCaps caps;
            memset(&caps, 0, sizeof(caps));
            caps.magic = VIM_VIDEO_CAPS_MAGIC;
            caps.version = VIM_VIDEO_WIRE_VERSION;
            caps.relay_pid = (uint32_t)getpid();
            caps.host_caps = host_caps;
            WriteCapsFile(VIM_VIDEO_SHM_CAPS_PATH, &caps);
            WriteCapsFile(VIM_VIDEO_GPU_CAPS_PATH, &caps);
            return NULL;
        }
        sleep(1);
    }
    return NULL;
}

static int InitShmSlots(void)
{
    mkdir("/private/var/folders", 0755);
    mkdir("/private/var/folders/zz", 0755);
    if (mkdir(VIM_VIDEO_SHM_DIR, 0777) != 0 && errno != EEXIST) {
        return -1;
    }
    chmod(VIM_VIDEO_SHM_DIR, 0777);

    uint32_t my_pid = (uint32_t)getpid();
    for (uint32_t i = 0; i < VIM_VIDEO_SHM_SLOTS; ++i) {
        g_shm_slots[i].index = (int)i;
        g_shm_slots[i].fd = -1;
        g_shm_slots[i].base = MAP_FAILED;

        char path[256];
        snprintf(path, sizeof(path), "%s/slot-%02u.shm", VIM_VIDEO_SHM_DIR, i);
        int fd = open(path, O_RDWR | O_CREAT, 0666);
        if (fd < 0) continue;
        chmod(path, 0666);
        if (ftruncate(fd, (off_t)VIM_VIDEO_SHM_FILE_SIZE) != 0) {
            close(fd);
            continue;
        }
        void *base = mmap(NULL, VIM_VIDEO_SHM_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (base == MAP_FAILED) {
            close(fd);
            continue;
        }
        struct VIMVideoShmHdr *hdr = (struct VIMVideoShmHdr *)base;
        memset(hdr, 0, sizeof(*hdr));
        hdr->magic = VIM_VIDEO_SHM_MAGIC;
        __atomic_store_n(&hdr->relay_pid, my_pid, __ATOMIC_RELEASE);
        __atomic_store_n(&hdr->state, VIM_SHM_FREE, __ATOMIC_RELEASE);

        g_shm_slots[i].fd = fd;
        g_shm_slots[i].base = base;
        g_shm_slots[i].hdr = hdr;
        g_shm_slots[i].data = (unsigned char *)base + VIM_VIDEO_SHM_HDR_SIZE;
        pthread_mutex_init(&g_shm_slots[i].rx_lock, NULL);
        pthread_cond_init(&g_shm_slots[i].rx_cond, NULL);
    }
    return 0;
}

static void *ShmSlotWorker(void *opaque)
{
    struct VIMRelayShmSlot *slot = (struct VIMRelayShmSlot *)opaque;
    struct VIMVideoShmHdr *hdr = slot->hdr;
    unsigned char *data = slot->data;

    pthread_mutex_lock(&slot->rx_lock);
    slot->rx_pos = 0;
    slot->rx_closed = 0;
    slot->rx_overflow = 0;
    pthread_mutex_unlock(&slot->rx_lock);

    int tcp_fd = OpenHostTcpChannel();
    uint32_t chan_id = 0;
    if (tcp_fd < 0 &&
        (RegisterShmChannel(slot, &chan_id) != 0 ||
         SendMuxFrame(VIM_VID_MUX_OPEN, chan_id, NULL, 0) != 0)) {
        if (chan_id) UnregisterShmChannel(chan_id);
        hdr->resp_err = 1;
        __atomic_store_n(&hdr->state, VIM_SHM_ERROR, __ATOMIC_RELEASE);
        usleep(50000);
        __atomic_store_n(&hdr->client_pid, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&hdr->state, VIM_SHM_FREE, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->worker_active, 0, __ATOMIC_RELEASE);
        return NULL;
    }

    __atomic_store_n(&hdr->state, VIM_SHM_IDLE, __ATOMIC_RELEASE);

    uint32_t idle_ticks = 0;
    while (g_running) {
        uint32_t st = __atomic_load_n(&hdr->state, __ATOMIC_ACQUIRE);
        if (st == VIM_SHM_REQ_READY) {
            idle_ticks = 0;
            uint32_t rlen = hdr->req_len;
            int io_err = 0;
            if (rlen == 0 || rlen > VIM_VIDEO_SHM_BUF_SIZE) {
                io_err = 1;
            } else if (tcp_fd >= 0) {
                /* Fast path: dedicated flow-controlled TCP stream to host VIMVideoBridge
                 * (zero mux framing, zero AppleVirtIOConsole TTY stalls, zero extra copy). */
                if (WriteExact(tcp_fd, data, rlen) != 0) {
                    io_err = 1;
                } else {
                    struct VIMVideoResp resp;
                    if (ReadExact(tcp_fd, &resp, sizeof(resp)) != 0 ||
                        resp.payload_bytes > VIM_VIDEO_SHM_BUF_SIZE - sizeof(resp)) {
                        io_err = 1;
                    } else {
                        memcpy(data, &resp, sizeof(resp));
                        if (resp.payload_bytes > 0 &&
                            ReadExact(tcp_fd, data + sizeof(resp), resp.payload_bytes) != 0) {
                            io_err = 1;
                        } else {
                            hdr->resp_len = (uint32_t)sizeof(resp) + resp.payload_bytes;
                            hdr->resp_err = 0;
                        }
                    }
                }
            } else {
                /* Fallback path: virtio-serial org.vim.video mux when networking is off. */
                pthread_mutex_lock(&slot->rx_lock);
                slot->rx_pos = 0;
                slot->rx_overflow = 0;
                pthread_mutex_unlock(&slot->rx_lock);

                uint32_t off = 0;
                while (off < rlen) {
                    uint32_t chunk = rlen - off;
                    if (chunk > VIM_RELAY_CHUNK) chunk = VIM_RELAY_CHUNK;
                    if (SendMuxFrame(VIM_VID_MUX_DATA, chan_id, data + off, chunk) != 0) {
                        io_err = 1;
                        break;
                    }
                    off += chunk;
                }
                if (!io_err) {
                    struct timeval tv;
                    gettimeofday(&tv, NULL);
                    struct timespec deadline;
                    deadline.tv_sec = tv.tv_sec + 15;
                    deadline.tv_nsec = tv.tv_usec * 1000;

                    pthread_mutex_lock(&slot->rx_lock);
                    for (;;) {
                        if (slot->rx_overflow || slot->rx_closed) {
                            io_err = 1;
                            break;
                        }
                        if (slot->rx_pos >= sizeof(struct VIMVideoResp)) {
                            struct VIMVideoResp resp;
                            memcpy(&resp, data, sizeof(resp));
                            if (resp.payload_bytes > VIM_VIDEO_SHM_BUF_SIZE - sizeof(resp)) {
                                io_err = 1;
                                break;
                            }
                            size_t need = sizeof(resp) + resp.payload_bytes;
                            if (slot->rx_pos >= need) {
                                hdr->resp_len = (uint32_t)need;
                                hdr->resp_err = 0;
                                break;
                            }
                        }
                        int wr = pthread_cond_timedwait(&slot->rx_cond, &slot->rx_lock, &deadline);
                        if (wr == ETIMEDOUT || !g_running) {
                            io_err = 1;
                            break;
                        }
                    }
                    pthread_mutex_unlock(&slot->rx_lock);
                }
            }
            if (io_err) {
                hdr->resp_len = 0;
                hdr->resp_err = 1;
                __atomic_store_n(&hdr->state, VIM_SHM_ERROR, __ATOMIC_RELEASE);
                for (int w = 0; w < 200 && g_running; ++w) {
                    uint32_t cur = __atomic_load_n(&hdr->state, __ATOMIC_ACQUIRE);
                    if (cur == VIM_SHM_CLOSING || cur == VIM_SHM_FREE) break;
                    usleep(1000);
                }
                break;
            }
            __atomic_store_n(&hdr->state, VIM_SHM_RESP_READY, __ATOMIC_RELEASE);
            continue;
        }
        if (st == VIM_SHM_CLOSING || st == VIM_SHM_FREE) {
            break;
        }
        if (idle_ticks < 200) {
            sched_yield();
        } else {
            usleep(500);
        }
        idle_ticks++;
        if ((idle_ticks % 1000u) == 0u) {
            uint32_t cpid = __atomic_load_n(&hdr->client_pid, __ATOMIC_ACQUIRE);
            if (cpid > 1 && kill((pid_t)cpid, 0) != 0 && errno == ESRCH) {
                break;
            }
        }
    }

    if (tcp_fd >= 0) {
        close(tcp_fd);
    } else {
        SendMuxFrame(VIM_VID_MUX_CLOSE, chan_id, NULL, 0);
        UnregisterShmChannel(chan_id);
    }
    __atomic_store_n(&hdr->client_pid, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&hdr->state, VIM_SHM_FREE, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->worker_active, 0, __ATOMIC_RELEASE);
    return NULL;
}

static void *ShmWatcherThread(void *unused)
{
    (void)unused;
    while (g_running) {
        int any_started = 0;
        for (uint32_t i = 0; i < VIM_VIDEO_SHM_SLOTS; ++i) {
            struct VIMRelayShmSlot *slot = &g_shm_slots[i];
            if (!slot->hdr) continue;
            if (__atomic_load_n(&slot->worker_active, __ATOMIC_ACQUIRE)) continue;
            uint32_t st = __atomic_load_n(&slot->hdr->state, __ATOMIC_ACQUIRE);
            if (st == VIM_SHM_OPENING) {
                __atomic_store_n(&slot->worker_active, 1, __ATOMIC_RELEASE);
                pthread_t th;
                if (pthread_create(&th, NULL, ShmSlotWorker, slot) == 0) {
                    pthread_detach(th);
                    any_started = 1;
                } else {
                    __atomic_store_n(&slot->worker_active, 0, __ATOMIC_RELEASE);
                }
            } else if (st == VIM_SHM_CLOSING) {
                __atomic_store_n(&slot->hdr->client_pid, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&slot->hdr->state, VIM_SHM_FREE, __ATOMIC_RELEASE);
            }
        }
        if (!any_started) {
            usleep(1000);
        }
    }
    return NULL;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, HandleSignal);
    signal(SIGINT, HandleSignal);

    char dev_path[256];
    memset(dev_path, 0, sizeof(dev_path));
    int tcp_probe = OpenHostTcpChannel();
    if (tcp_probe >= 0) {
        /* Fast TCP path is live; avoid touching AppleVirtIOConsole TTY at all
         * (its kernel TTY driver can block on open/close after restarts). */
        close(tcp_probe);
    } else {
        for (int tries = 0; tries < 60 && g_running; ++tries) {
            if (FindVideoSerialPath(dev_path, sizeof(dev_path)) == 0) break;
            tcp_probe = OpenHostTcpChannel();
            if (tcp_probe >= 0) { close(tcp_probe); break; }
            sleep(1);
        }
        if (tcp_probe < 0) {
            if (dev_path[0]) {
                g_serial_fd = OpenSerialPort(dev_path);
            }
            if (g_serial_fd < 0) {
                return 0; /* Neither TCP nor org.vim.video port on this VM */
            }
        }
    }

    unlink(VIM_RELAY_SOCK_PATH);
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) { if (g_serial_fd >= 0) close(g_serial_fd); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, VIM_RELAY_SOCK_PATH, sizeof(addr.sun_path));
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 16) != 0) {
        close(lfd); if (g_serial_fd >= 0) close(g_serial_fd); return 1;
    }
    chmod(VIM_RELAY_SOCK_PATH, 0666);

    InitShmSlots();

    if (g_serial_fd >= 0) {
        pthread_t reader;
        if (pthread_create(&reader, NULL, SerialReaderThread, NULL) == 0) {
            pthread_detach(reader);
        }
    }

    pthread_t shm_watcher;
    if (pthread_create(&shm_watcher, NULL, ShmWatcherThread, NULL) == 0) {
        pthread_detach(shm_watcher);
    }

    pthread_t caps_pub;
    if (pthread_create(&caps_pub, NULL, PublishHostCapsThread, NULL) == 0) {
        pthread_detach(caps_pub);
    }

    while (g_running) {
        struct pollfd pfd = { lfd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0) continue;
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) continue;
        if (RegisterClientChannel(cfd) != 0) {
            close(cfd);
        }
    }

    close(lfd);
    unlink(VIM_RELAY_SOCK_PATH);
    /* Do not call close(g_serial_fd) while SerialReaderThread is blocked in
     * read(g_serial_fd) on AppleVirtIOConsole; closing an active TTY fd can
     * block indefinitely and stall launchctl bootout/restart. Process exit
     * cleanly tears down all fds immediately. */
    _exit(0);
}
