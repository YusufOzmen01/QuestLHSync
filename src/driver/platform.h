// The bits of Windows and Linux the driver shares: the export macro for its entry point, a pause for the spin
// waits, a sleep, a monotonic millisecond clock and localtime. Everything else platform-shaped stays a #ifdef at
// its use.
#pragma once
#include <stdint.h>
#include <time.h>

#include <chrono>
#include <thread>

#ifdef _WIN32
#define QLHS_EXPORT __declspec(dllexport)
#else
#define QLHS_EXPORT __attribute__((visibility("default")))
#endif

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <emmintrin.h>
#endif

// YieldProcessor's pause, for the spin waits: x86's PAUSE, elsewhere a yield
inline void CpuPause() {
#if defined(_MSC_VER)
  YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
  _mm_pause();
#else
  std::this_thread::yield();
#endif
}

inline void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// monotonic milliseconds, as GetTickCount64's
inline uint64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

inline void LocalTime(const time_t *t, struct tm *tm) {
#ifdef _WIN32
  localtime_s(tm, t);
#else
  localtime_r(t, tm);
#endif
}