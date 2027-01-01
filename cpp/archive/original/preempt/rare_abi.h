#pragma once
#include <stdint.h>
// Shared only by the benchmark and the separately built test library.
struct RareInput {
    void *begin,*end;
    uint32_t seed,delay_ms,force_first;
    uint32_t count,next,stalls;
    uint32_t at[4],tid[4],before[4],after[4];
};
