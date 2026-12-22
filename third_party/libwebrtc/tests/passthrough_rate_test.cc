// Test that the passthrough encoder forwards frames regardless of the
// bandwidth estimate.
//
// The OBS WHIP output is CBR and OBS ignores PLI/FIR, so a single frame dropped
// by rate control breaks the rest of the GOP and shows up as block noise until
// the next key frame. The encoder therefore must not use the target bitrate
// from SetRates to decide whether to forward a frame.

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
// ref-counted interface, not a std::function, because the shipped plugin is
// compiled against libwebrtc.so with the system standard library and a
// std::function would be read with the wrong layout.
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
                                 int* key_frame_requests = nullptr) {
  webrtc::scoped_refptr<libwebrtc::EncodedVideoFrameBuffer> buffer =
      webrtc::make_ref_counted<libwebrtc::EncodedVideoFrameBuffer>(
          std::vector<uint8_t>(2000, static_cast<uint8_t>(index)),
          libwebrtc::RTCEncodedVideoCodec::kH264, 1920, 1080, is_key_frame);
  if (key_frame_requests) {
    // The sink lives on the wrapper side, so it gets its reference count
    // from the wrapper's RefCountedObject, not from webrtc's make_ref_counted.
    buffer->SetKeyFrameRequestCallback(
        new libwebrtc::RefCountedObject<CountingKeyFrameSink>(
            key_frame_requests));
  }
  return webrtc::VideoFrame::Builder()
      .set_video_frame_buffer(buffer)
      .set_timestamp_us(static_cast<int64_t>(index) * 33333)
      .set_rtp_timestamp(static_cast<uint32_t>(index) * 3000)
      .set_ntp_time_ms(ntp_time_ms)
      .build();
}

webrtc::VideoFrame MakeFrame(int index) {
  const bool is_key_frame = index % 30 == 0;
  return MakeFrameWith(index, is_key_frame,
                       kBaseNtpMs + static_cast<int64_t>(index) * 33);
}

void EncodeFrames(libwebrtc::PassthroughVideoEncoder* encoder,
                  RecordingCallback* callback,
                  int count) {
  for (int i = 0; i < count; ++i) {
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
    EncodeFrames(&encoder, &callback, 40);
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
    EncodeFrames(&encoder, &callback, 40);
    Check(callback.encoded == 40, "overshoot forwards every frame");
    Check(callback.dropped == 0, "overshoot drops nothing");
  }

  {
    callback.encoded = 0;
    callback.dropped = 0;
    const std::vector<webrtc::VideoFrameType> key_request = {
        webrtc::VideoFrameType::kVideoFrameKey};
    int key_frame_requests = 0;
    const webrtc::VideoFrame delta = MakeFrameWith(
        41, /*is_key_frame=*/false, kBaseNtpMs + 41 * 33, &key_frame_requests);
    Check(encoder.Encode(delta, &key_request) == WEBRTC_VIDEO_CODEC_OK,
          "key frame request on a delta returns OK");
    Check(callback.encoded == 0,
          "delta frame after a key frame request is not emitted");
    Check(key_frame_requests == 1,
          "key frame request reaches the frame callback");
    Check(encoder.Encode(delta, &key_request) == WEBRTC_VIDEO_CODEC_OK,
          "repeated key frame request on a delta returns OK");
    Check(key_frame_requests == 1,
          "key frame request is not repeated while waiting");
    const webrtc::VideoFrame key =
        MakeFrameWith(42, /*is_key_frame=*/true, kBaseNtpMs + 42 * 33);
    Check(encoder.Encode(key, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "key frame after the request returns OK");
    Check(callback.encoded == 1, "key frame after the request is emitted");
  }

  {
    callback.encoded = 0;
    callback.dropped = 0;
    const webrtc::VideoFrame before_gap =
        MakeFrameWith(43, /*is_key_frame=*/false, kBaseNtpMs + 43 * 33);
    Check(encoder.Encode(before_gap, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta after a key frame returns OK");
    Check(callback.encoded == 1, "delta after a key frame is emitted");
    const int64_t last_ntp = kBaseNtpMs + 43 * 33;
    const webrtc::VideoFrame after_gap =
        MakeFrameWith(44, /*is_key_frame=*/false, last_ntp + 600);
    Check(encoder.Encode(after_gap, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta after a >500 ms NTP gap returns OK");
    Check(callback.encoded == 1,
          "delta after a >500 ms NTP gap is not emitted");
    const webrtc::VideoFrame next_delta =
        MakeFrameWith(45, /*is_key_frame=*/false, last_ntp + 633);
    Check(encoder.Encode(next_delta, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta while waiting returns OK");
    Check(callback.encoded == 1, "delta while waiting is not emitted");
    const webrtc::VideoFrame key =
        MakeFrameWith(46, /*is_key_frame=*/true, last_ntp + 666);
    Check(encoder.Encode(key, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "key frame after the gap returns OK");
    Check(callback.encoded == 2, "key frame after the gap is emitted");
  }

  {
    callback.encoded = 0;
    callback.dropped = 0;
    callback.fail_next = true;
    const int64_t error_ntp = kBaseNtpMs + 2100;
    int key_frame_requests = 0;
    const webrtc::VideoFrame key = MakeFrameWith(
        47, /*is_key_frame=*/true, error_ntp, &key_frame_requests);
    Check(encoder.Encode(key, nullptr) == WEBRTC_VIDEO_CODEC_ERROR,
          "OnEncodedImage error is returned");
    Check(callback.encoded == 0, "failed frame is not counted");
    Check(key_frame_requests == 1,
          "OnEncodedImage error requests a key frame");
    const webrtc::VideoFrame delta =
        MakeFrameWith(48, /*is_key_frame=*/false, error_ntp + 33);
    Check(encoder.Encode(delta, nullptr) == WEBRTC_VIDEO_CODEC_OK,
          "delta after OnEncodedImage error returns OK");
    Check(callback.encoded == 0,
          "delta after OnEncodedImage error is not emitted");
    const webrtc::VideoFrame next_key =
        MakeFrameWith(49, /*is_key_frame=*/true, error_ntp + 66);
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
