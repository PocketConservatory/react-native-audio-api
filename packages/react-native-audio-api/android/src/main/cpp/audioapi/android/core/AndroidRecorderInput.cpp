#include <android/log.h>
#include <audioapi/android/core/AndroidRecorderInput.h>
#include <audioapi/android/system/NativeInputRouting.h>
#include <audioapi/android/system/NativeRecorderControl.h>
#include <dlfcn.h>

#include <audioapi/core/inputs/RecorderInputGate.h>
#include <audioapi/core/utils/Constants.h>
#include <audioapi/core/utils/OutputTimestamp.h>

#include <array>
#include <cassert>
#include <cstdint>
#include <ctime>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace audioapi {

namespace {

using AAudioGetFramesRead = int64_t (*)(void *aaudioStream);
using AAudioGetSampleRate = int32_t (*)(void *aaudioStream);

/// AAudio's own calls, resolved once: libaaudio is newer than the minimum SDK, so it is not linked.
struct AAudioCalls {
  AAudioGetFramesRead getFramesRead = nullptr;
  AAudioGetSampleRate getSampleRate = nullptr;
};

const AAudioCalls &aaudioCalls() {
  static const AAudioCalls calls = [] {
    AAudioCalls loaded;
    if (void *library = dlopen("libaaudio.so", RTLD_NOW)) {
      loaded.getFramesRead =
          reinterpret_cast<AAudioGetFramesRead>(dlsym(library, "AAudioStream_getFramesRead"));
      loaded.getSampleRate =
          reinterpret_cast<AAudioGetSampleRate>(dlsym(library, "AAudioStream_getSampleRate"));
    }
    return loaded;
  }();
  return calls;
}

/// Oboe's preset for each option. PlatformDefault sets none, which keeps Oboe's own default.
std::optional<oboe::InputPreset> toOboeInputPreset(
    AudioRecorderOptions::AndroidInputPreset preset) {
  using AndroidInputPreset = AudioRecorderOptions::AndroidInputPreset;
  switch (preset) {
    case AndroidInputPreset::PlatformDefault:
      return std::nullopt;
    case AndroidInputPreset::Generic:
      return oboe::InputPreset::Generic;
    case AndroidInputPreset::Camcorder:
      return oboe::InputPreset::Camcorder;
    case AndroidInputPreset::VoiceRecognition:
      return oboe::InputPreset::VoiceRecognition;
    case AndroidInputPreset::VoiceCommunication:
      return oboe::InputPreset::VoiceCommunication;
    case AndroidInputPreset::Unprocessed:
      return oboe::InputPreset::Unprocessed;
    case AndroidInputPreset::VoicePerformance:
      return oboe::InputPreset::VoicePerformance;
  }
  return std::nullopt;
}

} // namespace

AndroidRecorderInput::AndroidRecorderInput(const AudioRecorderOptions &options)
    : inputPreset_(options.androidInputPreset) {}

AndroidRecorderInput::~AndroidRecorderInput() {
  close();
}

RouteLease AndroidRecorderInput::acquireRoute() noexcept {
  std::optional<int32_t> deviceId;
  try {
    deviceId = NativeInputRouting::acquireInputRoute();
  } catch (const std::exception &exception) {
    __android_log_print(
        ANDROID_LOG_ERROR,
        "RN_AUDIOAPI",
        "Could not acquire the input route: %s",
        exception.what());
  }

  return RouteLease(
      new std::optional<int32_t>(deviceId), RouteReleaser{&NativeInputRouting::releaseInputRoute});
}

Result<NoneType, std::string> AndroidRecorderInput::open(
    RouteLease route,
    InputOpenPurpose purpose,
    std::shared_ptr<RecorderInputGate> gate,
    RecorderInputEvents events) {
  if (!route->has_value()) {
    if (purpose == InputOpenPurpose::StartSession) {
      return Err("The selected Bluetooth microphone could not be connected.");
    }
    __android_log_print(
        ANDROID_LOG_WARN,
        LOG_TAG,
        "The selected input could not be routed, continuing on the default input");
  }

  const int32_t deviceId = route->value_or(NativeInputRouting::kSystemDefaultDeviceId);
  auto streamResult = openStream(deviceId);
  if (streamResult.is_err()) {
    return Err(streamResult.unwrap_err());
  }

  auto stream = std::move(streamResult).unwrap();
  if (stream->getSampleRate() <= 0 || stream->getChannelCount() <= 0 ||
      stream->getBufferSizeInFrames() <= 0) {
    stream->close();
    return Err("Audio stream is not initialized.");
  }
  if (stream->getChannelCount() > MAX_CHANNEL_COUNT) {
    stream->close();
    return Err("Input channel count exceeds MAX_CHANNEL_COUNT");
  }

  // The selection is a preference, as on iOS: when the platform routes elsewhere (the device is
  // gone, or OpenSL ES, which ignores setDeviceId and reports kUnspecified), recording continues
  // on the routed device instead of failing.
  if (deviceId != NativeInputRouting::kSystemDefaultDeviceId && stream->getDeviceId() != deviceId) {
    __android_log_print(
        ANDROID_LOG_WARN,
        LOG_TAG,
        "Input device %d was requested, but the capture stream opened on device %d",
        deviceId,
        stream->getDeviceId());
  }
  NativeInputRouting::reportCaptureDevice(stream->getDeviceId());
  // Before start(), so a stream that starts already silenced is matched.
  captureSessionId_ = NativeRecorderControl::publishCaptureSession(stream->getSessionId());

  const auto sampleRate = static_cast<float>(stream->getSampleRate());
  channelCount_ = stream->getChannelCount();
  format_ = StreamFormat{
      .layout = {.sampleRate = sampleRate, .channelCount = channelCount_},
      .maxFramesPerBuffer = static_cast<size_t>(stream->getBufferSizeInFrames())};
  planarInput_ = AudioBuffer(format_.maxFramesPerBuffer, channelCount_, sampleRate);
  aaudioGetFramesRead_ = nullptr;
  aaudioRateScale_ = 1.0;
  if (void *aaudioStream = stream->getUnderlyingStream();
      aaudioStream != nullptr && stream->getAudioApi() == oboe::AudioApi::AAudio) {
    const auto &aaudio = aaudioCalls();
    const int32_t aaudioRate =
        aaudio.getSampleRate != nullptr ? aaudio.getSampleRate(aaudioStream) : 0;
    if (aaudio.getFramesRead != nullptr && aaudioRate > 0) {
      aaudioGetFramesRead_ = aaudio.getFramesRead;
      aaudioRateScale_ = static_cast<double>(stream->getSampleRate()) / aaudioRate;
    }
  }
  assert(gate_ == nullptr || gate_ == gate);
  if (gate_ == nullptr) {
    gate_ = std::move(gate);
  }

  {
    std::scoped_lock streamLock(streamMutex_);
    stream_ = std::move(stream);
    events_ = std::move(events);
    isTimestampUnsupported_ = false;
    epoch_.fetch_add(1, std::memory_order_relaxed);
  }
  route_ = std::move(route);

  return Ok(None);
}

Result<std::shared_ptr<oboe::AudioStream>, std::string> AndroidRecorderInput::openStream(
    int32_t deviceId) {
  oboe::AudioStreamBuilder builder;
  builder.setSharingMode(oboe::SharingMode::Exclusive)
      ->setDirection(oboe::Direction::Input)
      ->setFormat(oboe::AudioFormat::Float)
      ->setFormatConversionAllowed(true)
      ->setPerformanceMode(oboe::PerformanceMode::None)
      ->setSessionId(oboe::SessionId::Allocate)
      ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::Medium)
      ->setDataCallback(shared_from_this())
      ->setErrorCallback(shared_from_this());

  if (auto preset = toOboeInputPreset(inputPreset_)) {
    builder.setInputPreset(*preset);
  }

  if (deviceId != NativeInputRouting::kSystemDefaultDeviceId) {
    builder.setDeviceId(deviceId);
  }

  std::shared_ptr<oboe::AudioStream> stream;
  auto result = builder.openStream(stream);

  if (result != oboe::Result::OK || stream == nullptr) {
    return Err("Failed to open audio stream: " + std::string(oboe::convertToText(result)));
  }
  return Ok(std::move(stream));
}

Result<NoneType, std::string> AndroidRecorderInput::start() {
  if (stream_ == nullptr) {
    return Err("Audio stream is not open");
  }

  beginRun();
  auto result = stream_->requestStart();
  if (result != oboe::Result::OK) {
    return Err("Failed to start stream: " + std::string(oboe::convertToText(result)));
  }

  isStarted_.store(true, std::memory_order_release);
  return Ok(None);
}

/// Stops the stream and keeps it open for resume(). AAudio cannot pause an input stream, so a
/// stopped one is what lets the microphone go idle.
void AndroidRecorderInput::pause() {
  isStarted_.store(false, std::memory_order_release);

  if (stream_ != nullptr) {
    stream_->stop();
  }
}

Result<NoneType, std::string> AndroidRecorderInput::resume() {
  if (stream_ == nullptr) {
    return Err("Audio stream is not open");
  }

  beginRun();
  auto result = stream_->start();
  if (result != oboe::Result::OK) {
    return Err("Failed to resume stream: " + std::string(oboe::convertToText(result)));
  }

  isStarted_.store(true, std::memory_order_release);
  return Ok(None);
}

void AndroidRecorderInput::beginRun() {
  std::scoped_lock streamLock(streamMutex_);
  startedAtNs_ = steadyClockNowNs();
  epoch_.fetch_add(1, std::memory_order_relaxed);
}

int64_t AndroidRecorderInput::firstFramePosition(oboe::AudioStream &stream, int32_t numFrames)
    const {
  void *aaudioStream = stream.getUnderlyingStream();
  if (aaudioGetFramesRead_ == nullptr || aaudioStream == nullptr) {
    return -1;
  }

  // AAudio's counter rather than Oboe's getFramesRead(), which takes the stream's lock. AAudio
  // counts a buffer before handing it over: its MMAP callback loop reads it first, and its legacy
  // path increments "before because we already got the data". Through Oboe's FilterAudioStream the
  // position is scaled as its timestamps are, and off by at most one buffer of its block adapter.
  const auto framesRead = static_cast<int64_t>(
      static_cast<double>(aaudioGetFramesRead_(aaudioStream)) * aaudioRateScale_);
  return framesRead - numFrames;
}

void AndroidRecorderInput::close() {
  isStarted_.store(false, std::memory_order_release);

  {
    std::scoped_lock streamLock(streamMutex_);
    if (stream_ != nullptr) {
      stream_->requestStop();
      stream_->close();
      stream_.reset();
    }
  }

  route_ = nullptr;
}

void AndroidRecorderInput::onSessionEnded() {
  NativeRecorderControl::clearCaptureSession(captureSessionId_);
  captureSessionId_ = 0;
}

Result<StreamFormat, std::string> AndroidRecorderInput::getCurrentFormat() const {
  if (stream_ == nullptr) {
    return Err("audio stream is not open");
  }
  return Ok(format_);
}

bool AndroidRecorderInput::isRunning() const {
  return isStarted_.load(std::memory_order_acquire);
}

bool AndroidRecorderInput::isSilencedBySystem() const {
  return NativeRecorderControl::isCaptureSilenced();
}

double AndroidRecorderInput::latency(double callbackSeconds) const {
  std::scoped_lock streamLock(streamMutex_);

  if (stream_ == nullptr) {
    return 0.0;
  }

  const auto latencyResult = stream_->calculateLatencyMillis();
  if (latencyResult && latencyResult.value() > 0.0) {
    return latencyResult.value() / 1000.0;
  }

  if (callbackSeconds > 0.0) {
    return callbackSeconds;
  }

  const int32_t framesPerBurst = stream_->getFramesPerBurst();
  const int32_t sampleRate = stream_->getSampleRate();
  if (framesPerBurst > 0 && sampleRate > 0) {
    return static_cast<double>(framesPerBurst) / static_cast<double>(sampleRate);
  }

  return 0.0;
}

std::optional<CaptureAnchor> AndroidRecorderInput::captureAnchor() {
  std::scoped_lock streamLock(streamMutex_);

  if (stream_ == nullptr || !isStarted_.load(std::memory_order_acquire) ||
      isTimestampUnsupported_) {
    return std::nullopt;
  }

  const auto timestamp = stream_->getTimestamp(CLOCK_MONOTONIC);
  if (!timestamp) {
    if (timestamp.error() == oboe::Result::ErrorUnimplemented) {
      isTimestampUnsupported_ = true;
    }
    return std::nullopt;
  }
  // A timestamp from before the start is AAudio's stale pre-pause report.
  if (timestamp.value().timestamp < startedAtNs_) {
    return std::nullopt;
  }

  return CaptureAnchor{
      .framePosition = timestamp.value().position,
      .timeNs = timestamp.value().timestamp,
      .sampleRate = stream_->getSampleRate(),
      .epoch = epoch_.load(std::memory_order_relaxed)};
}

oboe::DataCallbackResult
AndroidRecorderInput::onAudioReady(oboe::AudioStream *stream, void *audioData, int32_t numFrames) {
  const int64_t callbackNs = steadyClockNowNs();
  // Before any member is read: a reopen reallocates planarInput_ and changes channelCount_ once
  // the recorder has disarmed the gate and waited for the callbacks that hold a pass.
  const auto pass = gate_->enter();
  const auto frames = static_cast<size_t>(numFrames);
  if (!pass || audioData == nullptr || numFrames <= 0 || frames > planarInput_.getSize()) {
    return oboe::DataCallbackResult::Continue;
  }

  planarInput_.deinterleaveFrom(static_cast<const float *>(audioData), frames);

  std::array<const float *, MAX_CHANNEL_COUNT> channels{};
  for (int channel = 0; channel < channelCount_; ++channel) {
    channels[channel] = planarInput_.getChannel(channel)->begin();
  }

  const int64_t bufferDurationNs =
      static_cast<int64_t>(numFrames) * 1'000'000'000 / stream->getSampleRate();
  const CaptureStamp stamp{
      .time = {.timeNs = callbackNs - bufferDurationNs, .source = CaptureTimeSource::Fallback},
      .framePosition = firstFramePosition(*stream, numFrames),
      .epoch = epoch_.load(std::memory_order_relaxed)};

  pass.deliver(channels.data(), channelCount_, numFrames, stamp);

  return oboe::DataCallbackResult::Continue;
}

void AndroidRecorderInput::onErrorAfterClose(oboe::AudioStream *stream, oboe::Result error) {
  if (error != oboe::Result::ErrorDisconnected) {
    return;
  }

  // The reroute below destroys the stream, which holds a reference to this input, and can stop the
  // session, which drops the recorder's.
  auto self = shared_from_this();

  std::optional<RecorderInputEvents> events;
  {
    std::scoped_lock streamLock(streamMutex_);
    // Reported late, for a stream that was already closed or replaced.
    if (stream_.get() != stream) {
      return;
    }
    events = events_;
  }

  events->lost();
}

std::shared_ptr<IRecorderInput> createPlatformRecorderInput(const AudioRecorderOptions &options) {
  return std::make_shared<AndroidRecorderInput>(options);
}

} // namespace audioapi
