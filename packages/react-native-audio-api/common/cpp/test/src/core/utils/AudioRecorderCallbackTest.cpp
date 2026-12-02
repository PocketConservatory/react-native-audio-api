#include <audioapi/core/inputs/CaptureTime.h>
#include <audioapi/core/sources/SharedAudioBuffer.h>
#include <audioapi/core/utils/AudioRecorderCallback.h>
#include <audioapi/events/AudioEventPayload.h>
#include <gtest/gtest.h>
#include <test/src/MockAudioEventHandlerRegistry.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <tuple>
#include <variant>
#include <vector>

using namespace audioapi;

// NOLINTBEGIN

namespace {

constexpr uint64_t CALLBACK_ID = 7;
constexpr int64_t NS_PER_SECOND = 1'000'000'000;
/// An arbitrary uptime, far from zero so offsets from it are not mistaken for it.
constexpr int64_t T0_NS = 123'456'789'012'345;

struct Rates {
  float input;
  float output;
};

class AudioRecorderCallbackTest : public ::testing::TestWithParam<Rates> {
 protected:
  void SetUp() override {
    ON_CALL(*registry_, dispatchEvent(AudioEvent::AUDIO_READY, CALLBACK_ID, testing::_))
        .WillByDefault([this](AudioEvent, uint64_t, AudioEventPayload &&payload) {
          emitted_.push_back(std::get<AudioReadyPayload>(std::move(payload)));
          return true;
        });
  }

  void makeCallback(float outputRate, size_t bufferLength = 256) {
    callback_ = std::make_shared<AudioRecorderCallback>(
        registry_, outputRate, bufferLength, 1, CALLBACK_ID);
  }

  void prepare(float inputRate) {
    inputRate_ = inputRate;
    ASSERT_TRUE(callback_
                    ->prepare(
                        StreamFormat{
                            .layout = {.sampleRate = inputRate, .channelCount = 1},
                            .maxFramesPerBuffer = 4096})
                    .is_ok());
  }

  /// Feeds @p numFrames silent frames, with an impulse at @p impulseAt when it is in range,
  /// stamped @p timeNs.
  void feed(size_t numFrames, int64_t timeNs, int64_t impulseAt = -1) {
    AudioBuffer frames(numFrames, 1, inputRate_);
    if (impulseAt >= 0 && static_cast<size_t>(impulseAt) < numFrames) {
      (*frames.getChannel(0))[static_cast<size_t>(impulseAt)] = 1.0F;
    }
    ASSERT_TRUE(
        callback_
            ->consumeCaptured(
                frames, numFrames, {.timeNs = timeNs, .source = CaptureTimeSource::Platform})
            .is_ok());
  }

  /// Feeds @p numFrames contiguous frames from @p startNs in recorder-sized buffers.
  void feedRun(int64_t numFrames, int64_t startNs) {
    constexpr int64_t BUFFER_FRAMES = 480;
    for (int64_t start = 0; start < numFrames; start += BUFFER_FRAMES) {
      feed(
          static_cast<size_t>(std::min(BUFFER_FRAMES, numFrames - start)),
          inputFrameTime(startNs, start));
    }
  }

  /// The time of input frame @p frame of a run whose first frame was captured at @p startNs.
  int64_t inputFrameTime(int64_t startNs, int64_t frame) const {
    return startNs + static_cast<int64_t>(std::llround(frame * 1e9 / inputRate_));
  }

  double inputFrameSeconds(int64_t startNs, int64_t frame) const {
    return static_cast<double>(startNs) / NS_PER_SECOND + frame / static_cast<double>(inputRate_);
  }

  std::shared_ptr<testing::NiceMock<MockAudioEventHandlerRegistry>> registry_ =
      std::make_shared<testing::NiceMock<MockAudioEventHandlerRegistry>>();
  std::shared_ptr<AudioRecorderCallback> callback_;
  std::vector<AudioReadyPayload> emitted_;
  float inputRate_ = 0;
};

/// The output frame position, within the whole emitted stream, of the largest sample, and the
/// payload that holds it.
std::tuple<size_t, size_t> loudestFrame(const std::vector<AudioReadyPayload> &emitted) {
  size_t bestPayload = 0;
  size_t bestFrame = 0;
  float best = -1;
  for (size_t p = 0; p < emitted.size(); ++p) {
    const auto samples = emitted[p].buffer->sharedBuffer_->getSamples();
    for (size_t i = 0; i < static_cast<size_t>(emitted[p].numFrames); ++i) {
      const float value = std::fabs((*samples->getChannel(0))[i]);
      if (value > best) {
        best = value;
        bestPayload = p;
        bestFrame = i;
      }
    }
  }
  return {bestPayload, bestFrame};
}

INSTANTIATE_TEST_SUITE_P(
    Rates,
    AudioRecorderCallbackTest,
    ::testing::Values(Rates{48000, 48000}, Rates{48000, 16000}, Rates{44100, 16000}),
    [](const auto &info) {
      return std::to_string(static_cast<int>(info.param.input)) + "to" +
          std::to_string(static_cast<int>(info.param.output));
    });

TEST_P(AudioRecorderCallbackTest, AnImpulseIsEmittedAtTheTimeItWasCaptured) {
  constexpr int64_t BUFFER_FRAMES = 441;
  // A whole number of output frames at every rate pair, so the impulse peaks on one output frame.
  constexpr int64_t IMPULSE_FRAME = 4410;
  makeCallback(GetParam().output);
  prepare(GetParam().input);

  for (int64_t start = 0; start < 100 * BUFFER_FRAMES; start += BUFFER_FRAMES) {
    feed(BUFFER_FRAMES, inputFrameTime(T0_NS, start), IMPULSE_FRAME - start);
  }
  ASSERT_TRUE(callback_->close().is_ok());

  const auto [payload, frame] = loudestFrame(emitted_);
  const double emittedAt = emitted_[payload].captureTime + frame / GetParam().output;
  EXPECT_NEAR(emittedAt, inputFrameSeconds(T0_NS, IMPULSE_FRAME), 1.0 / GetParam().input);
  EXPECT_EQ(emitted_[payload].captureTimeSource, CaptureTimeSource::Platform);
}

TEST_P(AudioRecorderCallbackTest, DroppedFramesMoveOnlyTheBuffersThatStartAfterTheGap) {
  // Not a multiple of the 256-frame callback buffer, so one buffer straddles the gap.
  constexpr int64_t BUFFER_FRAMES = 500;
  constexpr int64_t GAP_FRAME = 40 * BUFFER_FRAMES;
  makeCallback(GetParam().output);
  prepare(GetParam().input);
  // The offloader dropped a second's worth of buffers: the next one arrives stamped a second late.
  const int64_t afterGapNs = inputFrameTime(T0_NS, GAP_FRAME) + NS_PER_SECOND;

  for (int64_t start = 0; start < 3 * GAP_FRAME; start += BUFFER_FRAMES) {
    feed(
        BUFFER_FRAMES,
        start < GAP_FRAME ? inputFrameTime(T0_NS, start)
                          : inputFrameTime(afterGapNs, start - GAP_FRAME));
  }
  ASSERT_TRUE(callback_->close().is_ok());

  const double outPerIn = GetParam().output / GetParam().input;
  const auto gapOutputFrame = static_cast<int64_t>(GAP_FRAME * outPerIn);
  // The buffers that straddle the gap, and that start after it.
  const int64_t straddling = gapOutputFrame / 256;
  const int64_t afterGap = straddling + 1;
  ASSERT_GT(emitted_.size(), static_cast<size_t>(afterGap));

  const int64_t straddlingInputFrame = std::llround(straddling * 256 / outPerIn);
  EXPECT_NEAR(
      emitted_[straddling].captureTime,
      inputFrameSeconds(T0_NS, straddlingInputFrame),
      1.0 / GetParam().input);
  const int64_t afterGapInputFrame = std::llround(afterGap * 256 / outPerIn);
  EXPECT_NEAR(
      emitted_[afterGap].captureTime,
      inputFrameSeconds(afterGapNs, afterGapInputFrame - GAP_FRAME),
      1.0 / GetParam().input);
}

TEST_P(AudioRecorderCallbackTest, TheNextSessionIsTimedFromItsOwnFirstFrame) {
  constexpr int64_t SECOND_SESSION_NS = T0_NS + 60 * NS_PER_SECOND;
  makeCallback(GetParam().output);

  prepare(GetParam().input);
  feedRun(48000, T0_NS);
  ASSERT_TRUE(callback_->close().is_ok());
  const size_t firstSessionBuffers = emitted_.size();

  prepare(GetParam().input);
  feedRun(48000, SECOND_SESSION_NS);
  ASSERT_TRUE(callback_->close().is_ok());

  ASSERT_GT(emitted_.size(), firstSessionBuffers);
  EXPECT_DOUBLE_EQ(
      emitted_[firstSessionBuffers].captureTime,
      static_cast<double>(SECOND_SESSION_NS) / NS_PER_SECOND);
}

TEST_P(AudioRecorderCallbackTest, ThePartialBufferFlushedOnCloseIsTimedFromItsFirstFrame) {
  makeCallback(GetParam().output);
  prepare(GetParam().input);

  feedRun(20000, T0_NS);
  ASSERT_TRUE(callback_->close().is_ok());

  ASSERT_GE(emitted_.size(), 2U);
  const auto &last = emitted_.back();
  EXPECT_LT(last.numFrames, 256);
  const int64_t lastOutputFrame = static_cast<int64_t>(emitted_.size() - 1) * 256;
  EXPECT_NEAR(
      last.captureTime,
      static_cast<double>(T0_NS) / NS_PER_SECOND + lastOutputFrame / GetParam().output,
      1.0 / GetParam().input);
}

TEST_F(AudioRecorderCallbackTest, OutputTheRingLostDoesNotShiftTheFramesAfterIt) {
  makeCallback(48000);
  prepare(8000);
  // r8brain primes on the first 2048-frame chunk and then emits 10302 frames for the second, more
  // than the 8192-frame ring holds. That chunk's output is lost after the resampler took it in, and
  // it is far from proportional to its input (2048 in, ~1717 worth out), so miscounting it shifts
  // every later frame by hundreds of input frames.
  AudioBuffer oversized(4096, 1, 8000);
  EXPECT_TRUE(callback_
                  ->consumeCaptured(
                      oversized, 4096, {.timeNs = T0_NS, .source = CaptureTimeSource::Platform})
                  .is_err());
  emitted_.clear();

  constexpr int64_t IMPULSE_FRAME = 1000;
  constexpr int64_t RESUMED_NS = T0_NS + 60 * NS_PER_SECOND;
  for (int64_t start = 0; start < 20 * 480; start += 480) {
    feed(480, inputFrameTime(RESUMED_NS, start), IMPULSE_FRAME - start);
  }
  ASSERT_TRUE(callback_->close().is_ok());

  const auto [payload, frame] = loudestFrame(emitted_);
  const double emittedAt = emitted_[payload].captureTime + frame / 48000.0;
  EXPECT_NEAR(emittedAt, inputFrameSeconds(RESUMED_NS, IMPULSE_FRAME), 1.0 / 48000);
}

TEST_F(AudioRecorderCallbackTest, WithoutResamplingEveryBufferIsTimedExactly) {
  makeCallback(48000);
  prepare(48000);

  feed(1000, T0_NS);
  ASSERT_TRUE(callback_->close().is_ok());

  ASSERT_EQ(emitted_.size(), 4U);
  for (size_t i = 0; i < emitted_.size(); ++i) {
    EXPECT_DOUBLE_EQ(
        emitted_[i].captureTime,
        static_cast<double>(inputFrameTime(T0_NS, static_cast<int64_t>(i) * 256)) / NS_PER_SECOND);
  }
}

TEST_F(AudioRecorderCallbackTest, FramesConsumedWithoutATimeContinueFromTheLastOne) {
  makeCallback(48000);
  prepare(48000);

  feed(300, T0_NS);
  AudioBuffer untimed(300, 1, 48000);
  ASSERT_TRUE(callback_->consume(untimed, 300).is_ok());
  ASSERT_TRUE(callback_->close().is_ok());

  ASSERT_EQ(emitted_.size(), 3U);
  EXPECT_DOUBLE_EQ(
      emitted_[2].captureTime, static_cast<double>(inputFrameTime(T0_NS, 512)) / NS_PER_SECOND);
  EXPECT_EQ(emitted_[2].captureTimeSource, CaptureTimeSource::Platform);
}

} // namespace

// NOLINTEND
