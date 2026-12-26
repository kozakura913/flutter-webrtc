// Tests for relay_policy::ShouldWaitForKeyFrame(), the frame-forwarding
// decision of the encoded relay. The bitstream rationale that makes a stream
// switch need a key frame is documented in encoded_relay_policy.h.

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
  EXPECT_TRUE(ShouldWaitForKeyFrame(
      /*dropping=*/true, /*is_key_frame=*/false, /*width=*/0, /*height=*/0,
      kWidth, kHeight));
}

TEST(ShouldWaitForKeyFrame, deltaFrameWithoutResolutionIsRelayedOutsideAWait) {
  // No known mismatch: relayed with the last size; an H.264 delta has none.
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

TEST(PacedFrameIntervalTicks, zeroIntervalReturnsZero) {
  EXPECT_EQ(PacedFrameIntervalTicks(0, 0), 0u);
  EXPECT_EQ(PacedFrameIntervalTicks(0, 2), 0u);
  EXPECT_EQ(PacedFrameIntervalTicks(0, 5), 0u);
  EXPECT_EQ(PacedFrameIntervalTicks(0, 20), 0u);
}

TEST(PacedFrameIntervalTicks, shallowQueueLeavesIntervalUnchanged) {
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 0), 1500u);
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 1), 1500u);
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 2), 1500u);
  EXPECT_EQ(PacedFrameIntervalTicks(90, 2), 90u);
}

TEST(PacedFrameIntervalTicks, scalesDownByQueueDepthTier) {
  // Tier 3..6: 85%.
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 3), 1275u);
  EXPECT_EQ(PacedFrameIntervalTicks(3000, 6), 2550u);

  // Tier 7..15: 70%.
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 7), 1050u);
  EXPECT_EQ(PacedFrameIntervalTicks(3000, 15), 2100u);

  // Tier >15: 50%.
  EXPECT_EQ(PacedFrameIntervalTicks(1500, 16), 750u);
  EXPECT_EQ(PacedFrameIntervalTicks(3000, 30), 1500u);
}

TEST(PacedFrameIntervalTicks, clampsScaledIntervalToOneMillisecond) {
  EXPECT_EQ(PacedFrameIntervalTicks(90, 3), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(90, 10), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(90, 20), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(100, 3), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(120, 10), 90u);
  EXPECT_EQ(PacedFrameIntervalTicks(150, 20), 90u);
}

// Helper to build a single AV1 OBU with obu_has_size_field = 1.
std::vector<uint8_t> MakeAv1Obu(int obu_type,
                                const std::vector<uint8_t>& payload,
                                bool has_size = true) {
  std::vector<uint8_t> out;
  const uint8_t header =
      static_cast<uint8_t>(((obu_type & 0x0F) << 3) | (has_size ? 0x02 : 0x00));
  out.push_back(header);
  if (has_size) {
    WriteLeb128(payload.size(), &out);
  }
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

// Minimal reduced_still_picture_header AV1 sequence header encoding (w, h).
// Bits:
//   seq_profile (3) = 0
//   still_picture (1) = 1
//   reduced_still_picture_header (1) = 1
//   frame_width_bits_minus_1 (4) = 15 (16 bits)
//   frame_height_bits_minus_1 (4) = 15 (16 bits)
//   max_frame_width_minus_1 (16) = w - 1
//   max_frame_height_minus_1 (16) = h - 1
std::vector<uint8_t> MakeReducedSeqHeaderPayload(int width, int height) {
  std::vector<bool> bits;
  auto push_bits = [&bits](uint32_t value, int count) {
    for (int i = count - 1; i >= 0; --i) {
      bits.push_back(((value >> i) & 1u) != 0);
    }
  };
  push_bits(0, 3);   // seq_profile
  push_bits(1, 1);   // still_picture
  push_bits(1, 1);   // reduced_still_picture_header
  push_bits(15, 4);  // frame_width_bits_minus_1
  push_bits(15, 4);  // frame_height_bits_minus_1
  push_bits(static_cast<uint32_t>(width - 1), 16);
  push_bits(static_cast<uint32_t>(height - 1), 16);

  std::vector<uint8_t> bytes((bits.size() + 7) / 8, 0);
  for (size_t i = 0; i < bits.size(); ++i) {
    if (bits[i]) {
      bytes[i >> 3] |= static_cast<uint8_t>(1u << (7 - (i & 7)));
    }
  }
  return bytes;
}

// First byte of an uncompressed frame header:
//   show_existing_frame (1 bit) | frame_type (2 bits) | rest (5 bits)
std::vector<uint8_t> MakeFrameObuPayload(bool show_existing_frame,
                                         uint32_t frame_type) {
  uint8_t first = 0;
  if (show_existing_frame) {
    first |= 0x80;
  } else {
    first |= static_cast<uint8_t>((frame_type & 0x03) << 5);
  }
  return {first, 0xAA, 0xBB};
}

std::vector<uint8_t> Concat(const std::vector<std::vector<uint8_t>>& parts) {
  std::vector<uint8_t> out;
  for (const auto& p : parts) {
    out.insert(out.end(), p.begin(), p.end());
  }
  return out;
}

TEST(Av1Filter, parsesKeyFrameAndStripsNonRtpObus) {
  const auto td = MakeAv1Obu(kAv1ObuTemporalDelimiter, {});
  const auto seq =
      MakeAv1Obu(kAv1ObuSequenceHeader, MakeReducedSeqHeaderPayload(1920, 1080));
  const auto frame = MakeAv1Obu(kAv1ObuFrame, MakeFrameObuPayload(false, 0));
  const auto tile_list = MakeAv1Obu(kAv1ObuTileList, {1, 2});
  const auto pad = MakeAv1Obu(kAv1ObuPadding, {0, 0, 0, 0});
  const auto input = Concat({td, seq, frame, tile_list, pad});

  std::vector<uint8_t> filtered;
  Av1ObuFilterResult result;
  ASSERT_TRUE(FilterAndInspectAv1TemporalUnit(input.data(), input.size(),
                                              &filtered, &result));
  EXPECT_TRUE(result.parse_ok);
  EXPECT_TRUE(result.key_frame);
  EXPECT_TRUE(result.has_frame_obu);
  EXPECT_TRUE(result.has_sequence_header);
  EXPECT_FALSE(result.has_show_existing_frame);
  EXPECT_EQ(result.width, 1920);
  EXPECT_EQ(result.height, 1080);
  EXPECT_EQ(result.total_obus, 5);
  EXPECT_EQ(result.kept_obus, 2);
  EXPECT_EQ(result.skipped_non_rtp_obus, 3);
  EXPECT_EQ(result.obu_types_mask,
            static_cast<uint16_t>((1u << kAv1ObuTemporalDelimiter) |
                                  (1u << kAv1ObuSequenceHeader) |
                                  (1u << kAv1ObuFrame) |
                                  (1u << kAv1ObuTileList) |
                                  (1u << kAv1ObuPadding)));
  EXPECT_EQ(filtered, Concat({seq, frame}));
}

TEST(Av1Filter, reordersSequenceHeaderBeforeMetadata) {
  const auto meta = MakeAv1Obu(kAv1ObuMetadata, {0x01, 0x02, 0x03});
  const auto seq =
      MakeAv1Obu(kAv1ObuSequenceHeader, MakeReducedSeqHeaderPayload(1280, 720));
  const auto frame = MakeAv1Obu(kAv1ObuFrame, MakeFrameObuPayload(false, 0));
  const auto input = Concat({meta, seq, frame});

  std::vector<uint8_t> filtered;
  Av1ObuFilterResult result;
  ASSERT_TRUE(FilterAndInspectAv1TemporalUnit(input.data(), input.size(),
                                              &filtered, &result));
  EXPECT_TRUE(result.parse_ok);
  EXPECT_TRUE(result.key_frame);
  EXPECT_TRUE(result.has_sequence_header);
  EXPECT_EQ(result.width, 1280);
  EXPECT_EQ(result.height, 720);
  EXPECT_EQ(filtered, Concat({seq, meta, frame}));
}

TEST(Av1Filter, rejectsPaddingOnlyUnitAsNonFrame) {
  const auto td = MakeAv1Obu(kAv1ObuTemporalDelimiter, {});
  const auto pad = MakeAv1Obu(kAv1ObuPadding, {0x00, 0x00});
  const auto input = Concat({td, pad});

  std::vector<uint8_t> filtered;
  Av1ObuFilterResult result;
  ASSERT_TRUE(FilterAndInspectAv1TemporalUnit(input.data(), input.size(),
                                              &filtered, &result));
  EXPECT_TRUE(result.parse_ok);
  EXPECT_FALSE(result.has_frame_obu);
  EXPECT_EQ(result.kept_obus, 0);
  EXPECT_EQ(result.skipped_non_rtp_obus, 2);
  EXPECT_TRUE(filtered.empty());
}

TEST(Av1Filter, handlesShowExistingFrameAndTrailingPadding) {
  const auto show = MakeAv1Obu(kAv1ObuFrameHeader, MakeFrameObuPayload(true, 0));
  const auto pad = MakeAv1Obu(kAv1ObuPadding, {0x00});
  const auto input = Concat({show, pad});

  std::vector<uint8_t> filtered;
  Av1ObuFilterResult result;
  ASSERT_TRUE(FilterAndInspectAv1TemporalUnit(input.data(), input.size(),
                                              &filtered, &result));
  EXPECT_TRUE(result.parse_ok);
  EXPECT_TRUE(result.has_frame_obu);
  EXPECT_TRUE(result.has_show_existing_frame);
  EXPECT_FALSE(result.key_frame);
  EXPECT_EQ(result.skipped_non_rtp_obus, 1);
  EXPECT_EQ(filtered, show);
}

TEST(Av1Filter, failsOnMalformedObu) {
  // Forbidden bit set (0x80).
  const std::vector<uint8_t> bad_forbidden = {0x82, 0x00};
  std::vector<uint8_t> filtered;
  Av1ObuFilterResult result;
  EXPECT_FALSE(FilterAndInspectAv1TemporalUnit(
      bad_forbidden.data(), bad_forbidden.size(), &filtered, &result));
  EXPECT_FALSE(result.parse_ok);

  // Truncated payload (declares size 10, only 2 bytes follow).
  const std::vector<uint8_t> truncated = {0x32, 0x0A, 0x01, 0x02};
  EXPECT_FALSE(FilterAndInspectAv1TemporalUnit(
      truncated.data(), truncated.size(), &filtered, &result));
  EXPECT_FALSE(result.parse_ok);
}

TEST(Av1Assembler, reassemblesSplitObusWithSameTimestamp) {
  const auto td = MakeAv1Obu(kAv1ObuTemporalDelimiter, {});
  const auto seq =
      MakeAv1Obu(kAv1ObuSequenceHeader, MakeReducedSeqHeaderPayload(1920, 1080));
  const auto key = MakeAv1Obu(kAv1ObuFrame, MakeFrameObuPayload(false, 0));
  const auto pad = MakeAv1Obu(kAv1ObuPadding, {0, 0, 0});
  const auto delta = MakeAv1Obu(kAv1ObuFrame, MakeFrameObuPayload(false, 1));

  Av1TemporalUnitAssembler assembler;
  Av1TemporalUnit completed;
  bool overflow = false;

  // Fragmented key frame TU at rtp_ts = 9000.
  EXPECT_FALSE(assembler.Push(td.data(), td.size(), false, 0, 0, 9000,
                              &completed, &overflow));
  EXPECT_FALSE(overflow);
  EXPECT_FALSE(assembler.Push(seq.data(), seq.size(), false, 1920, 1080, 9000,
                              &completed, &overflow));
  EXPECT_FALSE(assembler.Push(key.data(), key.size(), true, 0, 0, 9000,
                              &completed, &overflow));
  EXPECT_FALSE(assembler.Push(pad.data(), pad.size(), false, 0, 0, 9000,
                              &completed, &overflow));

  // Next frame at rtp_ts = 10500 flushes the assembled key frame TU.
  ASSERT_TRUE(assembler.Push(delta.data(), delta.size(), false, 0, 0, 10500,
                             &completed, &overflow));
  EXPECT_FALSE(overflow);
  EXPECT_EQ(completed.rtp_timestamp, 9000u);
  EXPECT_EQ(completed.fragment_count, 4u);
  EXPECT_TRUE(completed.is_key_frame);
  EXPECT_EQ(completed.width, 1920);
  EXPECT_EQ(completed.height, 1080);

  std::vector<uint8_t> filtered;
  Av1ObuFilterResult filter_result;
  ASSERT_TRUE(FilterAndInspectAv1TemporalUnit(
      completed.data.data(), completed.data.size(), &filtered, &filter_result));
  EXPECT_TRUE(filter_result.key_frame);
  EXPECT_TRUE(filter_result.has_frame_obu);
  EXPECT_EQ(filter_result.skipped_non_rtp_obus, 2);
  EXPECT_EQ(filtered, Concat({seq, key}));
}

TEST(Av1Assembler, resetsOnFragmentCountOverflow) {
  Av1TemporalUnitAssembler assembler;
  Av1TemporalUnit completed;
  bool overflow = false;
  const std::vector<uint8_t> frag = {0x32, 0x01, 0x20};

  for (size_t i = 0; i < kMaxAv1FragmentsPerTu; ++i) {
    EXPECT_FALSE(assembler.Push(frag.data(), frag.size(), false, 0, 0, 1000,
                                &completed, &overflow));
    EXPECT_FALSE(overflow);
  }
  // Pushing one more fragment with the same timestamp overflows and resets.
  EXPECT_FALSE(assembler.Push(frag.data(), frag.size(), false, 0, 0, 1000,
                              &completed, &overflow));
  EXPECT_TRUE(overflow);
  EXPECT_TRUE(assembler.last_overflow());
  EXPECT_FALSE(assembler.has_pending());

  // Further trailing fragments with the same overflowed timestamp are also
  // discarded rather than starting a truncated TU.
  EXPECT_FALSE(assembler.Push(frag.data(), frag.size(), false, 0, 0, 1000,
                              &completed, &overflow));
  EXPECT_TRUE(overflow);
  EXPECT_FALSE(assembler.has_pending());

  // Subsequent timestamp does not emit the discarded TU.
  EXPECT_FALSE(assembler.Push(frag.data(), frag.size(), false, 0, 0, 2000,
                              &completed, &overflow));
  EXPECT_FALSE(overflow);
  EXPECT_TRUE(assembler.has_pending());
}

TEST(Av1Assembler, normalizesUnsizedObuFragmentsBeforeConcatenation) {
  const auto seq_unsized = MakeAv1Obu(
      kAv1ObuSequenceHeader, MakeReducedSeqHeaderPayload(1920, 1080),
      /*has_size=*/false);
  const auto frame_unsized = MakeAv1Obu(
      kAv1ObuFrame, MakeFrameObuPayload(false, 0), /*has_size=*/false);
  const auto delta = MakeAv1Obu(kAv1ObuFrame, MakeFrameObuPayload(false, 1));

  Av1TemporalUnitAssembler assembler;
  Av1TemporalUnit completed;
  bool overflow = false;

  EXPECT_FALSE(assembler.Push(seq_unsized.data(), seq_unsized.size(), false,
                              1920, 1080, 9000, &completed, &overflow));
  EXPECT_FALSE(overflow);
  EXPECT_FALSE(assembler.Push(frame_unsized.data(), frame_unsized.size(), true,
                              0, 0, 9000, &completed, &overflow));
  EXPECT_FALSE(overflow);
  ASSERT_TRUE(assembler.Push(delta.data(), delta.size(), false, 0, 0, 10500,
                             &completed, &overflow));
  EXPECT_FALSE(overflow);

  std::vector<uint8_t> filtered;
  Av1ObuFilterResult filter_result;
  ASSERT_TRUE(FilterAndInspectAv1TemporalUnit(
      completed.data.data(), completed.data.size(), &filtered, &filter_result));
  EXPECT_TRUE(filter_result.parse_ok);
  EXPECT_TRUE(filter_result.has_sequence_header);
  EXPECT_TRUE(filter_result.has_frame_obu);
  EXPECT_TRUE(filter_result.key_frame);
  EXPECT_EQ(filter_result.width, 1920);
  EXPECT_EQ(filter_result.height, 1080);
  EXPECT_EQ(filter_result.total_obus, 2);
}

TEST(Av1Assembler, resetsOnByteSizeOverflowAndExplicitReset) {
  Av1TemporalUnitAssembler assembler;
  Av1TemporalUnit completed;
  bool overflow = false;
  const std::vector<uint8_t> big(kMaxAv1TemporalUnitBytes / 2 + 1, 0x11);

  EXPECT_FALSE(assembler.Push(big.data(), big.size(), false, 0, 0, 5000,
                              &completed, &overflow));
  EXPECT_FALSE(overflow);
  EXPECT_FALSE(assembler.Push(big.data(), big.size(), false, 0, 0, 5000,
                              &completed, &overflow));
  EXPECT_TRUE(overflow);
  EXPECT_FALSE(assembler.has_pending());

  const std::vector<uint8_t> small = {0x32, 0x01, 0x20};
  EXPECT_FALSE(assembler.Push(small.data(), small.size(), false, 0, 0, 6000,
                              &completed, &overflow));
  EXPECT_TRUE(assembler.has_pending());
  assembler.Reset();
  EXPECT_FALSE(assembler.has_pending());
  EXPECT_FALSE(assembler.Push(small.data(), small.size(), false, 0, 0, 7000,
                              &completed, &overflow));
}

}  // namespace
}  // namespace relay_policy
}  // namespace flutter_webrtc_plugin
