// Test that the passthrough encoder forwards frames regardless of the
// bandwidth estimate, and pin what arms the key frame wait.
//
// The OBS WHIP output is CBR and OBS ignores PLI/FIR, so a single frame dropped
// by rate control breaks the rest of the GOP and shows up as block noise until
// the next key frame. The encoder therefore must not use the target bitrate
// from SetRates to decide whether to forward a frame.
//
// The wait may only start on a hole proven by the upstream pipeline: a gap in
// `EncodedVideoFrameBuffer::source_sequence()` (frames dropped between
// RTCVideoSourceImpl and this encoder), an NTP jump over 500 ms, or a failed
// OnEncodedImage. Normal RTP timestamp jitter (e.g. 60 fps 16 ms -> 33 ms or a
// 1 ms clamp followed by a 16 ms frame) with contiguous source_sequence must
// never arm the wait. A `frame_types` KEY request (viewer PLI/FIR or
// setParameters) must not arm it either: the receiver may ignore the request,
// and every request would freeze delivery until the next natural key frame
// while proving nothing about this stream.

#include "passthrough_video_encoder.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "api/make_ref_counted.h"
#include "api/scoped_refptr.h"
#include "api/video/video_bitrate_allocation.h"
#include "api/video/video_frame.h"
#include "api/video/video_frame_buffer.h"
#include "api/video_codecs/video_encoder.h"
#include "base/refcountedobject.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "rtc_video_frame.h"
#include "rtc_video_frame_impl.h"

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
  if (condition) {
    std::printf("ok: %s\n", what);
  } else {
    std::printf("FAILED: %s\n", what);
    ++failures;
  }
}

class RecordingCallback : public webrtc::EncodedImageCallback {
 public:
  Result OnEncodedImage(
      const webrtc::EncodedImage& encoded_image,
      const webrtc::CodecSpecificInfo* codec_specific_info) override {
    (void)codec_specific_info;
    if (fail_next) {
      fail_next = false;
      return Result(Result::ERROR_SEND_FAILED);
    }
    ++encoded;
    last_size = encoded_image.size();
    return Result(Result::OK);
  }

  void OnFrameDropped(uint32_t /* rtp_timestamp */,
                      int /* spatial_id */,
                      bool /* is_end_of_temporal_unit */) override {
    ++dropped;
  }

  int encoded = 0;
  int dropped = 0;
  size_t last_size = 0;
  bool fail_next = false;
};

constexpr int64_t kBaseNtpMs = 1000000;

// Ref-counted sink that counts key frame requests. The wrapper API takes a
// ref-counted interface, not a std::function: the plugin and libwebrtc.so use
// different standard libraries (see scripts/check_patch_api.py).
class CountingKeyFrameSink : public libwebrtc::RTCKeyFrameRequestSink {
 public:
  explicit CountingKeyFrameSink(int* counter) : counter_(counter) {}

  void OnKeyFrameRequest() override { ++*counter_; }

 private:
  int* counter_;
};

webrtc::VideoFrame MakeFrameWith(int index,
                                 bool is_key_frame,
                                 int64_t ntp_time_ms,
                                 int* key_frame_requests = nullptr,
                                 uint64_t source_sequence = 0,
                                 uint32_t rtp_timestamp = 0,
                                 bool use_custom_rtp_ts = false) {
  webrtc::scoped_refptr<libwebrtc::EncodedVideoFrameBuffer> buffer =
      webrtc::make_ref_counted<libwebrtc::EncodedVideoFrameBuffer>(
          std::vector<uint8_t>(2000, static_cast<uint8_t>(index)),
          libwebrtc::RTCEncodedVideoCodec::kH264, 1920, 1080, is_key_frame);
  if (source_sequence > 0) {
    buffer->set_source_sequence(source_sequence);
  }
  if (key_frame_requests) {
    // The sink lives on the wrapper side, so it gets its reference count
    // from the wrapper's RefCountedObject, not from webrtc's make_ref_counted.
    buffer->SetKeyFrameRequestCallback(
        new libwebrtc::RefCountedObject<CountingKeyFrameSink>(
            key_frame_requests));
  }
  const uint32_t effective_rtp_ts =
      use_custom_rtp_ts ? rtp_timestamp
                        : static_cast<uint32_t>(index) * 3000;
  return webrtc::VideoFrame::Builder()
      .set_video_frame_buffer(buffer)
      .set_timestamp_us(static_cast<int64_t>(index) * 33333)
      .set_rtp_timestamp(effective_rtp_ts)
      .set_ntp_time_ms(ntp_time_ms)
      .build();
}

webrtc::VideoFrame MakeFrame(int index) {
  const bool is_key_frame = index % 30 == 0;
  return MakeFrameWith(index, is_key_frame,
                       kBaseNtpMs + static_cast<int64_t>(index) * 33,
                       /*key_frame_requests=*/nullptr,
                       /*source_sequence=*/static_cast<uint64_t>(index) + 1);
}

void EncodeFrames(libwebrtc::PassthroughVideoEncoder* encoder,
                  RecordingCallback* callback,
                  int start, int count) {
  for (int i = start; i < start + count; ++i) {
    const webrtc::VideoFrame frame = MakeFrame(i);
    const int32_t result = encoder->Encode(frame, nullptr);
    Check(result == WEBRTC_VIDEO_CODEC_OK, "Encode returns OK");
  }
}

}  // namespace

int main() {
  libwebrtc::PassthroughVideoEncoder encoder(nullptr,
                                             webrtc::kVideoCodecH264);
  RecordingCallback callback;
  Check(encoder.RegisterEncodeCompleteCallback(&callback) ==
            WEBRTC_VIDEO_CODEC_OK,
        "RegisterEncodeCompleteCallback returns OK");

  {
    webrtc::VideoEncoder::RateControlParameters rates;
    rates.framerate_fps = 30.0;
    // Default-constructed target_bitrate is all zero. That used to drop every
    // frame in EncodePassthrough().
    Check(rates.target_bitrate.get_sum_bps() == 0,
          "default target bitrate is zero");
    encoder.SetRates(rates);
    EncodeFrames(&encoder, &callback, /*start=*/0, /*count=*/40);
    Check(callback.encoded == 40, "zero target forwards every frame");
    Check(callback.dropped == 0, "zero target drops nothing");
    Check(callback.last_size == 2000, "forwarded frame keeps its payload");
  }

  {
    callback.encoded = 0;
    callback.dropped = 0;
    webrtc::VideoEncoder::RateControlParameters rates;
    rates.framerate_fps = 30.0;
    rates.target_bitrate.SetBitrate(/* spatial_index */ 0,
                                    /* temporal_index */ 0, 1000);
    encoder.SetRates(rates);
    // Every frame is far above the target. That used to arm
    // drop_until_key_frame_ after 30 frames and drop the deltas.
    EncodeFrames(&encoder, &callback, /*start=*/40, /*count=*/40);
    Check(callback.encoded == 40, "overshoot forwards every frame");
    Check(callback.dropped == 0, "overshoot drops nothing");
  }

  {
    // A `frame_types` KEY request without any input gap (viewer PLI/FIR or
    // setParameters) must not gate the stream: the delta keeps flowing and
    // no key frame request goes back to the WHIP receiver.
    callback.encoded = 0;
    callback.dropped = 0;
    const std::vector<webrtc::VideoFrameType> key_request = {
        webrtc::VideoFrameType::kVideoFrameKey};
    int key_frame_requests = 0;
    const webrtc::VideoFrame delta = MakeFrameWith(
        80, /*is_key_frame=*/false, kBaseNtpMs + 80 * 33, &key_frame_requests,
        /*source_sequence=*/81);
    Check(encoder.Encode(delta, &key_request) == WEBRTC_VIDEO_CODEC_OK,
          "key frame request on a delta returns OK");
    Check(callback.encoded == 1,
          "delta with a key frame request is still emitted");
    Check(key_frame_requests == 0,
          "a key frame request alone does not ask for a key frame");
    const webrtc::VideoFrame next = MakeFrameWith(
        81, /*is_key_frame=*/false, kBaseNtpMs + 81 * 33, &key_frame_requests,
        /*source_sequence=*/82);
    Check(encoder.Encode(next, &key_request) == WEBRTC_VIDEO_CODEC_OK,
          "repeated key frame request on a delta returns OK");
    Check(callback.encoded == 2,
          "repeated key frame request keeps deltas flowing");
    Check(key_frame_requests == 0,
          "repeated key frame request still asks for nothing");
  }

  {
    // Contiguous source_sequence with 60 fps 1-frame jitter (16 ms -> 33 ms)
    // and a +1 ms (90 ticks) clamp followed by a normal 1500-tick frame must
    // NOT trigger wait_for_keyframe_; every frame must be forwarded.
    libwebrtc::PassthroughVideoEncoder jitter_encoder(
        nullptr, webrtc::kVideoCodecH264);
    RecordingCallback jitter_callback;
    Check(jitter_encoder.RegisterEncodeCompleteCallback(&jitter_callback) ==
              WEBRTC_VIDEO_CODEC_OK,
          "jitter encoder registers callback");

    int key_frame_requests = 0;
    uint32_t rtp_ts = 90000;
    int64_t ntp_ms = kBaseNtpMs;
    uint64_t seq = 1;

    // Key frame + steady 60 fps (16 ms = 1440 ticks) + 1-frame jitter
    // (33 ms = 2970 ticks) + 1 ms clamp (90 ticks) + normal 1500 ticks.
    const uint32_t deltas[] = {0, 1440, 1530, 1440, 2970, 1440, 90, 1500, 1500};
    const int64_t ntp_deltas[] = {0, 16, 17, 16, 33, 16, 1, 17, 16};
    const int total = static_cast<int>(sizeof(deltas) / sizeof(deltas[0]));
    for (int i = 0; i < total; ++i) {
      rtp_ts += deltas[i];
      ntp_ms += ntp_deltas[i];
      const webrtc::VideoFrame frame = MakeFrameWith(
          i, /*is_key_frame=*/i == 0, ntp_ms, &key_frame_requests, seq++,
          rtp_ts, /*use_custom_rtp_ts=*/true);
      Check(jitter_encoder.Encode(frame, nullptr) == WEBRTC_VIDEO_CODEC_OK,
            "jitter frame returns OK");
    }
    Check(jitter_callback.encoded == total,
          "60 fps jitter and 1 ms clamp with contiguous sequence forward all "
          "frames");
    Check(key_frame_requests == 0,
          "60 fps jitter and 1 ms clamp request no key frame");
  }

  {
    // A gap in source_sequence (e.g. 10 -> 12) proves an upstream frame was
    // dropped: arm the wait, drop deltas until the next key frame, request a
    // key frame from the WHIP receiver exactly once, and resume on key frame.
    libwebrtc::PassthroughVideoEncoder seq_encoder(
        nullptr, webrtc::kVideoCodecH264);
    RecordingCallback seq_callback;
    Check(seq_encoder.RegisterEncodeCompleteCallback(&seq_callback) ==
              WEBRTC_VIDEO_CODEC_OK,
          "seq encoder registers callback");

    int key_frame_requests = 0;
    Check(seq_encoder.Encode(
              MakeFrameWith(0, /*is_key_frame=*/true, kBaseNtpMs,
                            &key_frame_requests, /*source_sequence=*/9),
              nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "initial key frame before seq gap returns OK");
    Check(seq_encoder.Encode(
              MakeFrameWith(1, /*is_key_frame=*/false, kBaseNtpMs + 33,
                            &key_frame_requests, /*source_sequence=*/10),
              nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta seq=10 before seq gap returns OK");
    Check(seq_callback.encoded == 2,
          "frames before source_sequence gap are emitted");

    // Sequence 11 never arrives; next frame is seq=12.
    Check(seq_encoder.Encode(
              MakeFrameWith(2, /*is_key_frame=*/false, kBaseNtpMs + 66,
                            &key_frame_requests, /*source_sequence=*/12),
              nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta seq=12 after seq gap returns OK");
    Check(seq_callback.encoded == 2,
          "delta after source_sequence gap is not emitted");
    Check(key_frame_requests == 1,
          "source_sequence gap requests a key frame from the WHIP receiver");

    Check(seq_encoder.Encode(
              MakeFrameWith(3, /*is_key_frame=*/false, kBaseNtpMs + 99,
                            &key_frame_requests, /*source_sequence=*/13),
              nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta seq=13 while waiting returns OK");
    Check(seq_callback.encoded == 2,
          "delta while waiting after seq gap is not emitted");
    Check(key_frame_requests == 1,
          "key frame request is not repeated while waiting");

    Check(seq_encoder.Encode(
              MakeFrameWith(4, /*is_key_frame=*/true, kBaseNtpMs + 132,
                            &key_frame_requests, /*source_sequence=*/14),
              nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "key frame seq=14 after seq gap returns OK");
    Check(seq_callback.encoded == 3,
          "key frame after source_sequence gap is emitted");

    Check(seq_encoder.Encode(
              MakeFrameWith(5, /*is_key_frame=*/false, kBaseNtpMs + 165,
                            &key_frame_requests, /*source_sequence=*/15),
              nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta seq=15 after unlocking key frame returns OK");
    Check(seq_callback.encoded == 4,
          "the wait ends when a key frame arrives");
  }

  {
    callback.encoded = 0;
    callback.dropped = 0;
    const webrtc::VideoFrame before_gap =
        MakeFrameWith(82, /*is_key_frame=*/false, kBaseNtpMs + 82 * 33,
                      nullptr, /*source_sequence=*/83);
    Check(encoder.Encode(before_gap, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta after a key frame returns OK");
    Check(callback.encoded == 1, "delta after a key frame is emitted");
    const int64_t last_ntp = kBaseNtpMs + 82 * 33;
    const webrtc::VideoFrame after_gap =
        MakeFrameWith(83, /*is_key_frame=*/false, last_ntp + 600,
                      nullptr, /*source_sequence=*/84);
    Check(encoder.Encode(after_gap, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta after a >500 ms NTP gap returns OK");
    Check(callback.encoded == 1,
          "delta after a >500 ms NTP gap is not emitted");
    const webrtc::VideoFrame next_delta =
        MakeFrameWith(84, /*is_key_frame=*/false, last_ntp + 633,
                      nullptr, /*source_sequence=*/85);
    Check(encoder.Encode(next_delta, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta while waiting returns OK");
    Check(callback.encoded == 1, "delta while waiting is not emitted");
    const webrtc::VideoFrame key =
        MakeFrameWith(85, /*is_key_frame=*/true, last_ntp + 666,
                      nullptr, /*source_sequence=*/86);
    Check(encoder.Encode(key, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "key frame after the gap returns OK");
    Check(callback.encoded == 2, "key frame after the gap is emitted");
  }

  {
    callback.encoded = 0;
    callback.dropped = 0;
    callback.fail_next = true;
    const int64_t error_ntp = kBaseNtpMs + 3700;
    int key_frame_requests = 0;
    const webrtc::VideoFrame key = MakeFrameWith(
        86, /*is_key_frame=*/true, error_ntp, &key_frame_requests,
        /*source_sequence=*/87);
    Check(encoder.Encode(key, nullptr) == WEBRTC_VIDEO_CODEC_ERROR,
          "OnEncodedImage error is returned");
    Check(callback.encoded == 0, "failed frame is not counted");
    Check(key_frame_requests == 1,
          "OnEncodedImage error requests a key frame");
    const webrtc::VideoFrame delta =
        MakeFrameWith(87, /*is_key_frame=*/false, error_ntp + 33,
                      nullptr, /*source_sequence=*/88);
    Check(encoder.Encode(delta, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta after OnEncodedImage error returns OK");
    Check(callback.encoded == 0,
          "delta after OnEncodedImage error is not emitted");
    const webrtc::VideoFrame next_key =
        MakeFrameWith(88, /*is_key_frame=*/true, error_ntp + 66,
                      nullptr, /*source_sequence=*/89);
    Check(encoder.Encode(next_key, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "key frame after OnEncodedImage error returns OK");
    Check(callback.encoded == 1,
          "key frame after OnEncodedImage error is emitted");
  }

  {
    // A new encoder starts waiting for a key frame; the first delta with a
    // key frame request must still reach the sender's callback.
    libwebrtc::PassthroughVideoEncoder fresh_encoder(
        nullptr, webrtc::kVideoCodecH264);
    RecordingCallback fresh_callback;
    Check(fresh_encoder.RegisterEncodeCompleteCallback(&fresh_callback) ==
              WEBRTC_VIDEO_CODEC_OK,
          "fresh encoder registers callback");
    const std::vector<webrtc::VideoFrameType> key_request = {
        webrtc::VideoFrameType::kVideoFrameKey};
    int key_frame_requests = 0;
    const webrtc::VideoFrame delta = MakeFrameWith(
        0, /*is_key_frame=*/false, kBaseNtpMs, &key_frame_requests);
    Check(fresh_encoder.Encode(delta, &key_request) == WEBRTC_VIDEO_CODEC_OK,
          "initial delta with key frame request returns OK");
    Check(fresh_callback.encoded == 0,
          "initial delta is not emitted while waiting for a key frame");
    Check(key_frame_requests == 1,
          "initial wait requests a key frame from the sender");
    const webrtc::VideoFrame key =
        MakeFrameWith(1, /*is_key_frame=*/true, kBaseNtpMs + 33);
    Check(fresh_encoder.Encode(key, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "initial key frame returns OK");
    Check(fresh_callback.encoded == 1, "initial key frame is emitted");
  }

  return failures == 0 ? 0 : 1;
}
