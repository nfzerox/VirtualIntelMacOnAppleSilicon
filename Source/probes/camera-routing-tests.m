#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import "../VirtualIntelMac/VIMGuestFamilies.h"
#import "../VirtualIntelMac/VIMCameraCapture.h"

typedef struct VIMCameraAssembly {
    uint8_t frame[VIM_CAMERA_FRAME_BYTES];
    uint32_t filled;
    uint8_t fid;
    int fid_valid;
    int complete;
} VIMCameraAssembly;

static inline void vim_camera_assembly_init(VIMCameraAssembly *assembly) {
    memset(assembly, 0, sizeof *assembly);
}
static inline int vim_camera_assembly_packet(VIMCameraAssembly *assembly, const uint8_t *packet, int length) {
    unsigned payload;
    uint8_t fid;
    if (length < VIM_CAMERA_PAYLOAD_HEADER || !packet || packet[0] < VIM_CAMERA_PAYLOAD_HEADER ||
        packet[0] > length) return -1;
    fid = packet[1] & 1;
    payload = (unsigned)length - packet[0];
    if (assembly->fid_valid && fid != assembly->fid) {
        assembly->filled = 0;
        assembly->complete = 0;
    }
    assembly->fid = fid;
    assembly->fid_valid = 1;
    if (assembly->filled + payload > VIM_CAMERA_FRAME_BYTES) return -1;
    if (payload) memcpy(assembly->frame + assembly->filled, packet + packet[0], payload);
    assembly->filled += payload;
    if (packet[1] & 0x02) {
        assembly->complete = assembly->filled == VIM_CAMERA_FRAME_BYTES;
        return assembly->complete ? 1 : -1;
    }
    return 0;
}


static void Fail(const char *message) {
    fprintf(stderr, "camera routing: %s\n", message);
    exit(1);
}
static uint16_t LE16(const uint8_t *bytes) {
    return (uint16_t)(bytes[0] | (bytes[1] << 8));
}
static void Commit(VIMCameraStream *stream) {
    uint8_t probe[VIM_CAMERA_PROBE_BYTES];
    vim_camera_probe_bytes(probe);
    if (vim_camera_stream_control(stream, 0x2101, 0x0100, 1, probe, sizeof probe) != 0 ||
        vim_camera_stream_control(stream, 0x2101, 0x0200, 1, probe, sizeof probe) != 0)
        Fail("the device rejected its own probe");
    vim_camera_stream_set_interface(stream, 1, 1);
    if (!stream->streaming) Fail("commit plus alternate setting 1 did not start streaming");
}

static void CheckDescriptors(void) {
    const uint8_t guid[16] = {
        0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00,
        0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71
    };
    if (sizeof vim_camera_vc_header + sizeof vim_camera_camera_terminal + sizeof vim_camera_output_terminal != 40)
        Fail("video control descriptors do not match their header length");
    if (LE16(vim_camera_vc_header + 5) != 40 || vim_camera_vc_header[1] != 0x24)
        Fail("video control header is not USB Video Class 1.0");
    if (sizeof vim_camera_vs_header + sizeof vim_camera_format_uncompressed + sizeof vim_camera_frame_uncompressed +
        sizeof vim_camera_frame_tall != 101)
        Fail("video streaming descriptors do not match their header length");
    if (LE16(vim_camera_vs_header + 4) != 101 || vim_camera_vs_header[6] != 0x81)
        Fail("streaming header does not point at the isochronous endpoint");
    if (memcmp(vim_camera_format_uncompressed + 5, guid, 16) != 0)
        Fail("the only format is not YUY2");
    if (LE16(vim_camera_frame_uncompressed + 5) != VIM_CAMERA_WIDTH ||
        LE16(vim_camera_frame_uncompressed + 7) != VIM_CAMERA_HEIGHT)
        Fail("the first frame is not 640x240");
    if (vim_camera_format_uncompressed[4] != 2 || vim_camera_frame_tall[3] != VIM_CAMERA_FRAME_TALL ||
        LE16(vim_camera_frame_tall + 5) != 640 || LE16(vim_camera_frame_tall + 7) != 480)
        Fail("the second frame is not 640x480");
    if ((uint32_t)(vim_camera_frame_tall[17] | vim_camera_frame_tall[18] << 8 | vim_camera_frame_tall[19] << 16) !=
        2 * VIM_CAMERA_FRAME_BYTES)
        Fail("the 640x480 frame buffer size is wrong");
    {
        uint8_t desc[30];
        memcpy(desc, vim_camera_frame_tall, sizeof desc);
        vim_camera_frame_set_rate(desc, 10);
        if ((uint32_t)(desc[21] | desc[22] << 8 | desc[23] << 16 | (uint32_t)desc[24] << 24) != 1000000u ||
            (uint32_t)(desc[26] | desc[27] << 8 | desc[28] << 16 | (uint32_t)desc[29] << 24) != 1000000u ||
            (uint32_t)(desc[9] | desc[10] << 8 | desc[11] << 16 | (uint32_t)desc[12] << 24) != 640u * 480u * 16u * 10u)
            Fail("a frame descriptor does not carry its frame rate");
    }
}

static void CheckHighBandwidth(void) {
    VIMCameraStream stream;
    uint8_t packet[VIM_CAMERA_MAX_PACKET], probe[VIM_CAMERA_PROBE_BYTES];
    static uint8_t frame[VIM_CAMERA_SOURCE_BYTES];
    vim_camera_stream_init(&stream);
    stream.max_payload = VIM_CAMERA_HB_PACKET - VIM_CAMERA_PAYLOAD_HEADER;
    if (vim_camera_stream_control(&stream, 0xa181, 0x0100, 1, probe, sizeof probe) != VIM_CAMERA_PROBE_BYTES ||
        LE16(probe + 22) != VIM_CAMERA_HB_PACKET)
        Fail("the probe does not name the high-bandwidth packet size");
    Commit(&stream);
    vim_camera_stream_push_frame(&stream, frame, sizeof frame);
    if (vim_camera_stream_iso(&stream, packet, sizeof packet) != VIM_CAMERA_HB_PACKET)
        Fail("a high-bandwidth packet is not full");
    vim_camera_stream_fini(&stream);
}

static void CheckTallStream(void) {
    VIMCameraStream stream;
    uint8_t packet[1024], probe[VIM_CAMERA_PROBE_BYTES];
    static uint8_t frame[VIM_CAMERA_SOURCE_BYTES], received[2 * VIM_CAMERA_FRAME_BYTES];
    uint32_t filled = 0, line = VIM_CAMERA_WIDTH * 2, y;
    int result;
    vim_camera_stream_init(&stream);
    vim_camera_probe_bytes(probe);
    probe[3] = VIM_CAMERA_FRAME_TALL;
    if (vim_camera_stream_control(&stream, 0x2101, 0x0100, 1, probe, sizeof probe) != 0 ||
        vim_camera_stream_control(&stream, 0x2101, 0x0200, 1, probe, sizeof probe) != 0)
        Fail("the device rejected 640x480");
    vim_camera_stream_set_interface(&stream, 1, 1);
    if (vim_camera_stream_control(&stream, 0xa181, 0x0200, 1, probe, sizeof probe) != VIM_CAMERA_PROBE_BYTES ||
        probe[3] != VIM_CAMERA_FRAME_TALL ||
        (uint32_t)(probe[18] | probe[19] << 8 | probe[20] << 16) != 2 * VIM_CAMERA_FRAME_BYTES)
        Fail("the 640x480 commit does not report its frame size");
    for (y = 0; y < VIM_CAMERA_SOURCE_HEIGHT; y++) memset(frame + y * line, (int)(y & 0xff), line);
    vim_camera_stream_push_frame(&stream, frame, sizeof frame);
    for (;;) {
        result = vim_camera_stream_iso(&stream, packet, sizeof packet);
        if (result < 12 || filled + (uint32_t)result - 12 > sizeof received) Fail("the 640x480 frame overran");
        memcpy(received + filled, packet + 12, (size_t)result - 12);
        filled += (uint32_t)result - 12;
        if (packet[1] & 0x02) break;
    }
    if (filled != sizeof received) Fail("the 640x480 frame has the wrong length");
    for (y = 0; y < 480; y++)
        if (received[y * line] != (uint8_t)y || received[y * line + line - 1] != (uint8_t)y)
            Fail("640x480 lines are not the host's 480 lines");
    vim_camera_stream_fini(&stream);
}

static void CheckPlainStream(void) {
    VIMCameraStream stream;
    VIMCameraAssembly assembly;
    uint8_t packet[1024], probe[VIM_CAMERA_PROBE_BYTES];
    static uint8_t frame[VIM_CAMERA_SOURCE_BYTES], expected[VIM_CAMERA_FRAME_BYTES];
    const uint32_t line = VIM_CAMERA_WIDTH * 2;
    int result, packets = 0;
    vim_camera_stream_init(&stream);
    vim_camera_stream_set_interface(&stream, 1, 1);
    if (vim_camera_stream_iso(&stream, packet, sizeof packet) != -1)
        Fail("streaming started before the format was committed");
    Commit(&stream);
    if (vim_camera_stream_control(&stream, 0xa181, 0x0100, 1, probe, sizeof probe) != VIM_CAMERA_PROBE_BYTES ||
        LE16(probe + 22) != VIM_CAMERA_PAYLOAD_HEADER + VIM_CAMERA_PAYLOAD_BYTES)
        Fail("the probe does not name the packet size that arrives");
    result = vim_camera_stream_iso(&stream, packet, sizeof packet);
    if (result != VIM_CAMERA_PAYLOAD_HEADER + VIM_CAMERA_PAYLOAD_BYTES || packet[0] != 12 || !(packet[1] & 0x80))
        Fail("an idle camera did not send full UVC packets");
    vim_camera_stream_fini(&stream);

    vim_camera_stream_init(&stream);
    Commit(&stream);
    for (uint32_t y = 0; y < VIM_CAMERA_SOURCE_HEIGHT; y++) memset(frame + y * line, (int)(y & 0xff), line);
    frame[0] = 0x42;
    frame[line] = 0x99;
    if (vim_camera_stream_push_frame(&stream, frame, sizeof frame) != 0)
        Fail("the camera rejected a full frame");
    vim_camera_assembly_init(&assembly);
    while (!assembly.complete) {
        result = vim_camera_stream_iso(&stream, packet, sizeof packet);
        if (result < 12 || ++packets > 2000) Fail("the frame did not finish on the isochronous endpoint");
        if (vim_camera_assembly_packet(&assembly, packet, result) < 0)
            Fail("an isochronous packet was not a valid payload");
    }
    if (packets != (int)(VIM_CAMERA_FRAME_BYTES / VIM_CAMERA_PAYLOAD_BYTES))
        Fail("a frame is not exactly 320 full packets");
    for (uint32_t y = 0; y < VIM_CAMERA_HEIGHT; y++) memcpy(expected + y * line, frame + 2 * y * line, line);
    if (memcmp(assembly.frame, expected, sizeof expected) != 0)
        Fail("the 640x240 frame is not every other row of the picture that was sent");
    vim_camera_stream_fini(&stream);
}

static void CheckISightStream(void) {
    VIMCameraStream stream;
    uint8_t packet[1024];
    static uint8_t frame[VIM_CAMERA_SOURCE_BYTES];
    int result;
    uint32_t received = 0;
    vim_camera_stream_init(&stream);
    stream.isight = 1;
    Commit(&stream);
    if (vim_camera_stream_iso(&stream, packet, sizeof packet) != 0)
        Fail("the iSight sent data before the first picture");
    for (uint32_t i = 0; i < sizeof frame; i += 2) {
        frame[i] = 0x10;
        frame[i + 1] = 0x80;
    }
    vim_camera_stream_push_frame(&stream, frame, sizeof frame);
    result = vim_camera_stream_iso(&stream, packet, sizeof packet);
    if (result != 14 || packet[0] != 14 || packet[2] != 0x11 || packet[13] != 0xce)
        Fail("the iSight picture did not start with its signature packet");
    while (received < 2 * VIM_CAMERA_FRAME_BYTES) {
        result = vim_camera_stream_iso(&stream, packet, sizeof packet);
        if (result != VIM_CAMERA_PAYLOAD_BYTES) Fail("an iSight sample packet was not 960 bytes");
        if (packet[0] != 0x80 || packet[1] != 0x10) Fail("iSight samples are not UYVY");
        received += (uint32_t)result;
    }
    vim_camera_stream_fini(&stream);
}

static void CheckFeedAndDirectory(void) {
    VIMCameraSlots slots;
    VIMCameraDirectory directory;
    VIMCameraIngress ingress;
    VIMCameraFeed feed;
    VIMCameraStream streams[2];
    static uint8_t frame[VIM_CAMERA_SOURCE_BYTES];
    uint8_t message[2048], header[VIM_CAMERA_FRAME_HEADER_BYTES];
    const char *keys[] = {"builtin", "iphone"};
    const char *names[] = {"MacBook Pro Camera", "iPhone de Th\xc3\xa9o Camera"};
    const char *only[] = {"builtin"};
    int wrote, updated = 0, index;
    vim_camera_slots_init(&slots);
    if (vim_camera_slots_update(&slots, keys, names, 2) != 2 || strcmp(slots.key[1], "iphone") != 0)
        Fail("two host cameras did not take the first two slots");
    wrote = vim_camera_directory_write(message, sizeof message, &slots, 1, 1);
    if (wrote < 7 || vim_camera_directory_parse(&directory, message + 6, (unsigned)wrote - 6) < 0 ||
        directory.count != 2 || directory.mode != 1 || directory.preferred != 1 ||
        strcmp(directory.name[1], names[1]) != 0)
        Fail("the camera directory did not round-trip");
    if (vim_camera_slots_update(&slots, only, only, 1) != 0 || slots.present[1] != 0 ||
        strcmp(slots.key[1], "iphone") != 0)
        Fail("disconnecting the iPhone moved a slot");
    wrote = vim_camera_directory_write(message, sizeof message, &slots, 0, 0);
    if (vim_camera_directory_parse(&directory, message + 6, (unsigned)wrote - 6) < 0 ||
        directory.count != 2 || directory.present[1] != 0)
        Fail("a disconnected camera was published");
    slots.present[1] = 1;
    wrote = vim_camera_directory_write(message, sizeof message, &slots, 1, 1);
    memset(frame, 0x11, sizeof frame);
    vim_camera_frame_header(header, 1);
    vim_camera_ingress_init(&ingress);
    vim_camera_feed_init(&feed);
    vim_camera_stream_init(&streams[0]);
    vim_camera_stream_init(&streams[1]);
    for (index = 0; index < wrote; index++)
        vim_camera_ingress(&ingress, &feed, streams, 2, &directory, &updated, message + index, 1);
    vim_camera_ingress(&ingress, &feed, streams, 2, &directory, &updated, header, sizeof header);
    vim_camera_ingress(&ingress, &feed, streams, 2, &directory, &updated, frame, sizeof frame);
    if (!updated || directory.count != 2 || !streams[1].have_frame || streams[0].have_frame ||
        memcmp(streams[1].frame[streams[1].active], frame, sizeof frame) != 0)
        Fail("a picture after the directory did not reach its own camera");
    {
        static uint8_t joined[2 * (VIM_CAMERA_FRAME_HEADER_BYTES + VIM_CAMERA_SOURCE_BYTES)];
        size_t at = 0, step = 3, sizes[] = {3, 4093, 7, 65536, 1};
        unsigned k = 0;
        vim_camera_frame_header(joined, 0);
        memset(joined + VIM_CAMERA_FRAME_HEADER_BYTES, 0x22, VIM_CAMERA_SOURCE_BYTES);
        vim_camera_frame_header(joined + VIM_CAMERA_FRAME_HEADER_BYTES + VIM_CAMERA_SOURCE_BYTES, 1);
        memset(joined + 2 * VIM_CAMERA_FRAME_HEADER_BYTES + VIM_CAMERA_SOURCE_BYTES, 0x33, VIM_CAMERA_SOURCE_BYTES);
        while (at < sizeof joined) {
            step = sizes[k++ % 5];
            if (step > sizeof joined - at) step = sizeof joined - at;
            vim_camera_ingress(&ingress, &feed, streams, 2, &directory, &updated, joined + at, step);
            at += step;
        }
        if (!streams[0].have_frame || streams[0].frame[streams[0].active][0] != 0x22 ||
            streams[0].frame[streams[0].active][VIM_CAMERA_SOURCE_BYTES - 1] != 0x22 ||
            !streams[1].pending_valid ||
            streams[1].frame[streams[1].active ^ 1][0] != 0x33 ||
            streams[1].frame[streams[1].active ^ 1][VIM_CAMERA_SOURCE_BYTES - 1] != 0x33)
            Fail("pictures split across reads were misrouted or misaligned");
    }
    vim_camera_stream_fini(&streams[0]);
    vim_camera_stream_fini(&streams[1]);
    vim_camera_feed_fini(&feed);
}

static void CheckMJPEG(void) {
    VIMCameraStream stream;
    VIMCameraIngress ingress;
    VIMCameraFeed feed;
    VIMCameraDirectory directory;
    uint8_t packet[VIM_CAMERA_MAX_PACKET], probe[VIM_CAMERA_PROBE_BYTES], desc[30];
    uint8_t header[VIM_CAMERA_FRAME_HEADER_BYTES];
    static uint8_t yuy2[VIM_CAMERA_SOURCE_BYTES], jpeg[20000], received[20000];
    uint32_t filled = 0, i;
    int result, updated = 0, eof = 0;

    vim_camera_mjpeg_frame(desc, 2, 30);
    if (desc[0] != 30 || desc[2] != 0x07 || desc[3] != 2 || LE16(desc + 5) != 1920 || LE16(desc + 7) != 1080 ||
        desc[25] != 1 || (uint32_t)(desc[17] | desc[18] << 8 | desc[19] << 16) != VIM_CAMERA_JPEG_MAX_BYTES)
        Fail("the 1080p Motion-JPEG frame descriptor is wrong");
    if (vim_camera_format_mjpeg[2] != 0x06 || vim_camera_format_mjpeg[3] != VIM_CAMERA_FORMAT_MJPEG)
        Fail("the Motion-JPEG format descriptor is not format 2");

    vim_camera_stream_init(&stream);
    vim_camera_probe_bytes(probe);
    probe[2] = VIM_CAMERA_FORMAT_MJPEG; probe[3] = 1;
    if (vim_camera_stream_control(&stream, 0x2101, 0x0100, 1, probe, sizeof probe) == 0)
        Fail("a device without Motion-JPEG frames accepted one");
    vim_camera_stream_fini(&stream);

    vim_camera_stream_init(&stream);
    stream.mjpeg_frames = 2;
    stream.max_payload = VIM_CAMERA_HB_PACKET - VIM_CAMERA_PAYLOAD_HEADER;
    probe[3] = 3;
    if (vim_camera_stream_control(&stream, 0x2101, 0x0100, 1, probe, sizeof probe) == 0)
        Fail("a Motion-JPEG frame index past the advertised ones was accepted");
    probe[3] = 2;
    if (vim_camera_stream_control(&stream, 0x2101, 0x0100, 1, probe, sizeof probe) != 0 ||
        vim_camera_stream_control(&stream, 0x2101, 0x0200, 1, probe, sizeof probe) != 0)
        Fail("the device rejected 1080p Motion-JPEG");
    vim_camera_stream_set_interface(&stream, 1, 1);
    if (vim_camera_stream_control(&stream, 0xa181, 0x0200, 1, probe, sizeof probe) != VIM_CAMERA_PROBE_BYTES ||
        probe[2] != VIM_CAMERA_FORMAT_MJPEG || probe[3] != 2 ||
        (uint32_t)(probe[18] | probe[19] << 8 | probe[20] << 16) != VIM_CAMERA_JPEG_MAX_BYTES)
        Fail("the Motion-JPEG commit does not report its format, frame and buffer size");
    if (vim_camera_stream_status(&stream) != 0x21) Fail("the status byte does not carry the Motion-JPEG frame");
    if (vim_camera_stream_iso(&stream, packet, sizeof packet) != 0)
        Fail("a Motion-JPEG stream sent a picture before the first JPEG");
    if (vim_camera_stream_push_frame(&stream, yuy2, sizeof yuy2) == 0)
        Fail("an uncompressed picture reached a Motion-JPEG stream");
    for (i = 0; i < sizeof jpeg; i++) jpeg[i] = (uint8_t)(i * 7);
    if (vim_camera_stream_push_jpeg(&stream, jpeg, 12345) != 0) Fail("a JPEG was refused");
    for (;;) {
        result = vim_camera_stream_iso(&stream, packet, sizeof packet);
        if (result < 12 || filled + (uint32_t)result - 12 > sizeof received) Fail("the JPEG overran");
        memcpy(received + filled, packet + 12, (size_t)result - 12);
        filled += (uint32_t)result - 12;
        if (packet[1] & 0x02) { eof = 1; break; }
    }
    if (!eof || filled != 12345 || memcmp(received, jpeg, filled) != 0) Fail("the JPEG did not cross the bus intact");

    /* Switching back to YUY2 drops the JPEG and reports no Motion-JPEG frame. */
    vim_camera_probe_bytes(probe);
    if (vim_camera_stream_control(&stream, 0x2101, 0x0200, 1, probe, sizeof probe) != 0 ||
        vim_camera_stream_status(&stream) != 1 || stream.have_frame)
        Fail("switching to the uncompressed format kept Motion-JPEG state");
    probe[2] = VIM_CAMERA_FORMAT_MJPEG; probe[3] = 1;
    vim_camera_stream_control(&stream, 0x2101, 0x0200, 1, probe, sizeof probe);

    /* A JPEG message split across reads reaches the stream. */
    vim_camera_ingress_init(&ingress);
    vim_camera_feed_init(&feed);
    vim_camera_jpeg_header(header, 0, 777);
    for (i = 0; i < sizeof header; i++)
        vim_camera_ingress(&ingress, &feed, &stream, 1, &directory, &updated, header + i, 1);
    vim_camera_ingress(&ingress, &feed, &stream, 1, &directory, &updated, jpeg, 500);
    vim_camera_ingress(&ingress, &feed, &stream, 1, &directory, &updated, jpeg + 500, 277);
    if (!stream.have_frame || stream.frame_length[stream.active] != 777 ||
        memcmp(stream.frame[stream.active], jpeg, 777) != 0)
        Fail("a JPEG message did not reach its camera");
    /* An uncompressed frame after it is dropped, and the stream stays aligned. */
    vim_camera_frame_header(header, 0);
    vim_camera_ingress(&ingress, &feed, &stream, 1, &directory, &updated, header, sizeof header);
    vim_camera_ingress(&ingress, &feed, &stream, 1, &directory, &updated, yuy2, sizeof yuy2);
    vim_camera_jpeg_header(header, 0, 99);
    vim_camera_ingress(&ingress, &feed, &stream, 1, &directory, &updated, header, sizeof header);
    vim_camera_ingress(&ingress, &feed, &stream, 1, &directory, &updated, jpeg, 99);
    if (!stream.pending_valid || stream.frame_length[stream.active ^ 1] != 99)
        Fail("the stream lost alignment after a dropped picture");
    vim_camera_feed_fini(&feed);
    vim_camera_stream_fini(&stream);

    if (VIMCameraMJPEGFramesForSize(1920, 1080) != 2 || VIMCameraMJPEGFramesForSize(1280, 720) != 1 ||
        VIMCameraMJPEGFramesForSize(640, 480) != 0)
        Fail("Motion-JPEG frames do not follow the host camera");
    {
        /* A 4:3 host picture: red bands above and below its centered 16:9 area. */
        const NSInteger width = 160, height = 120, band = (height - width * 9 / 16) / 2;
        NSMutableData *tall = [NSMutableData dataWithLength:(NSUInteger)(width * height * 4)];
        uint8_t *bgra = tall.mutableBytes;
        for (NSInteger p = 0; p < width * height; p++) {
            NSInteger y = p / width;
            BOOL outside = y < band || y >= height - band;
            bgra[p * 4] = 0; bgra[p * 4 + 1] = outside ? 0 : 255;
            bgra[p * 4 + 2] = outside ? 255 : 0; bgra[p * 4 + 3] = 255;
        }
        NSData *encoded = VIMCameraJPEGFromBGRA(bgra, width, height, width * 4, 1);
        const uint8_t *bytes = encoded.bytes;
        if (encoded.length < 4 || bytes[0] != 0xff || bytes[1] != 0xd8 || encoded.length > VIM_CAMERA_JPEG_MAX_BYTES)
            Fail("the host did not make a JPEG");
        CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)encoded, NULL);
        CGImageRef image = source ? CGImageSourceCreateImageAtIndex(source, 0, NULL) : NULL;
        if (!image || CGImageGetWidth(image) != 1280 || CGImageGetHeight(image) != 720)
            Fail("the JPEG is not 1280x720");
        uint8_t rgba[4 * 1280];
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGContextRef context = CGBitmapContextCreate(rgba, 1280, 1, 8, 4 * 1280, space,
            (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
        for (int row = 0; row < 720; row += 40) {
            CGContextDrawImage(context, CGRectMake(0, -row, 1280, 720), image);
            for (int x = 0; x < 1280; x += 64)
                if (rgba[x * 4] > 128) Fail("a 4:3 camera was squeezed instead of center-cropped to 16:9");
        }
        CGContextRelease(context);
        CGColorSpaceRelease(space);
        CGImageRelease(image);
        CFRelease(source);
    }
}

static void CheckRouting(void) {
    VIMCameraStatus status;
    uint8_t on[] = {0, 1}, off[] = {0, 0};
    NSDictionary *expected = @{@"tiger": @",isight=on", @"leopard": @",isight=on",
        @"snowleopard": @",isight=on", @"lion": @"", @"mountainlion": @"",
        @"mavericks": @"", @"yosemite": @"", @"elcapitan": @"", @"sierra": @"", @"highsierra": @"",
        @"mojave": @"", @"catalina": @"", @"bigsur": @""};
    for (NSString *guest in expected) {
        if (![VIMCameraDeviceSuffix(guest) isEqual:expected[guest]])
            Fail("a guest family has the wrong camera personality");
        if (VIMCameraFrameRate(guest) != ([expected[guest] containsString:@"isight"] ? 10u : 30u))
            Fail("a guest family has the wrong camera frame rate");
    }
    if (vim_camera_function_for_slot(0, 0, 1) != 0 || vim_camera_function_for_slot(2, 2, 1) != 0 ||
        vim_camera_function_for_slot(2, 0, 1) != -1 || vim_camera_function_for_slot(1, 0, 3) != 1 ||
        vim_camera_function_for_slot(0, 0, 0) != -1 || vim_camera_function_for_slot(0, 1, 1) != -1 ||
        vim_camera_function_for_slot(1, 1, 1) != 0)
        Fail("host slots do not map onto the device's functions");
    vim_camera_status_init(&status, 2);
    if (vim_camera_function_should_run("autosense", 1, status.streaming[0]))
        Fail("Autosense started before the guest opened the stream");
    vim_camera_status_bytes(&status, on, sizeof on);
    if (!vim_camera_function_should_run("autosense", 1, status.streaming[0]))
        Fail("Autosense did not follow the opened camera");
    vim_camera_status_bytes(&status, off, sizeof off);
    if (vim_camera_function_should_run("autosense", 1, status.streaming[0]))
        Fail("Autosense stayed on after the guest closed the stream");
    {
        const uint8_t loaded[] = {VIM_CAMERA_STATUS_DRIVER, 1}, released[] = {VIM_CAMERA_STATUS_DRIVER, 0};
        uint8_t streamingBefore = status.streaming[0];
        if (status.driver) Fail("the driver light started on");
        vim_camera_status_bytes(&status, loaded, 1);
        vim_camera_status_bytes(&status, loaded + 1, 1);
        if (!status.driver || status.streaming[0] != streamingBefore)
            Fail("a split driver status was misread");
        vim_camera_status_bytes(&status, released, sizeof released);
        if (status.driver) Fail("the driver light stayed on after release");
    }
    if (!vim_camera_function_should_run("constant", 1, 0) || vim_camera_function_should_run("constant", 0, 0))
        Fail("Constant Output opened a camera the guest did not select");
    if (!vim_camera_function_should_run("testpattern", 1, 0) || vim_camera_function_should_run("off", 1, 1))
        Fail("Test Pattern or Off misbehaved");
    if (VIMCameraDeviceAdvertised(@{@"CameraDevice": @"disabled"}) || !VIMCameraDeviceAdvertised(@{@"CameraDevice": @"default"}))
        Fail("Disconnected does not decide whether the camera is attached");
    if (VIMCameraDeviceAdvertised(@{}))
        Fail("a new virtual Mac was not Disconnected by default");
    if (![VIMCameraMode(@{@"CameraDevice": @"default"}) isEqual:@"off"])
        Fail("a newly enabled camera did not default to No Picture");
    if (VIMCameraRoutingEnabled(@{@"CameraDevice": @"disabled"}) ||
        VIMCameraRoutingEnabled(@{@"CameraMode": @"testpattern"}) ||
        VIMCameraFunctions(@{@"CameraMode": @"testpattern"}).count)
        Fail("a disconnected camera was routed");
    if (VIMCameraModeUsesHostCamera(@"testpattern") || VIMCameraModeUsesHostCamera(@"off") ||
        !VIMCameraModeUsesHostCamera(@"constant") || !VIMCameraModeUsesHostCamera(@"autosense"))
        Fail("Test Pattern or Off would ask for camera access");
    if (!VIMCameraRoutingEnabled(@{@"CameraDevice": @"default", @"CameraMode": @"testpattern"}))
        Fail("Test Pattern waited for camera access");
    if (!VIMCameraChimesEnabled(@{}) || VIMCameraChimesEnabled(@{@"CameraChimesEnabled": @NO}))
        Fail("Autosense chimes default or setting misread");
}

static void CheckNoGuestPayloads(void) {
    NSFileManager *files = NSFileManager.defaultManager;
    for (NSString *guest in [files contentsOfDirectoryAtPath:@"prebuilt/PassthroughOpenGL" error:NULL]) {
        NSString *root = [NSString stringWithFormat:@"prebuilt/PassthroughOpenGL/%@/GuestTools", guest];
        if ([files fileExistsAtPath:[root stringByAppendingPathComponent:@"Camera"]] ||
            [files fileExistsAtPath:[root stringByAppendingPathComponent:@"opengl-tiger-camera"]])
            Fail("a guest ships a prebuilt camera payload");
    }
}

int main(void) {
    @autoreleasepool {
        static const uint8_t red[4] = {0, 0, 255, 255};
        NSData *picture;
        const uint8_t *pixels;
        CheckDescriptors();
        CheckPlainStream();
        CheckTallStream();
        CheckHighBandwidth();
        CheckISightStream();
        CheckFeedAndDirectory();
        CheckMJPEG();
        for (NSString *guest in @[@"tiger", @"leopard", @"snowleopard"])
            if (VIMCameraOffersMJPEG(guest)) Fail("MJPEG offered to a YUY2-only guest");
        for (NSString *guest in @[@"lion", @"mountainlion", @"mojave", @"catalina", @"bigsur", @"sonoma", @"tahoe"])
            if (!VIMCameraOffersMJPEG(guest)) Fail("MJPEG missing for a UVC guest");
        CheckRouting();
        CheckNoGuestPayloads();
        picture = VIMCameraYUY2FromBGRA(red, 1, 1, 4);
        pixels = picture.bytes;
        if (picture.length != VIM_CAMERA_SOURCE_BYTES || pixels[0] != 82 || pixels[1] != 91 ||
            pixels[2] != 82 || pixels[3] != 240)
            Fail("a camera buffer was not scaled to 640x480 YUY2");
        {
            // A 16:9 host picture: red side bars outside its centered 4:3 area.
            const NSInteger width = 160, height = 90, side = (width - height * 4 / 3) / 2;
            NSMutableData *wide = [NSMutableData dataWithLength:(NSUInteger)(width * height * 4)];
            uint8_t *bgra = wide.mutableBytes;
            for (NSInteger i = 0; i < width * height; i++) {
                NSInteger x = i % width;
                BOOL outside = x < side || x >= width - side;
                bgra[i * 4] = 0; bgra[i * 4 + 1] = outside ? 0 : 255;
                bgra[i * 4 + 2] = outside ? 255 : 0; bgra[i * 4 + 3] = 255;
            }
            picture = VIMCameraYUY2FromBGRA(bgra, width, height, width * 4);
            pixels = picture.bytes;
            for (NSUInteger i = 0; picture && i < picture.length; i += 4)
                if (pixels[i + 3] > 200) Fail("a 16:9 camera was squeezed instead of center-cropped to 4:3");
        }
        for (NSDictionary *device in VIMHostCameraDevices()) {
            if (![device[@"Name"] isKindOfClass:NSString.class] || ![device[@"UID"] length])
                Fail("camera enumeration did not keep a name and unique id");
        }
        printf("camera routing: all checks passed\n");
    }
    return 0;
}
