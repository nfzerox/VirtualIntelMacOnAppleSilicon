/* SPDX-License-Identifier: MIT */
#ifndef VIM_REFRESH_H
#define VIM_REFRESH_H
#include <stdint.h>
#include <stdlib.h>

#define VIM_REFRESH_MAX_RATES 16

static inline unsigned vim_refresh_rates(uint16_t rates[VIM_REFRESH_MAX_RATES])
{
    const char *cursor = getenv("VIM_DISPLAY_REFRESH_RATES");
    unsigned count = 0;
    while (cursor && *cursor && count < VIM_REFRESH_MAX_RATES) {
        char *end;
        long hz = strtol(cursor, &end, 10);
        if (end == cursor || hz < 24 || hz > 1000) {
            break;
        }
        rates[count++] = (uint16_t)hz;
        if (*end != ',') {
            break;
        }
        cursor = end + 1;
    }
    return count;
}

static inline uint16_t vim_refresh_preferred(uint16_t fallback)
{
    uint16_t rates[VIM_REFRESH_MAX_RATES];
    return vim_refresh_rates(rates) ? rates[0] : fallback;
}

#ifdef __OBJC__
static inline NSArray *vim_refresh_modes(uint32_t width, uint32_t height, uint16_t fallback)
{
    Class mode_class = NSClassFromString(@"PGDisplayMode");
    uint16_t rates[VIM_REFRESH_MAX_RATES];
    unsigned count = vim_refresh_rates(rates);
    if (!count) {
        rates[count++] = fallback;
    }
    NSMutableArray *modes = [NSMutableArray arrayWithCapacity:count];
    PGDisplayCoord_t size = { width, height };
    for (unsigned i = 0; mode_class && i < count; i++) {
        PGDisplayMode *mode = [[mode_class alloc] initWithSizeInPixels:size refreshRateInHz:rates[i]];
        if (mode) {
            [modes addObject:mode];
            [mode release];
        }
    }
    return modes;
}
#endif
#endif
