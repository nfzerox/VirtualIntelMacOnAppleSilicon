#include <ApplicationServices/ApplicationServices.h>
#include <CoreVideo/CoreVideo.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAMPLES 240

struct Clock {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    unsigned count;
    uint64_t times[SAMPLES];
};

static CVReturn tick(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *next,
                     CVOptionFlags input, CVOptionFlags *out, void *opaque)
{
    struct Clock *c = opaque;
    (void)link; (void)now; (void)next; (void)input; (void)out;
    pthread_mutex_lock(&c->lock);
    if (c->count < SAMPLES) c->times[c->count++] = mach_absolute_time();
    if (c->count == SAMPLES) pthread_cond_signal(&c->ready);
    pthread_mutex_unlock(&c->lock);
    return kCVReturnSuccess;
}

static int compare(const void *x, const void *y)
{
    double a = *(const double *)x, b = *(const double *)y;
    return a < b ? -1 : a > b;
}

static void print_modes(CGDirectDisplayID display)
{
    unsigned i;
#if __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 1060
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(display, NULL);
    CGDisplayModeRef current = CGDisplayCopyDisplayMode(display);
    size_t pixel_width = CGDisplayModeGetWidth(current), pixel_height = CGDisplayModeGetHeight(current);
    if (&CGDisplayModeGetPixelWidth != NULL) {
        pixel_width = CGDisplayModeGetPixelWidth(current);
        pixel_height = CGDisplayModeGetPixelHeight(current);
    }
    printf("\"CurrentMode\":{\"Width\":%zu,\"Height\":%zu,\"PixelWidth\":%zu,\"PixelHeight\":%zu,\"RefreshRate\":%.3f},\"Modes\":[",
           CGDisplayModeGetWidth(current), CGDisplayModeGetHeight(current), pixel_width, pixel_height,
           CGDisplayModeGetRefreshRate(current));
    CGDisplayModeRelease(current);
    for (i = 0; modes && i < (unsigned)CFArrayGetCount(modes); i++) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        printf("%s[%zu,%zu,%.3f]", i ? "," : "", CGDisplayModeGetWidth(mode),
               CGDisplayModeGetHeight(mode), CGDisplayModeGetRefreshRate(mode));
    }
    if (modes) CFRelease(modes);
#else
    CFArrayRef modes = CGDisplayAvailableModes(display);
    CFDictionaryRef current = CGDisplayCurrentMode(display);
    double rate = 0;
    long width = 0, height = 0;
    CFNumberGetValue(CFDictionaryGetValue(current, kCGDisplayRefreshRate), kCFNumberDoubleType, &rate);
    CFNumberGetValue(CFDictionaryGetValue(current, kCGDisplayWidth), kCFNumberLongType, &width);
    CFNumberGetValue(CFDictionaryGetValue(current, kCGDisplayHeight), kCFNumberLongType, &height);
    printf("\"CurrentMode\":{\"Width\":%ld,\"Height\":%ld,\"RefreshRate\":%.3f},\"Modes\":[", width, height, rate);
    for (i = 0; modes && i < (unsigned)CFArrayGetCount(modes); i++) {
        CFDictionaryRef mode = CFArrayGetValueAtIndex(modes, i);
        rate = 0; width = height = 0;
        CFNumberGetValue(CFDictionaryGetValue(mode, kCGDisplayRefreshRate), kCFNumberDoubleType, &rate);
        CFNumberGetValue(CFDictionaryGetValue(mode, kCGDisplayWidth), kCFNumberLongType, &width);
        CFNumberGetValue(CFDictionaryGetValue(mode, kCGDisplayHeight), kCFNumberLongType, &height);
        printf("%s[%ld,%ld,%.3f]", i ? "," : "", width, height, rate);
    }
#endif
    printf("],");
}

static void print_framebuffer(void)
{
    static const char *keys[] = {"VIMRefreshMilliHertz", "VIMHostVBL", "VIMHostVBLSource", "VIMVirtualVBL"};
    io_service_t service = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("VMsvga2"));
    unsigned i;
    printf("\"Framebuffer\":{\"VMsvga2\":%s", service ? "true" : "false");
    for (i = 0; service && i < sizeof(keys) / sizeof(keys[0]); i++) {
        CFStringRef key = CFStringCreateWithCString(NULL, keys[i], kCFStringEncodingUTF8);
        CFTypeRef value = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
        CFRelease(key);
        if (!value) continue;
        if (CFGetTypeID(value) == CFBooleanGetTypeID())
            printf(",\"%s\":%s", keys[i], CFBooleanGetValue(value) ? "true" : "false");
        else if (CFGetTypeID(value) == CFNumberGetTypeID()) {
            long long number = 0;
            CFNumberGetValue(value, kCFNumberLongLongType, &number);
            printf(",\"%s\":%lld", keys[i], number);
        }
        CFRelease(value);
    }
    if (service) IOObjectRelease(service);
    printf("},");
}

int main(void)
{
    CGDirectDisplayID display = CGMainDisplayID();
    CVDisplayLinkRef link = 0;
    struct Clock c;
    struct timeval now;
    struct timespec deadline;
    mach_timebase_info_data_t tb;
    double gaps[SAMPLES - 1], sum = 0, actual;
    CVTime nominal;
    CVReturn error;
    unsigned i, n;
    memset(&c, 0, sizeof c);
    pthread_mutex_init(&c.lock, NULL);
    pthread_cond_init(&c.ready, NULL);
    printf("{");
    print_modes(display);
    print_framebuffer();
    error = CVDisplayLinkCreateWithCGDisplay(display, &link);
    if (error || !link) { printf("\"CreateError\":%d}\n", error); return 1; }
    nominal = CVDisplayLinkGetNominalOutputVideoRefreshPeriod(link);
    error = CVDisplayLinkSetOutputCallback(link, tick, &c);
    if (!error) error = CVDisplayLinkStart(link);
    gettimeofday(&now, NULL);
    deadline.tv_sec = now.tv_sec + 10;
    deadline.tv_nsec = now.tv_usec * 1000;
    pthread_mutex_lock(&c.lock);
    while (!error && c.count < SAMPLES)
        if (pthread_cond_timedwait(&c.ready, &c.lock, &deadline)) break;
    pthread_mutex_unlock(&c.lock);
    actual = CVDisplayLinkGetActualOutputVideoRefreshPeriod(link);
    CVDisplayLinkStop(link);
    CVDisplayLinkRelease(link);
    printf("\"NominalHz\":%.3f,\"ActualHz\":%.3f,\"Samples\":%u,",
           nominal.timeValue ? (double)nominal.timeScale / nominal.timeValue : 0,
           actual > 0 ? 1 / actual : 0, c.count);
    if (c.count < 2) { printf("\"StartError\":%d}\n", error); return 1; }
    mach_timebase_info(&tb);
    n = c.count - 1;
    for (i = 0; i < n; i++) {
        gaps[i] = (c.times[i + 1] - c.times[i]) * (double)tb.numer / tb.denom / 1e6;
        sum += gaps[i];
    }
    qsort(gaps, n, sizeof *gaps, compare);
    printf("\"CallbackHz\":%.3f,\"GapMilliseconds\":{\"Mean\":%.3f,\"P10\":%.3f,\"P50\":%.3f,\"P90\":%.3f,\"Max\":%.3f}}\n",
           1000.0 * n / sum, sum / n, gaps[n / 10], gaps[n / 2], gaps[n * 9 / 10], gaps[n - 1]);
    return 0;
}
