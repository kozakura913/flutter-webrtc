// Tests for relay_policy::ShouldWaitForKeyFrame(), the frame-forwarding
// decision of the encoded relay.
//
// The relay rewrites only the frame metadata, so a mid-stream switch of the
// sender's stream parameters needs a key frame before frames can be forwarded
// again: for H.264 the parameter sets travel with the key frame, and for AV1 a
// frame whose OBU header cannot be parsed carries no sequence header either.
// Forwarding delta frames through that switch is what makes the drop counter
// climb forever, so the decision is kept free of libwebrtc types and tested
// here.

#include "common/cpp/include/encoded_relay_policy.h"

#include <gtest/gtest.h>

namespace flutter_webrtc_plugin {
namespace relay_policy {
namespace {

constexpr int kWidth = 1920;
constexpr int kHeight = 1080;

TEST(ShouldWaitForKeyFrame, firstFrameDoesNotWait) {
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/false, /*width=*/0, /*height=*/0,
      kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, sameResolutionDoesNotWait) {
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/false, /*width=*/kWidth,
      /*height=*/kHeight, kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, resolutionChangeStartsDroppingWithThatFrame) {
  // The sender changed its output resolution: the frame that was just seen is
  // already from the new stream, so dropping starts with it.
  EXPECT_TRUE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/false, /*width=*/1280,
      /*height=*/720, kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, deltaFrameWithoutResolutionContinuesTheWait) {
  // Delta frames carry no resolution of their own, so they keep waiting once
  // the wait has started.
  EXPECT_TRUE(ShouldWaitForKeyFrame(
      /*dropping=*/true, /*is_key_frame=*/false, /*width=*/0, /*height=*/0,
      kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, deltaFrameWithoutResolutionIsRelayedOutsideAWait) {
  // Without a known mismatch the frame is relayed with the resolution of the
  // last frame that was relayed: an H.264 delta frame never reports one.
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/false, /*width=*/0, /*height=*/0,
      kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, keyFrameAlwaysEndsTheWait) {
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/true, /*is_key_frame=*/true, /*width=*/0, /*height=*/0,
      kWidth, kHeight));
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/true, /*is_key_frame=*/true, /*width=*/1280, /*height=*/720,
      kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, firstFrameWithNoKnownResolutionIsRelayed) {
  // The very first frame may arrive without a readable resolution; it still has
  // to reach the peer, otherwise nothing is relayed at all.
  EXPECT_FALSE(ShouldWaitForKeyFrame(
      /*dropping=*/false, /*is_key_frame=*/true, /*width=*/0, /*height=*/0,
      /*known_width=*/0, /*known_height=*/0));
}

TEST(FrameIntervalTicks, zeroDeltaIsOneMillisecond) {
  EXPECT_EQ(FrameIntervalTicks(12345, 12345), 90u);
  EXPECT_EQ(RtpTicksToMicros(90), 1000);
}

TEST(FrameIntervalTicks, smallDeltasAreClampedToOneMillisecond) {
  EXPECT_EQ(FrameIntervalTicks(0, 1), 90u);
  EXPECT_EQ(FrameIntervalTicks(0, 44), 90u);
}

TEST(FrameIntervalTicks, keepsSixtyFpsDelta) {
  EXPECT_EQ(FrameIntervalTicks(0, 1500), 1500u);
  EXPECT_EQ(RtpTicksToMicros(1500), 16667);
}

TEST(FrameIntervalTicks, largeDeltasAreClampedToOneSecond) {
  EXPECT_EQ(FrameIntervalTicks(0, 900000), 90000u);
  EXPECT_EQ(RtpTicksToMicros(90000), 1000000);
}

TEST(FrameIntervalTicks, wrapsAroundAtThirtyTwoBits) {
  constexpr uint32_t kPrevious = 0xFFFFFF00u;
  constexpr uint32_t kNext = kPrevious + 3000u;
  EXPECT_EQ(FrameIntervalTicks(kPrevious, kNext), 3000u);
  EXPECT_EQ(RtpTicksToMicros(3000), 33333);
}

TEST(FrameIntervalTicks, backwardDeltaRebases) {
  EXPECT_EQ(FrameIntervalTicks(3000, 1500), 0u);
  EXPECT_EQ(FrameIntervalTicks(0, 0xFFFFFFFFu), 0u);
}

TEST(RtpPacing, sustainedSixtyFpsMatchesInputTimeline) {
  uint32_t rtp = 0;
  uint64_t total_ticks = 0;
  constexpr int kFrameIntervals = 600;
  for (int i = 0; i < kFrameIntervals; ++i) {
    const uint32_t next = rtp + 1500;
    total_ticks += FrameIntervalTicks(rtp, next);
    rtp = next;
  }
  // 600 intervals at 60 fps span exactly 10 seconds, with no per-frame
  // rounding drift.
  EXPECT_EQ(total_ticks, 900000u);
  EXPECT_EQ(RtpTicksToMicros(total_ticks), 10000000);
}

}  // namespace
}  // namespace relay_policy
}  // namespace flutter_webrtc_plugin
