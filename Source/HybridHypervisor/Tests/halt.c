#include "halt.h"
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

enum { ROUNDS = 200000, NAPS = 40, THREADS = 4, BURSTS = 5000 };
static EngineSleeper sleeper;
static unsigned published, taken;
static volatile unsigned long sink[THREADS * 16];

static void *producer(void *unused) {
    (void)unused;
    for (unsigned i = 1; i <= ROUNDS; i++) {
        __atomic_store_n(&published, i, __ATOMIC_RELEASE);
        engine_sleeper_wake(&sleeper);
        while (__atomic_load_n(&taken, __ATOMIC_ACQUIRE) != i) {
        }
    }
    return NULL;
}

static int ascending(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void *vcpu(void *arg) {
    long id = (long)arg;
    engine_burst_halt();
    for (int i = 0; i < BURSTS; i++) {
        engine_burst_resume();
        engine_burst_resume();
        for (int k = 0; k < 2000; k++)
            sink[id * 16] += (unsigned long)k * k;
        engine_burst_halt();
        engine_burst_halt();
        if (i % 64 == id)
            usleep(50);
    }
    engine_burst_resume();
    engine_burst_halt();
    return NULL;
}

static void test_bursts(void) {
    engine_burst_configure(2000000);
    pthread_t threads[THREADS];
    for (long i = 0; i < THREADS; i++)
        pthread_create(&threads[i], NULL, vcpu, (void *)i);
    for (int i = 0; i < THREADS; i++)
        pthread_join(threads[i], NULL);
    printf("%d threads, %d bursts each\n", THREADS, BURSTS);
}

int main(void) {
    test_bursts();
    if (!engine_sleeper_init(&sleeper))
        return 1;
    pthread_t thread;
    pthread_create(&thread, NULL, producer, NULL);
    for (unsigned i = 1; i <= ROUNDS; i++) {
        engine_sleeper_begin(&sleeper);
        while (__atomic_load_n(&published, __ATOMIC_ACQUIRE) != i)
            engine_sleeper_wait(&sleeper, 0);
        engine_sleeper_end(&sleeper);
        __atomic_store_n(&taken, i, __ATOMIC_RELEASE);
    }
    pthread_join(thread, NULL);

    mach_timebase_info_data_t scale;
    mach_timebase_info(&scale);
    uint64_t late[NAPS];
    for (int i = 0; i < NAPS; i++) {
        uint64_t deadline = mach_absolute_time() + 16667000ull * scale.denom / scale.numer;
        engine_sleeper_begin(&sleeper);
        while (mach_absolute_time() < deadline)
            engine_sleeper_wait(&sleeper, deadline);
        engine_sleeper_end(&sleeper);
        late[i] = (mach_absolute_time() - deadline) * scale.numer / scale.denom;
    }
    qsort(late, NAPS, sizeof *late, ascending);
    printf("sleep deadline missed by %llu us (median)\n", late[NAPS / 2] / 1000);
    return late[NAPS / 2] < 500000 ? 0 : 1;
}
