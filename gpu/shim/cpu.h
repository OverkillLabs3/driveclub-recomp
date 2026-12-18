// SPDX-License-Identifier: GPL-2.0-or-later
// host CPU cycle counter and spin-wait hint (x86-64: TSC and PAUSE; AArch64: the generic
// timer CNTVCT_EL0 and YIELD). The counter is only compared with itself (profiling, refresh
// intervals); its rate differs between hosts.
#pragma once

#include <cstdint>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

namespace DcCpu {

inline std::uint64_t Cycles() {
#if defined(__x86_64__) || defined(_M_X64)
    return __rdtsc();
#elif defined(__aarch64__)
    std::uint64_t value;
    asm volatile("mrs %0, cntvct_el0" : "=r"(value));
    return value;
#else
#error "No cycle counter for this architecture"
#endif
}

inline void Pause() {
#if defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}


} // namespace DcCpu
