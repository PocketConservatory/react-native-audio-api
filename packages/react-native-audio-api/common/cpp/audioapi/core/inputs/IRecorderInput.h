#pragma once

#include <audioapi/core/inputs/CaptureTime.h>
#include <audioapi/core/inputs/RecorderInputEvents.h>
#include <audioapi/core/inputs/RouteLease.h>
#include <audioapi/encoding/StreamFormat.h>
#include <audioapi/utils/Macros.h>
#include <audioapi/utils/Result.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace audioapi {

class RecorderInputGate;
struct AudioRecorderOptions;

/// Why AudioRecorder opens its input.
enum class InputOpenPurpose : uint8_t {
  StartSession,
  ContinueSession,
};

/// @brief The platform's microphone capture stream, driven by AudioRecorder.
class IRecorderInput {
 public:
  IRecorderInput() = default;
  virtual ~IRecorderInput() = default;
  DELETE_COPY_AND_MOVE(IRecorderInput);

  virtual RouteLease acquireRoute() noexcept {
    return {};
  }

  virtual Result<NoneType, std::string> open(
      RouteLease route,
      InputOpenPurpose purpose,
      std::shared_ptr<RecorderInputGate> gate,
      RecorderInputEvents events) = 0;

  virtual Result<NoneType, std::string> start() = 0;
  virtual void pause() = 0;
  virtual Result<NoneType, std::string> resume() = 0;
  virtual void close() = 0;

  /// The recording session is over, as opposed to a close() whose input is reopened by a reroute.
  /// Called before that last close(), so whatever the platform reports about the closed stream
  /// finds the session already over.
  virtual void onSessionEnded() {}

  [[nodiscard]] virtual Result<StreamFormat, std::string> getCurrentFormat() const = 0;
  [[nodiscard]] virtual bool isRunning() const = 0;

  /// Whether the system silences this capture for someone else (a call, another recorder, the mic
  /// privacy toggle). Only a started stream is reported to have its silencing end, so the recorder
  /// keeps a paused input started meanwhile. Any thread; never blocks.
  [[nodiscard]] virtual bool isSilencedBySystem() const {
    return false;
  }
  [[nodiscard]] virtual double latency(double callbackSeconds) const = 0;

  /// The platform's latest timing of the open stream, for resolving the positions its stamps
  /// carry; nullopt when it has none. Called from a non-real-time thread, never with the
  /// recorder's control mutex held, so it may take the input's stream lock.
  [[nodiscard]] virtual std::optional<CaptureAnchor> captureAnchor() {
    return std::nullopt;
  }
};

std::shared_ptr<IRecorderInput> createPlatformRecorderInput(const AudioRecorderOptions &options);

} // namespace audioapi
