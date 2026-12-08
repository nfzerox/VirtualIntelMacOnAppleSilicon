/*
 * Genuine Apple USB Multitouch Trackpad emulation for macOS guests.
 *
 * Supports two Apple hardware personalities via the "model" property:
 *   - "mt2" (default, macOS 10.11+): Apple Magic Trackpad 2 (0x05ac:0x0265)
 *       Single HID interface (bInterfaceNumber=0), USB 2.0 High-Speed,
 *       sensor-configuration registers (0xd1/0xd3/0xd0/0xa1/0x7f/0xc8/0xd9/0xdb)
 *       selected via feature report 0x01, multitouch enabled via feature report
 *       {0x02, 0x01}, and Report ID 0x02 packets (12-byte header + N*9-byte fingers).
 *   - "wellspring" (Mac OS X 10.5-10.10): Apple Built-in Wellspring3 Trackpad
 *       (0x05ac:0x0236), composite USB 2.0 device with boot-mouse interface 0
 *       and multitouch interface 1 (bInterfaceNumber=1, EP2 IN), delivering
 *       26-byte header + N*28-byte Wellspring Type-2 finger frames.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-ui.h"
#include "qemu/module.h"
#include "qemu/queue.h"
#include "qemu/timer.h"
#include "hw/core/qdev-properties.h"
#include "hw/usb/usb.h"
#include "desc.h"
#include "migration/vmstate.h"

#define TYPE_USB_APPLE_TRACKPAD "usb-apple-trackpad"
OBJECT_DECLARE_SIMPLE_TYPE(USBAppleTrackpadState, USB_APPLE_TRACKPAD)

/* HID class control requests */
#define HID_GET_REPORT   0xa101
#define HID_GET_IDLE     0xa102
#define HID_GET_PROTOCOL 0xa103
#define HID_SET_REPORT   0x2109
#define HID_SET_IDLE     0x210a
#define HID_SET_PROTOCOL 0x210b

/* Magic Trackpad 2 surface & sensor dimensions */
#define VIM_MT2_PHYS_X   16000  /* 160.0 mm in 0.01 mm */
#define VIM_MT2_PHYS_Y   11490  /* 114.9 mm in 0.01 mm */
#define VIM_MT2_SENSOR_X 7612   /* [-3678 .. +3934] */
#define VIM_MT2_SENSOR_Y 5065   /* [-2478 .. +2587] */

/* Wellspring3 (0x0236) sensor dimensions */
#define VIM_WS_MIN_X    (-4460)
#define VIM_WS_MAX_X    (5166)
#define VIM_WS_MIN_Y    (-75)
#define VIM_WS_MAX_Y    (6700)

#define VIM_TP_MAX_FINGERS 10
#define VIM_TP_QUEUE_CAP   64
#define VIM_TP_MAX_REPORT  320  /* 26 + 10*28 = 306 bytes max */

typedef struct VimTpFingerState {
    uint8_t active;
    uint8_t id;
    uint8_t state;   /* 0=none, 4=contact, 7=stop */
    int16_t x;       /* normalized 0..10000 */
    int16_t y;       /* normalized 0..10000 (0=bottom, 10000=top) */
    int16_t prev_x;
    int16_t prev_y;
} VimTpFingerState;

struct USBAppleTrackpadState {
    USBDevice dev;
    USBEndpoint *intr;
    char *model;
    bool is_wellspring;

    /* Handshake / feature register state (migrated) */
    uint8_t mt_enabled;
    uint8_t idle;
    uint8_t protocol;
    uint8_t button;
    uint8_t f1_buf[8];
    uint8_t f1_len;
    uint32_t ts_ms;
    uint8_t frame_seq;
    uint32_t log_count;
    bool debug;

    /* Transient touch state & report ring (cleared on reset/post_load) */
    VimTpFingerState fingers[VIM_TP_MAX_FINGERS];
    uint8_t reports[VIM_TP_QUEUE_CAP][VIM_TP_MAX_REPORT];
    uint16_t report_lens[VIM_TP_QUEUE_CAP];
    uint32_t rhead;
    uint32_t rtail;

    QLIST_ENTRY(USBAppleTrackpadState) next;
};

static QLIST_HEAD(, USBAppleTrackpadState) apple_trackpads =
    QLIST_HEAD_INITIALIZER(apple_trackpads);

/* ---- Magic Trackpad 2 (0x05ac:0x0265) descriptors ---- */

enum {
    STR_MANUFACTURER = 1,
    STR_PRODUCT_MT2,
    STR_PRODUCT_WS,
    STR_SERIAL,
};

static const USBDescStrings desc_strings = {
    [STR_MANUFACTURER] = "Apple Inc.",
    [STR_PRODUCT_MT2]  = "Magic Trackpad 2",
    [STR_PRODUCT_WS]   = "Apple Internal Keyboard / Trackpad",
    [STR_SERIAL]       = "VIMTP0001",
};

static const uint8_t mt2_report_desc[] = {
    /* Mouse face (Report ID 2) */
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,
    0x09, 0x01, 0xa1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x85, 0x02,
    0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0x95, 0x04, 0x75, 0x08, 0x81, 0x01,
    0xc0, 0xc0,
    /* 16-byte vendor data channel (Report ID 0x3f) */
    0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01,
    0x06, 0x00, 0xff, 0x09, 0x0c,
    0x15, 0x00, 0x26, 0xff, 0x00,
    0x75, 0x08, 0x95, 0x10,
    0x85, 0x3f,
    0x81, 0x22,
    0xc0,
    /* 1387-byte vendor blob (Report ID 0x44) */
    0x06, 0x00, 0xff, 0x09, 0x0c,
    0xa1, 0x01,
    0x06, 0x00, 0xff, 0x09, 0x0c,
    0x15, 0x00, 0x26, 0xff, 0x00,
    0x85, 0x44,
    0x75, 0x08, 0x96, 0x6b, 0x05,
    0x81, 0x00,
    0xc0,
};

static const USBDescIface desc_iface_mt2_full = {
    .bInterfaceNumber   = 0,
    .bNumEndpoints      = 1,
    .bInterfaceClass    = USB_CLASS_HID,
    .bInterfaceSubClass = 0x01, /* Boot Interface */
    .bInterfaceProtocol = 0x02, /* Mouse */
    .ndesc              = 1,
    .descs = (USBDescOther[]) {
        {
            .data = (uint8_t[]) {
                0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22,
                sizeof(mt2_report_desc) & 0xff,
                (sizeof(mt2_report_desc) >> 8) & 0xff,
            },
        },
    },
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress = USB_DIR_IN | 0x01,
            .bmAttributes     = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize   = 64,
            .bInterval        = 4,
        },
    },
};

static const USBDescIface desc_iface_mt2_high = {
    .bInterfaceNumber   = 0,
    .bNumEndpoints      = 1,
    .bInterfaceClass    = USB_CLASS_HID,
    .bInterfaceSubClass = 0x01,
    .bInterfaceProtocol = 0x02,
    .ndesc              = 1,
    .descs = (USBDescOther[]) {
        {
            .data = (uint8_t[]) {
                0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22,
                sizeof(mt2_report_desc) & 0xff,
                (sizeof(mt2_report_desc) >> 8) & 0xff,
            },
        },
    },
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress = USB_DIR_IN | 0x01,
            .bmAttributes     = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize   = 128,
            .bInterval        = 5, /* 2^(5-1)*125us = 2 ms */
        },
    },
};

static const USBDescDevice desc_device_mt2_full = {
    .bcdUSB             = 0x0200,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE | USB_CFG_ATT_WAKEUP,
            .bMaxPower           = 50,
            .nif                 = 1,
            .ifs                 = &desc_iface_mt2_full,
        },
    },
};

static const USBDescDevice desc_device_mt2_high = {
    .bcdUSB             = 0x0200,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE | USB_CFG_ATT_WAKEUP,
            .bMaxPower           = 50,
            .nif                 = 1,
            .ifs                 = &desc_iface_mt2_high,
        },
    },
};

static const USBDesc desc_mt2 = {
    .id = {
        .idVendor      = 0x05ac,
        .idProduct     = 0x0265,
        .bcdDevice     = 0x0220,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct      = STR_PRODUCT_MT2,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &desc_device_mt2_full,
    .high = &desc_device_mt2_high,
    .str  = desc_strings,
};

/* ---- Wellspring3 (0x05ac:0x0236) descriptors for 10.5-10.10 ---- */

static const uint8_t ws_mouse_report_desc[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,
    0x09, 0x01, 0xa1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0xc0, 0xc0,
};

static const uint8_t ws_mt_report_desc[] = {
    0x06, 0x00, 0xff, 0x09, 0x01, 0xa1, 0x01,
    0x15, 0x00, 0x26, 0xff, 0x00,
    0x75, 0x08, 0x96, 0x00, 0x02, /* 512 bytes */
    0x09, 0x01, 0x81, 0x02,
    0xc0,
};

static const USBDescIface desc_ifaces_ws_high[] = {
    {
        .bInterfaceNumber   = 0,
        .bNumEndpoints      = 1,
        .bInterfaceClass    = USB_CLASS_HID,
        .bInterfaceSubClass = 0x01,
        .bInterfaceProtocol = 0x02,
        .ndesc              = 1,
        .descs = (USBDescOther[]) {
            {
                .data = (uint8_t[]) {
                    0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22,
                    sizeof(ws_mouse_report_desc) & 0xff,
                    (sizeof(ws_mouse_report_desc) >> 8) & 0xff,
                },
            },
        },
        .eps = (USBDescEndpoint[]) {
            {
                .bEndpointAddress = USB_DIR_IN | 0x01,
                .bmAttributes     = USB_ENDPOINT_XFER_INT,
                .wMaxPacketSize   = 8,
                .bInterval        = 7,
            },
        },
    },
    {
        .bInterfaceNumber   = 1,
        .bNumEndpoints      = 1,
        .bInterfaceClass    = USB_CLASS_HID,
        .bInterfaceSubClass = 0x00,
        .bInterfaceProtocol = 0x00,
        .ndesc              = 1,
        .descs = (USBDescOther[]) {
            {
                .data = (uint8_t[]) {
                    0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22,
                    sizeof(ws_mt_report_desc) & 0xff,
                    (sizeof(ws_mt_report_desc) >> 8) & 0xff,
                },
            },
        },
        .eps = (USBDescEndpoint[]) {
            {
                .bEndpointAddress = USB_DIR_IN | 0x02,
                .bmAttributes     = USB_ENDPOINT_XFER_INT,
                .wMaxPacketSize   = 512,
                .bInterval        = 5,
            },
        },
    },
};

static const USBDescIface desc_ifaces_ws_full[] = {
    {
        .bInterfaceNumber   = 0,
        .bNumEndpoints      = 1,
        .bInterfaceClass    = USB_CLASS_HID,
        .bInterfaceSubClass = 0x01,
        .bInterfaceProtocol = 0x02,
        .ndesc              = 1,
        .descs = (USBDescOther[]) {
            {
                .data = (uint8_t[]) {
                    0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22,
                    sizeof(ws_mouse_report_desc) & 0xff,
                    (sizeof(ws_mouse_report_desc) >> 8) & 0xff,
                },
            },
        },
        .eps = (USBDescEndpoint[]) {
            {
                .bEndpointAddress = USB_DIR_IN | 0x01,
                .bmAttributes     = USB_ENDPOINT_XFER_INT,
                .wMaxPacketSize   = 8,
                .bInterval        = 10,
            },
        },
    },
    {
        .bInterfaceNumber   = 1,
        .bNumEndpoints      = 1,
        .bInterfaceClass    = USB_CLASS_HID,
        .bInterfaceSubClass = 0x00,
        .bInterfaceProtocol = 0x00,
        .ndesc              = 1,
        .descs = (USBDescOther[]) {
            {
                .data = (uint8_t[]) {
                    0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22,
                    sizeof(ws_mt_report_desc) & 0xff,
                    (sizeof(ws_mt_report_desc) >> 8) & 0xff,
                },
            },
        },
        .eps = (USBDescEndpoint[]) {
            {
                .bEndpointAddress = USB_DIR_IN | 0x02,
                .bmAttributes     = USB_ENDPOINT_XFER_INT,
                .wMaxPacketSize   = 64,
                .bInterval        = 4,
            },
        },
    },
};

static const USBDescDevice desc_device_ws_full = {
    .bcdUSB             = 0x0200,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 2,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE | USB_CFG_ATT_WAKEUP,
            .bMaxPower           = 50,
            .nif                 = 2,
            .ifs                 = desc_ifaces_ws_full,
        },
    },
};

static const USBDescDevice desc_device_ws_high = {
    .bcdUSB             = 0x0200,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 2,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE | USB_CFG_ATT_WAKEUP,
            .bMaxPower           = 50,
            .nif                 = 2,
            .ifs                 = desc_ifaces_ws_high,
        },
    },
};

static const USBDesc desc_ws = {
    .id = {
        .idVendor      = 0x05ac,
        .idProduct     = 0x0236,
        .bcdDevice     = 0x0090,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct      = STR_PRODUCT_WS,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &desc_device_ws_full,
    .high = &desc_device_ws_high,
    .str  = desc_strings,
};

/* ---- Sensor configuration registers ---- */

static int tp_read_register(const USBAppleTrackpadState *s, int rid, uint8_t *out)
{
    uint8_t wl = VIM_MT2_PHYS_X & 0xff, wh = (VIM_MT2_PHYS_X >> 8) & 0xff;
    uint8_t hl = VIM_MT2_PHYS_Y & 0xff, hh = (VIM_MT2_PHYS_Y >> 8) & 0xff;
    uint8_t family = s->is_wellspring ? 0x64 : 0x81;
    uint8_t d1[] = { 0xd1, family };
    static const uint8_t d3[] = {
        0xd3, 0x01, 0x16, 0x1e, 0x03, 0x95, 0x00, 0x14, 0x1e, 0x62, 0x05, 0x00, 0x00
    };
    static const uint8_t d0[] = {
        0xd0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1e, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0e, 0x02, 0x00
    };
    static const uint8_t a1[] = { 0xa1, 0x00, 0x00, 0x05, 0x00, 0xfc, 0x01 };
    static const uint8_t s7f[] = { 0x7f, 0x00, 0x00, 0x00, 0x00 };

    switch (rid) {
    case 0xd1:
        memcpy(out, d1, sizeof(d1));
        return (int)sizeof(d1);
    case 0xd3:
        memcpy(out, d3, sizeof(d3));
        return (int)sizeof(d3);
    case 0xd0:
        memcpy(out, d0, sizeof(d0));
        return (int)sizeof(d0);
    case 0xa1:
        memcpy(out, a1, sizeof(a1));
        return (int)sizeof(a1);
    case 0x7f:
        memcpy(out, s7f, sizeof(s7f));
        return (int)sizeof(s7f);
    case 0xc8:
        out[0] = 0xc8;
        out[1] = 0x08;
        return 2;
    case 0xd9: {
        const uint8_t d9[] = {
            0xd9, wl, wh, 0, 0, hl, hh, 0, 0,
            0x44, 0xe3, 0x52, 0xff, 0xbd, 0x1e, 0xe4, 0x26
        };
        memcpy(out, d9, sizeof(d9));
        return (int)sizeof(d9);
    }
    case 0xdb: {
        const uint8_t db[] = {
            0xdb, 0x01, 0x02, 0x00,
            0xd1, family, 0x0d, 0x00,
            0xd3, 0x01, 0x16, 0x1e, 0x03, 0x95, 0x00, 0x14, 0x1e, 0x62, 0x05, 0x00, 0x00, 0x10, 0x00,
            0xd0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1e, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0e, 0x02, 0x00, 0x07, 0x00,
            0xa1, 0x00, 0x00, 0x05, 0x00, 0xfc, 0x01, 0x11, 0x00,
            0xd9, wl, wh, 0, 0, hl, hh, 0, 0, 0x44, 0xe3, 0x52, 0xff, 0xbd, 0x1e, 0xe4, 0x26,
            0x7f, 0x00, 0x00, 0x00, 0x00,
        };
        memcpy(out, db, sizeof(db));
        return (int)sizeof(db);
    }
    default:
        return 0;
    }
}

static void tp_select_register(USBAppleTrackpadState *s, int reg)
{
    uint8_t scratch[128];
    int n = tp_read_register(s, reg, scratch);
    if (n <= 0) {
        s->f1_len = 0;
        return;
    }
    s->f1_buf[0] = 0x01;
    s->f1_buf[1] = (uint8_t)reg;
    s->f1_buf[2] = 0x00;
    s->f1_buf[3] = (uint8_t)((n - 1) & 0xff);
    s->f1_buf[4] = (uint8_t)(((n - 1) >> 8) & 0xff);
    s->f1_len = 5;
}

/* ---- Report builders ---- */

static int tp_build_mt2_report(const USBAppleTrackpadState *s, uint8_t *out)
{
    int n = 0;
    int max_f = (s->dev.speed == USB_SPEED_HIGH) ? VIM_TP_MAX_FINGERS : 5;
    memset(out, 0, (size_t)(12 + 9 * max_f));
    out[0] = 0x02;
    out[1] = s->button & 1;
    out[8] = 0x31;

    for (int i = 0; i < VIM_TP_MAX_FINGERS && n < max_f; i++) {
        const VimTpFingerState *f = &s->fingers[i];
        if (!f->active) {
            continue;
        }
        /* Map normalized x,y in [0..10000] (y=0 bottom, y=10000 top) to
         * Magic Trackpad 2 centered 13-bit signed sensor coordinates. */
        int32_t sx = ((int32_t)f->x * VIM_MT2_SENSOR_X) / 10000;
        int32_t sy = ((int32_t)f->y * VIM_MT2_SENSOR_Y) / 10000;
        int16_t X = (int16_t)(sx - VIM_MT2_SENSOR_X / 2);
        int16_t Y = (int16_t)(sy - VIM_MT2_SENSOR_Y / 2);
        uint8_t off = (f->state == 0 || f->state == 7);
        uint8_t b[9];
        b[0] = (uint8_t)(X & 0xff);
        b[1] = (uint8_t)(((X >> 8) & 0x1f) | ((Y & 0x7) << 5));
        b[2] = (uint8_t)((Y >> 3) & 0xff);
        b[3] = (uint8_t)(((Y >> 11) & 0x3) | (off ? 0 : (2u << 2)) | ((f->state & 0x7) << 5));
        b[4] = off ? 0 : 20;   /* touch major */
        b[5] = off ? 0 : 20;   /* touch minor */
        b[6] = off ? 0 : 10;   /* size */
        b[7] = off ? 0 : (uint8_t)(s->button ? 120 : 5);
        b[8] = (uint8_t)((f->id & 0x0f) | (4u << 5)); /* straight orientation */
        memcpy(out + 12 + 9 * n, b, 9);
        n++;
    }
    out[7] = (n || s->button) ? 0x03 : 0x02;
    out[9] = (uint8_t)((s->ts_ms << 3) | 4);
    out[10] = (uint8_t)((s->ts_ms >> 5) & 0xff);
    out[11] = (uint8_t)((s->ts_ms >> 13) & 0xff);
    return 12 + 9 * n;
}

static inline void put_le16(uint8_t *p, int16_t v)
{
    uint16_t u = (uint16_t)v;
    p[0] = (uint8_t)(u & 0xff);
    p[1] = (uint8_t)((u >> 8) & 0xff);
}

static int tp_build_wellspring_report(USBAppleTrackpadState *s, uint8_t *out)
{
    int n = 0;
    memset(out, 0, 26);
    /* Apple Wellspring V3 binary path packet (parsed by AppleUSBMultitouchDriver
     * + MultitouchSupport _MTParse_V3BinaryPathOrImage):
     *   [0]     = 0x74 (V3 binary path packet)
     *   [1]     = incrementing frame sequence
     *   [2]     = 26 (0x1a, header length)
     *   [3]     = 2  (header version)
     *   [4..7]  = timestamp (uint32 LE)
     *   [12..13]= path payload bytes = 28 * n (uint16 LE)
     *   [14]    = finger count n
     *   [15]    = physical button bit
     *   [26..]  = n * 28-byte contact structs
     *   [end-2] = 16-bit LE byte-sum checksum over [0 .. end-3] */
    out[0] = 0x74;
    out[1] = ++s->frame_seq;
    out[2] = 26;
    out[3] = 2;
    out[4] = (uint8_t)(s->ts_ms & 0xff);
    out[5] = (uint8_t)((s->ts_ms >> 8) & 0xff);
    out[6] = (uint8_t)((s->ts_ms >> 16) & 0xff);
    out[7] = (uint8_t)((s->ts_ms >> 24) & 0xff);
    out[15] = s->button & 1;

    for (int i = 0; i < VIM_TP_MAX_FINGERS; i++) {
        const VimTpFingerState *f = &s->fingers[i];
        if (!f->active) {
            continue;
        }
        int16_t ax = (int16_t)(VIM_WS_MIN_X + ((int32_t)f->x * (VIM_WS_MAX_X - VIM_WS_MIN_X)) / 10000);
        int16_t ay = (int16_t)(VIM_WS_MIN_Y + ((int32_t)f->y * (VIM_WS_MAX_Y - VIM_WS_MIN_Y)) / 10000);
        int16_t rx = (int16_t)(((int32_t)(f->x - f->prev_x) * (VIM_WS_MAX_X - VIM_WS_MIN_X)) / 10000);
        int16_t ry = (int16_t)(((int32_t)(f->y - f->prev_y) * (VIM_WS_MAX_Y - VIM_WS_MIN_Y)) / 10000);
        uint8_t off = (f->state == 0 || f->state == 7);
        uint8_t *p = out + 26 + 28 * n;
        memset(p, 0, 28);
        p[0] = f->id;                            /* path index */
        p[1] = off ? 7 : 4;                      /* stage: 4=touching, 7=lift */
        p[2] = f->id;                            /* finger id */
        p[3] = 0;                                /* hand */
        put_le16(p + 4, ax);                     /* x */
        put_le16(p + 6, ay);                     /* y */
        put_le16(p + 8, rx);                     /* vx */
        put_le16(p + 10, ry);                    /* vy */
        put_le16(p + 12, off ? 0 : 400);         /* major axis */
        put_le16(p + 14, off ? 0 : 350);         /* minor axis */
        put_le16(p + 16, 0);                     /* angle */
        put_le16(p + 18, off ? 0 : 120);         /* size */
        put_le16(p + 20, off ? 0 : 100);         /* density */
        put_le16(p + 22, off ? 0 : 100);         /* z / pressure */
        n++;
    }
    uint16_t path_bytes = (uint16_t)(28 * n);
    out[12] = (uint8_t)(path_bytes & 0xff);
    out[13] = (uint8_t)((path_bytes >> 8) & 0xff);
    out[14] = (uint8_t)n;

    int body_len = 26 + 28 * n;
    uint16_t csum = 0;
    for (int i = 0; i < body_len; i++) {
        csum = (uint16_t)(csum + out[i]);
    }
    out[body_len] = (uint8_t)(csum & 0xff);
    out[body_len + 1] = (uint8_t)((csum >> 8) & 0xff);
    return body_len + 2;
}

static void tp_enqueue_report(USBAppleTrackpadState *s, uint32_t ts_ms)
{
    uint32_t now = ts_ms ? ts_ms : (uint32_t)(qemu_clock_get_ms(QEMU_CLOCK_REALTIME) & 0xffffffffu);
    s->ts_ms = (now > s->ts_ms) ? now : (s->ts_ms + 1);

    if (s->rtail - s->rhead >= VIM_TP_QUEUE_CAP) {
        s->rhead++; /* Drop oldest queued report to stay fresh */
    }
    uint32_t slot = s->rtail % VIM_TP_QUEUE_CAP;
    int len = s->is_wellspring
        ? tp_build_wellspring_report(s, s->reports[slot])
        : tp_build_mt2_report(s, s->reports[slot]);
    s->report_lens[slot] = (uint16_t)len;
    s->rtail++;
    if (s->intr) {
        usb_wakeup(s->intr, 0);
    }
}

/* ---- USB device callbacks ---- */

static void usb_apple_tp_handle_reset(USBDevice *dev)
{
    USBAppleTrackpadState *s = USB_APPLE_TRACKPAD(dev);
    s->mt_enabled = 0;
    s->f1_len = 0;
    s->button = 0;
    s->rhead = 0;
    s->rtail = 0;
    memset(s->fingers, 0, sizeof(s->fingers));
}

static void usb_apple_tp_handle_control(USBDevice *dev, USBPacket *p,
                                        int request, int value, int index,
                                        int length, uint8_t *data)
{
    USBAppleTrackpadState *s = USB_APPLE_TRACKPAD(dev);
    int ret = usb_desc_handle_control(dev, p, request, value, index, length, data);
    if (ret >= 0) {
        return;
    }

    switch (request) {
    case InterfaceRequest | USB_REQ_GET_DESCRIPTOR:
        if ((value >> 8) == 0x22) {
            const uint8_t *desc = NULL;
            size_t dlen = 0;
            if (!s->is_wellspring) {
                desc = mt2_report_desc;
                dlen = sizeof(mt2_report_desc);
            } else if (index == 0) {
                desc = ws_mouse_report_desc;
                dlen = sizeof(ws_mouse_report_desc);
            } else if (index == 1) {
                desc = ws_mt_report_desc;
                dlen = sizeof(ws_mt_report_desc);
            }
            if (desc) {
                size_t copy = MIN((size_t)length, dlen);
                memcpy(data, desc, copy);
                p->actual_length = (int)copy;
                return;
            }
        }
        p->status = USB_RET_STALL;
        break;

    case HID_GET_REPORT: {
        int rtype = (value >> 8) & 0xff;
        int rid = value & 0xff;
        if (s->debug && s->log_count < 96) {
            s->log_count++;
            fprintf(stderr, "[usb-apple-trackpad] GET_REPORT val=0x%04x idx=%d len=%d\n",
                    value, index, length);
        }
        if (rtype == 3) {
            if (rid == 0x01) {
                if (!s->f1_len) {
                    p->status = USB_RET_STALL;
                    return;
                }
                const uint8_t *src = s->f1_buf;
                int avail = (int)s->f1_len;
                uint8_t ws_f1[3];
                /* Wellspring AppleUSBMultitouch.kext omits the leading report ID byte
                 * on Feature 0x01 and requests 3 bytes ({status=0x00, len_lo, len_hi}). */
                if (s->is_wellspring && length == 3 && avail >= 5) {
                    ws_f1[0] = s->f1_buf[1];
                    ws_f1[1] = 0x00;
                    ws_f1[2] = s->f1_buf[3];
                    src = ws_f1;
                    avail = 3;
                } else if (s->is_wellspring && length == avail - 1) {
                    src = s->f1_buf + 1;
                    avail -= 1;
                }
                int copy = MIN(length, avail);
                memcpy(data, src, (size_t)copy);
                p->actual_length = copy;
                return;
            }
            if (rid == 0x00) {
                if (s->is_wellspring) {
                    memset(data, 0, (size_t)length);
                    if (length >= 1) {
                        data[0] = s->mt_enabled ? 0x08 : 0x01;
                    }
                    if (length >= 2) {
                        data[1] = 0x01;
                    }
                    p->actual_length = length;
                    return;
                }
                uint8_t reply[2] = { 0x00, 0x01 };
                int copy = MIN(length, 2);
                memcpy(data, reply, (size_t)copy);
                p->actual_length = copy;
                return;
            }
            if (rid == 0x02) {
                uint8_t reply[2] = {
                    0x02,
                    s->mt_enabled ? (s->is_wellspring ? 0x08 : 0x01) : 0x00
                };
                int copy = MIN(length, 2);
                memcpy(data, reply, (size_t)copy);
                p->actual_length = copy;
                return;
            }
            if (s->is_wellspring && (rid == 0x09 || rid == 0x0c || rid == 0xac)) {
                memset(data, 0, (size_t)length);
                if (length >= 1) {
                    data[0] = (rid == 0x0c) ? 0x01 : (rid == 0x09 ? (s->mt_enabled ? 0x01 : 0x00) : 0x02);
                }
                p->actual_length = length;
                return;
            }
            uint8_t regbuf[128];
            int n = tp_read_register(s, rid, regbuf);
            if (n > 0) {
                const uint8_t *src = regbuf;
                int avail = n;
                if (s->is_wellspring && length == n - 1) {
                    src = regbuf + 1;
                    avail = n - 1;
                }
                int copy = MIN(length, avail);
                memcpy(data, src, (size_t)copy);
                p->actual_length = copy;
                return;
            }
            if (s->debug && s->log_count < 96) {
                s->log_count++;
                fprintf(stderr, "[usb-apple-trackpad] GET_REPORT unknown rid=0x%02x rtype=%d idx=%d len=%d\n",
                        rid, rtype, index, length);
            }
            p->status = USB_RET_STALL;
            return;
        }
        if (rid == 0x02) {
            uint8_t rbuf[VIM_TP_MAX_REPORT];
            int n = s->is_wellspring
                ? tp_build_wellspring_report(s, rbuf)
                : tp_build_mt2_report(s, rbuf);
            int copy = MIN(length, n);
            memcpy(data, rbuf, (size_t)copy);
            p->actual_length = copy;
            return;
        }
        if (rid == 0x3f) {
            int copy = MIN(length, 16);
            memset(data, 0, (size_t)copy);
            p->actual_length = copy;
            return;
        }
        memset(data, 0, (size_t)length);
        p->actual_length = length;
        break;
    }

    case HID_SET_REPORT: {
        int rid = value & 0xff;
        if (s->debug && s->log_count < 96) {
            s->log_count++;
            fprintf(stderr, "[usb-apple-trackpad] SET_REPORT val=0x%04x idx=%d len=%d d0=0x%02x d1=0x%02x\n",
                    value, index, length,
                    length > 0 ? data[0] : 0, length > 1 ? data[1] : 0);
        }
        if (s->is_wellspring) {
            if (rid == 0x01 && length == 1) {
                tp_select_register(s, data[0]);
            } else if (rid == 0x01 && length >= 2 && data[0] == 0x01) {
                tp_select_register(s, data[1]);
            } else if (rid == 0x09 && length >= 1 && data[0] == 0x01) {
                s->mt_enabled = 1;
            } else if (rid == 0xac && length >= 1) {
                if (data[0] == 0x02) {
                    s->mt_enabled = 1;
                } else if (data[0] == 0x04) {
                    s->mt_enabled = 0;
                }
            } else if (rid == 0x02 && ((length >= 2 && data[0] == 0x02 && (data[1] & 0x09)) ||
                                       (length >= 1 && (data[0] & 0x08)))) {
                s->mt_enabled = 1;
            }
        } else if (length >= 2) {
            if (data[0] == 0x02 && (data[1] & 0x01)) {
                s->mt_enabled = 1;
            } else if (data[0] == 0x01) {
                tp_select_register(s, data[1]);
            }
        }
        p->actual_length = length;
        break;
    }

    case HID_GET_IDLE:
        data[0] = s->idle;
        p->actual_length = 1;
        break;

    case HID_SET_IDLE:
        s->idle = (uint8_t)(value >> 8);
        p->actual_length = 0;
        break;

    case HID_GET_PROTOCOL:
        data[0] = s->protocol;
        p->actual_length = 1;
        break;

    case HID_SET_PROTOCOL:
        s->protocol = (uint8_t)(value & 0xff);
        p->actual_length = 0;
        break;

    default:
        /* Accept vendor control requests gracefully so Apple driver probes do not stall. */
        if (((request >> 8) & 0x60) == 0x40) {
            if (request & USB_DIR_IN) {
                memset(data, 0, (size_t)length);
                p->actual_length = length;
            } else {
                p->actual_length = 0;
            }
            return;
        }
        p->status = USB_RET_STALL;
        break;
    }
}

static void usb_apple_tp_handle_data(USBDevice *dev, USBPacket *p)
{
    USBAppleTrackpadState *s = USB_APPLE_TRACKPAD(dev);
    uint8_t mt_ep = s->is_wellspring ? 2 : 1;

    if (p->pid != USB_TOKEN_IN) {
        p->status = USB_RET_STALL;
        return;
    }
    if (s->is_wellspring && p->ep->nr == 1) {
        /* Stub boot-mouse interface 0 stays idle; usb-tablet handles 1-finger cursor. */
        p->status = USB_RET_NAK;
        return;
    }
    if (p->ep->nr != mt_ep) {
        p->status = USB_RET_STALL;
        return;
    }
    if (!s->mt_enabled || s->rhead == s->rtail) {
        p->status = USB_RET_NAK;
        return;
    }
    uint32_t slot = s->rhead % VIM_TP_QUEUE_CAP;
    size_t len = MIN((size_t)s->report_lens[slot], p->iov.size);
    if (s->debug && s->log_count < 110) {
        s->log_count++;
        fprintf(stderr, "[usb-apple-trackpad] DATA IN ep=%d len=%zu (req=%zu) b0=0x%02x b16=0x%02x b22=%u\n",
                p->ep->nr, len, p->iov.size, s->reports[slot][0],
                len > 16 ? s->reports[slot][16] : 0,
                len > 22 ? s->reports[slot][22] : 0);
    }
    usb_packet_copy(p, s->reports[slot], len);
    s->rhead++;
}

static void usb_apple_tp_realize(USBDevice *dev, Error **errp)
{
    USBAppleTrackpadState *s = USB_APPLE_TRACKPAD(dev);
    s->is_wellspring = s->model && !strcmp(s->model, "wellspring");
    s->debug = getenv("VIM_TRACKPAD_DEBUG") != NULL;
    dev->usb_desc = s->is_wellspring ? &desc_ws : &desc_mt2;
    s->protocol = 1;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    s->intr = usb_ep_get(dev, USB_TOKEN_IN, s->is_wellspring ? 2 : 1);
    QLIST_INSERT_HEAD(&apple_trackpads, s, next);
}

static void usb_apple_tp_unrealize(USBDevice *dev)
{
    USBAppleTrackpadState *s = USB_APPLE_TRACKPAD(dev);
    QLIST_REMOVE(s, next);
}

static int usb_apple_tp_post_load(void *opaque, int version_id)
{
    USBAppleTrackpadState *s = opaque;
    s->rhead = 0;
    s->rtail = 0;
    s->button = 0;
    memset(s->fingers, 0, sizeof(s->fingers));
    return 0;
}

static const VMStateDescription vmstate_usb_apple_tp = {
    .name = "usb-apple-trackpad",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = usb_apple_tp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_USB_DEVICE(dev, USBAppleTrackpadState),
        VMSTATE_UINT8(mt_enabled, USBAppleTrackpadState),
        VMSTATE_UINT8(idle, USBAppleTrackpadState),
        VMSTATE_UINT8(protocol, USBAppleTrackpadState),
        VMSTATE_UINT8(button, USBAppleTrackpadState),
        VMSTATE_UINT8_ARRAY(f1_buf, USBAppleTrackpadState, 8),
        VMSTATE_UINT8(f1_len, USBAppleTrackpadState),
        VMSTATE_UINT32(ts_ms, USBAppleTrackpadState),
        VMSTATE_END_OF_LIST(),
    },
};

static const Property usb_apple_tp_properties[] = {
    DEFINE_PROP_STRING("model", USBAppleTrackpadState, model),
};

static void usb_apple_tp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->product_desc   = "Apple USB Multitouch Trackpad";
    uc->realize        = usb_apple_tp_realize;
    uc->unrealize      = usb_apple_tp_unrealize;
    uc->handle_reset   = usb_apple_tp_handle_reset;
    uc->handle_control = usb_apple_tp_handle_control;
    uc->handle_data    = usb_apple_tp_handle_data;
    dc->vmsd           = &vmstate_usb_apple_tp;
    device_class_set_props(dc, usb_apple_tp_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo usb_apple_tp_info = {
    .name          = TYPE_USB_APPLE_TRACKPAD,
    .parent        = TYPE_USB_DEVICE,
    .instance_size = sizeof(USBAppleTrackpadState),
    .class_init    = usb_apple_tp_class_init,
};

/* ---- QMP command: vim-trackpad-frame ---- */

static VimTpFingerState *tp_find_or_alloc_finger(USBAppleTrackpadState *s, uint8_t id)
{
    VimTpFingerState *free_slot = NULL;
    for (int i = 0; i < VIM_TP_MAX_FINGERS; i++) {
        if (s->fingers[i].active && s->fingers[i].id == id) {
            return &s->fingers[i];
        }
        if (!s->fingers[i].active && !free_slot) {
            free_slot = &s->fingers[i];
        }
    }
    return free_slot;
}

void qmp_vim_trackpad_frame(const char *device, int64_t ts_ms,
                            bool has_button, bool button,
                            VimTrackpadFingerList *fingers, Error **errp)
{
    USBAppleTrackpadState *target = NULL;
    USBAppleTrackpadState *iter;
    QLIST_FOREACH(iter, &apple_trackpads, next) {
        if (!device || (iter->dev.qdev.id && !strcmp(iter->dev.qdev.id, device))) {
            target = iter;
            break;
        }
    }
    if (!target) {
        error_setg(errp, "No usb-apple-trackpad device attached");
        return;
    }

    if (has_button) {
        target->button = button ? 1 : 0;
    }

    bool any_ending = false;
    bool seen[VIM_TP_MAX_FINGERS] = { false };

    for (VimTrackpadFingerList *node = fingers; node; node = node->next) {
        VimTrackpadFinger *in = node->value;
        if (in->id < 1 || in->id > 15) {
            continue;
        }
        double cx = in->x < 0.0 ? 0.0 : (in->x > 1.0 ? 1.0 : in->x);
        double cy = in->y < 0.0 ? 0.0 : (in->y > 1.0 ? 1.0 : in->y);
        int16_t nx = (int16_t)(cx * 10000.0 + 0.5);
        int16_t ny = (int16_t)(cy * 10000.0 + 0.5);

        VimTpFingerState *slot = tp_find_or_alloc_finger(target, (uint8_t)in->id);
        if (!slot) {
            continue;
        }
        int idx = (int)(slot - target->fingers);
        seen[idx] = true;

        if (in->phase == 0 || !slot->active) {
            slot->active = 1;
            slot->id = (uint8_t)in->id;
            slot->x = nx;
            slot->y = ny;
            slot->prev_x = nx;
            slot->prev_y = ny;
            slot->state = (in->phase == 2) ? 7 : 4;
            if (in->phase == 2) {
                any_ending = true;
            }
        } else if (in->phase == 1) {
            slot->prev_x = slot->x;
            slot->prev_y = slot->y;
            slot->x = nx;
            slot->y = ny;
            slot->state = 4;
        } else {
            slot->prev_x = slot->x;
            slot->prev_y = slot->y;
            slot->x = nx;
            slot->y = ny;
            slot->state = 7; /* stop */
            any_ending = true;
        }
    }

    /* Any previously active finger absent from the frame transitions cleanly to stop. */
    for (int i = 0; i < VIM_TP_MAX_FINGERS; i++) {
        if (target->fingers[i].active && !seen[i]) {
            target->fingers[i].state = 7;
            any_ending = true;
        }
    }

    uint32_t ts = (uint32_t)(ts_ms > 0 ? (uint64_t)ts_ms : 0u);
    tp_enqueue_report(target, ts);

    if (any_ending) {
        /* Clear stopped fingers and emit the follow-up release frame so Apple's
         * multitouch driver cleanly ends the gesture and computes release inertia. */
        for (int i = 0; i < VIM_TP_MAX_FINGERS; i++) {
            if (target->fingers[i].active && target->fingers[i].state == 7) {
                target->fingers[i].active = 0;
                target->fingers[i].state = 0;
            }
        }
        tp_enqueue_report(target, ts ? ts + 1 : 0);
    }
}

static void usb_apple_tp_register_types(void)
{
    type_register_static(&usb_apple_tp_info);
}

type_init(usb_apple_tp_register_types)
