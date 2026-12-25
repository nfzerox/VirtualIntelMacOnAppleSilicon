#include "halt.h"
#include <AudioToolbox/AudioWorkInterval.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <stddef.h>
#include <sys/event.h>

enum { WAKE, DEADLINE };

bool engine_sleeper_init(EngineSleeper *s) {
    s->asleep = false;
    s->queue = kqueue();
    if (s->queue < 0)
        return false;
    struct kevent64_s wake;
    EV_SET64(&wake, WAKE, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 0, 0, 0);
    return kevent64(s->queue, &wake, 1, NULL, 0, 0, NULL) == 0;
}

void engine_sleeper_begin(EngineSleeper *s) {
    __atomic_store_n(&s->asleep, true, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void engine_sleeper_wait(EngineSleeper *s, uint64_t deadline) {
    struct kevent64_s timer, fired;
    EV_SET64(&timer, DEADLINE, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_CRITICAL | NOTE_ABSOLUTE | NOTE_MACHTIME, (int64_t)deadline, 0, 0, 0);
    kevent64(s->queue, &timer, deadline ? 1 : 0, &fired, 1, 0, NULL);
}

void engine_sleeper_end(EngineSleeper *s) { __atomic_store_n(&s->asleep, false, __ATOMIC_RELAXED); }

void engine_sleeper_wake(EngineSleeper *s) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&s->asleep, __ATOMIC_RELAXED))
        return;
    struct kevent64_s wake;
    EV_SET64(&wake, WAKE, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, 0, 0);
    kevent64(s->queue, &wake, 1, NULL, 0, 0, NULL);
}

static os_workgroup_interval_t interval;
static uint64_t deadline;
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static unsigned running;
static __thread bool counted, joined;
static __thread os_workgroup_join_token_s token;

void engine_burst_configure(uint64_t deadline_ns) {
    mach_timebase_info_data_t scale;
    mach_timebase_info(&scale);
    deadline = deadline_ns * scale.denom / scale.numer;
    interval = AudioWorkIntervalCreate("vCPU burst", OS_CLOCK_MACH_ABSOLUTE_TIME, NULL);
}

void engine_burst_halt(void) {
    if (!counted)
        return;
    counted = false;
    os_unfair_lock_lock(&lock);
    if (--running == 0 && joined)
        (void)os_workgroup_interval_finish(interval, NULL);
    os_unfair_lock_unlock(&lock);
    if (joined)
        os_workgroup_leave(interval, &token);
}

void engine_burst_resume(void) {
    if (!interval || counted)
        return;
    counted = true;
    joined = os_workgroup_join(interval, &token) == 0;
    os_unfair_lock_lock(&lock);
    if (running++ == 0 && joined) {
        uint64_t now = mach_absolute_time();
        (void)os_workgroup_interval_start(interval, now, now + deadline, NULL);
    }
    os_unfair_lock_unlock(&lock);
}
