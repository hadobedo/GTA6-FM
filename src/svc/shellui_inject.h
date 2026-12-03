#pragma once
#include <sys/types.h>
#include <stdint.h>

#define SUI_RING_SLOTS   64
#define SUI_GRAIN        256
#define SUI_RING_SAMPLES (SUI_GRAIN * 2)

struct sui_ring {
    volatile uint32_t wr;
    volatile uint32_t rd;
    volatile int      quit;
    volatile int      volume;
    volatile int      paused;
    volatile int      handle;
    volatile int      out_ok;
    volatile int      out_err;
    int16_t           pcm[SUI_RING_SLOTS][SUI_RING_SAMPLES];
};

int sui_inject(pid_t *shellui_pid_out, intptr_t *ring_addr_out,
               intptr_t *overlay_addr_out,
               void (*log)(const char *, ...));
