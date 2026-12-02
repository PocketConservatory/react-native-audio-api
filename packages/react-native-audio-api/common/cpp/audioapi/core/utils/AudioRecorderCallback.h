#pragma once

#include <audioapi/core/AudioConsumer.h>
#include <audioapi/core/utils/Constants.h>
#include <audioapi/dsp/r8brain/Resampler.hpp>
#include <audioapi/encoding/StreamFormat.h>
#include <audioapi/events/EventCaller.hpp>
#include <audioapi/utils/AudioBuffer.hpp>
#include <audioapi/utils/AudioLayout.h>
#include <audioapi/utils/CircularArray.hpp>
#include <audioapi/utils/Macros.h>
#include <audioapi/utils/Result.hpp>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace audioapi {

class IAudioEventHandlerRegistry;

/// Delivers recorded audio to a JS `onAudioReady` callback, resampling and remixing from
/// the input stream's format to the one JS asked for.
class AudioRecorderCallback final : public AudioConsumer {
 public:
  AudioRecorderCallback(
      const std::shared_ptr<IAudioEventHandlerRegistry> &audioEventHandlerRegistry,
      float sampleRate,
      size_t bufferLength,
      int channelCount,
      uint64_t callbackId);

  /// Builds the converter from @p streamFormat to the callback's format.
  Result<NoneType, std::string> prepare(const StreamFormat &streamFormat) override;
  /// Converts the frames to the callback's format and emits every full callback buffer. Fails
  /// when the ring has no room for them; what fit is still emitted. The frames are taken to follow
  /// the previous ones without a gap, so their capture time is extrapolated from the last one given.
  Result<NoneType, std::string> consume(const AudioBuffer &frames, size_t numFrames) override;
  /// consume(), with @p time, when the first of @p frames was captured. Each emitted buffer carries
  /// the capture time of its own first frame, mapped back through the resampler.
  Result<NoneType, std::string>
  consumeCaptured(const AudioBuffer &frames, size_t numFrames, CaptureTime time) override;
  /// Emits what is left, even short of a full callback buffer.
  Result<NoneType, std::string> close() override;

  /// Unregisters the onAudioReady handler; later frames reach no JS.
  void invalidate() override;

 private:
  /// r8brain resamplers are built for a fixed maximum input block, so longer callbacks
  /// are fed through in chunks of this size.
  static constexpr int RESAMPLER_MAX_INPUT_FRAMES = 2048;

  Result<NoneType, std::string> prepareConversion(const StreamFormat &streamFormat);
  /// Remixes and/or resamples @p numFrames frames of @p frames chunk by chunk into the circular
  /// buffer.
  /// buffer. Stops at the first chunk the ring has no room for.
  Result<NoneType, std::string> convertAndPushChunks(const AudioBuffer &frames, int numFrames);
  /// Appends @p numFrames frames of @p frames, read from frame @p start, to the ring.
  Result<NoneType, std::string>
  pushChannels(const AudioBuffer &frames, size_t start, int numFrames);
  /// Emits every full callback buffer, or with @p flush everything the ring holds.
  void emitAudioData(bool flush = false);
  /// The capture time of the output frame @p outputFrame frames into the stream: the input frame
  /// it was resampled from, timed from the capture mark of the input buffer that frame came in.
  /// Drops the marks no later output frame can need.
  CaptureTime captureTimeOfOutputFrame(int64_t outputFrame);
  void invokeCallback(const std::shared_ptr<AudioBuffer> &buffer, int numFrames, CaptureTime time);
  void releaseProcessingResources();

  float sampleRate_;
  size_t bufferLength_;
  int channelCount_;
  uint64_t framesEmitted_ = 0;

  AudioLayout streamLayout_;

  EventCaller<AudioEvent::AUDIO_READY> audioReadyEvent_;

  // TODO: CircularAudioBuffer
  static constexpr size_t DEFAULT_RING_BUFFER_SIZE = 8192;
  std::vector<std::shared_ptr<CircularAudioArray>> circularBuffer_;

  /// Conversion chain, built only for the parts that are actually needed: r8brain
  /// resamples but does not remix, so a channel-count change goes through
  /// AudioBuffer::copy first. Null when the stream already matches the callback format.
  std::unique_ptr<r8b::MultiChannelResampler> resampler_;
  std::unique_ptr<AudioBuffer> remixedChunk_; // one chunk, callback channel count
  std::unique_ptr<AudioBuffer> resamplerOutput_;

  /// The capture time of the input frame at @p inputFrame frames into the stream.
  struct CaptureMark {
    double inputFrame;
    CaptureTime time;
  };
  /// One mark per consumeCaptured() buffer, oldest first, dropped once every output frame resampled
  /// from it has been emitted; so it holds at most the input behind what the ring and resampler
  /// hold. All three counts restart with each prepare().
  std::deque<CaptureMark> captureMarks_;
  /// Input frames converted into the ring. Fractional once the ring loses resampled frames.
  double inputFramesConverted_ = 0;
  /// Output frames emitted to JS.
  int64_t streamFramesEmitted_ = 0;
};

} // namespace audioapi
