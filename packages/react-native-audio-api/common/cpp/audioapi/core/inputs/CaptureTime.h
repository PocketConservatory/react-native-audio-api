#pragma once

#include <cstdint>
#include <optional>

namespace audioapi {

/// Where a buffer's capture time came from.
enum class CaptureTimeSource : uint8_t {
  /// The platform's own timestamp for the captured frames.
  Platform,
  /// Estimated by the input from when its callback ran.
  Fallback,
};

/// When the first frame of a recorded buffer was captured, on CLOCK_MONOTONIC (Android) or mach
/// host time (iOS): the clock the player's `presentationClockNowNs()` reads.
struct CaptureTime {
  int64_t timeNs = 0;
  CaptureTimeSource source = CaptureTimeSource::Fallback;

  bool operator==(const CaptureTime &) const = default;
};

/// A capture time as the audio thread stamps it. With @p framePosition set (>= 0), the stream
/// position of the buffer's first frame is resolved to a time against a CaptureAnchor of the same
/// @p epoch off the audio thread; @p time is what is used when none is available.
struct CaptureStamp {
  CaptureTime time;
  int64_t framePosition = -1;
  /// The input's stream run the position belongs to; positions of different epochs do not compare.
  uint32_t epoch = 0;
};

/// A stream position the platform has timed, from which other positions of the same epoch are
/// extrapolated at @p sampleRate.
struct CaptureAnchor {
  int64_t framePosition = 0;
  int64_t timeNs = 0;
  int32_t sampleRate = 0;
  uint32_t epoch = 0;
};

/// The capture time of @p stamp: mapped through @p anchor when the stamp carries a position and the
/// anchor shares its epoch, the stamp's own time otherwise.
[[nodiscard]] inline CaptureTime resolve(
    const CaptureStamp &stamp,
    const std::optional<CaptureAnchor> &anchor) {
  if (stamp.framePosition < 0 || !anchor.has_value() || anchor->epoch != stamp.epoch ||
      anchor->sampleRate <= 0) {
    return stamp.time;
  }

  constexpr int64_t NANOSECONDS_PER_SECOND = 1'000'000'000;
  // Split into whole seconds and a remainder, so delta * 1e9 cannot overflow without __int128,
  // which 32-bit Android lacks. Both parts truncate toward zero, so a negative delta works too.
  const int64_t delta = stamp.framePosition - anchor->framePosition;
  const int64_t seconds = delta / anchor->sampleRate;
  const int64_t remainderFrames = delta % anchor->sampleRate;
  const int64_t offsetNs = seconds * NANOSECONDS_PER_SECOND +
      remainderFrames * NANOSECONDS_PER_SECOND / anchor->sampleRate;
  return {.timeNs = anchor->timeNs + offsetNs, .source = CaptureTimeSource::Platform};
}

} // namespace audioapi
