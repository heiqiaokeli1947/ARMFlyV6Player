#ifndef PERF_H
#define PERF_H
#include "sys.h"
enum { PERF_SD, PERF_DECODE, PERF_FFT, PERF_MESH, PERF_LCD, PERF_AUDIO, PERF_COUNT };
extern volatile uint32_t perf_max_cycles[PERF_COUNT];
static __inline void perf_end(unsigned index, uint32_t start)
{
    uint32_t elapsed = DWT->CYCCNT - start;
    if (elapsed > perf_max_cycles[index]) perf_max_cycles[index] = elapsed;
}
#endif
