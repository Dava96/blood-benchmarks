#ifndef OB_CPU_PAUSE_H
#define OB_CPU_PAUSE_H

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
static inline void ob_cpu_pause(void) { _mm_pause(); }
#elif defined(__aarch64__)
static inline void ob_cpu_pause(void) { __asm__ __volatile__("yield" ::: "memory"); }
#else
static inline void ob_cpu_pause(void) {}
#endif

#endif /* OB_CPU_PAUSE_H */
