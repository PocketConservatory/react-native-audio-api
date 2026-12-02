#include <audioapi/core/inputs/CaptureTime.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <optional>

using namespace audioapi;

// NOLINTBEGIN

namespace {

constexpr int64_t SECOND_NS = 1'000'000'000;
constexpr CaptureTime FALLBACK{.timeNs = 7, .source = CaptureTimeSource::Fallback};
constexpr CaptureAnchor ANCHOR_48K{
    .framePosition = 96'000,
    .timeNs = 10 * SECOND_NS,
    .sampleRate = 48'000,
    .epoch = 3,
};

CaptureStamp positionStamp(int64_t framePosition, uint32_t epoch = ANCHOR_48K.epoch) {
  return {.time = FALLBACK, .framePosition = framePosition, .epoch = epoch};
}

CaptureTime platformTime(int64_t timeNs) {
  return {.timeNs = timeNs, .source = CaptureTimeSource::Platform};
}

} // namespace

TEST(CaptureTimeTest, APositionMapsThroughTheAnchorOfItsEpoch) {
  EXPECT_EQ(resolve(positionStamp(96'000 + 24'000), ANCHOR_48K), platformTime(10'500'000'000));
  EXPECT_EQ(resolve(positionStamp(96'000), ANCHOR_48K), platformTime(10 * SECOND_NS));
}

TEST(CaptureTimeTest, APositionBeforeTheAnchorMapsToAnEarlierTime) {
  EXPECT_EQ(resolve(positionStamp(96'000 - 72'000), ANCHOR_48K), platformTime(8'500'000'000));
  // One frame back: truncation toward zero keeps it just under the anchor time.
  EXPECT_EQ(resolve(positionStamp(96'000 - 1), ANCHOR_48K), platformTime(10 * SECOND_NS - 20'833));
}

TEST(CaptureTimeTest, AnAnchorOfAnotherEpochIsNotUsed) {
  EXPECT_EQ(resolve(positionStamp(120'000, ANCHOR_48K.epoch + 1), ANCHOR_48K), FALLBACK);
}

TEST(CaptureTimeTest, WithoutAnAnchorTheStampKeepsItsOwnTime) {
  EXPECT_EQ(resolve(positionStamp(120'000), std::nullopt), FALLBACK);
}

TEST(CaptureTimeTest, AStampWithoutAPositionIsAlreadyFinal) {
  const CaptureStamp stamp{.time = platformTime(42)};
  EXPECT_EQ(resolve(stamp, ANCHOR_48K), platformTime(42));
}

TEST(CaptureTimeTest, ThirtyDaysOfUptimeAndPositionsPast32BitsStayExact) {
  constexpr int64_t thirtyDaysNs = 30LL * 24 * 3600 * SECOND_NS;  // ~2.6e15
  constexpr int64_t thirtyDaysFrames = 30LL * 24 * 3600 * 48'000; // ~1.2e11, past 2^32
  const CaptureAnchor anchor{
      .framePosition = thirtyDaysFrames, .timeNs = thirtyDaysNs, .sampleRate = 48'000, .epoch = 1};

  EXPECT_EQ(
      resolve(positionStamp(thirtyDaysFrames + 48'000 * 5 + 12, 1), anchor),
      platformTime(thirtyDaysNs + 5 * SECOND_NS + 250'000));
  EXPECT_EQ(resolve(positionStamp(0, 1), anchor), platformTime(0));
}

TEST(CaptureTimeTest, A44100RateMapsWithoutDrift) {
  const CaptureAnchor anchor{.framePosition = 0, .timeNs = 0, .sampleRate = 44'100, .epoch = 1};

  // An hour of frames lands on the exact second.
  EXPECT_EQ(resolve(positionStamp(44'100LL * 3600, 1), anchor), platformTime(3600 * SECOND_NS));
  // 441 frames are exactly 10 ms.
  EXPECT_EQ(resolve(positionStamp(441, 1), anchor), platformTime(10'000'000));
}

// NOLINTEND
