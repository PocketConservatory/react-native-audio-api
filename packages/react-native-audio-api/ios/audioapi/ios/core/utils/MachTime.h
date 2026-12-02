#pragma once

#include <mach/mach_time.h>

#include <cstdint>

namespace audioapi {

/// Read once at load, so converting on an audio thread takes no lock.
inline const mach_timebase_info_data_t kHostTimebase = [] {
  mach_timebase_info_data_t timebase{};
  mach_timebase_info(&timebase);
  return timebase;
}();

/// Mach host time ticks (`mach_absolute_time()`, `AudioTimeStamp::mHostTime`) in nanoseconds.
[[nodiscard]] inline std::int64_t machTicksToNs(std::int64_t ticks) {
  return static_cast<std::int64_t>(
      static_cast<__int128>(ticks) * kHostTimebase.numer / kHostTimebase.denom);
}

} // namespace audioapi
