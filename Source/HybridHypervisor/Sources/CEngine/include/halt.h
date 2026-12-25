#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int queue;
    bool asleep;
} EngineSleeper;

bool engine_sleeper_init(EngineSleeper *sleeper);
void engine_sleeper_begin(EngineSleeper *sleeper);
void engine_sleeper_wait(EngineSleeper *sleeper, uint64_t deadline);
void engine_sleeper_end(EngineSleeper *sleeper);
void engine_sleeper_wake(EngineSleeper *sleeper);
void engine_burst_configure(uint64_t deadline_ns);
void engine_burst_halt(void);
void engine_burst_resume(void);
