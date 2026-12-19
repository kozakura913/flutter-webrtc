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

}  // namespace
}  // namespace relay_policy
}  // namespace flutter_webrtc_plugin
