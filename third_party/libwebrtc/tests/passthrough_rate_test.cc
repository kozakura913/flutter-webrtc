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
};

webrtc::VideoFrame MakeFrame(int index) {
  const bool is_key_frame = index % 30 == 0;
  webrtc::scoped_refptr<libwebrtc::EncodedVideoFrameBuffer> buffer =
      webrtc::make_ref_counted<libwebrtc::EncodedVideoFrameBuffer>(
          std::vector<uint8_t>(2000, static_cast<uint8_t>(index)),
          libwebrtc::RTCEncodedVideoCodec::kH264, 1920, 1080, is_key_frame);
  return webrtc::VideoFrame::Builder()
      .set_video_frame_buffer(buffer)
      .set_timestamp_us(static_cast<int64_t>(index) * 33333)
      .set_rtp_timestamp(static_cast<uint32_t>(index) * 3000)
      .build();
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

  return failures == 0 ? 0 : 1;
}
