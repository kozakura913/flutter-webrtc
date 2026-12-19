// Test for EncodedFrameTransformer's pass-through path.
//
// A receiver can only have one frame transformer, and the transformer cannot
// be removed again: at this WebRTC milestone the receiver builds a delegate
// around whatever it is given and registers itself with it, so passing nullptr
// crashes instead of uninstalling. Detaching the relay observer therefore keeps
// the transformer installed, which is only safe if the transformer hands the
// frames back to the receiver instead of dropping them.
//
// That is what this test checks: the receiver registers its callbacks with
// RegisterTransformedFrameSinkCallback() (video) and
// RegisterTransformedFrameCallback() (audio), and with no observer set every
// frame has to come back through them. The observer path is checked in the
// same run, including the metadata that the relay relays to Dart.

#include "src/rtc_rtp_receiver_impl.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "api/frame_transformer_interface.h"
#include "api/make_ref_counted.h"
#include "api/scoped_refptr.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "api/video/video_frame_metadata.h"
#include "modules/rtp_rtcp/source/rtp_video_header.h"
#include "rtc_rtp_receiver.h"

namespace webrtc {
// The frame interfaces used by this test need the passkey that only a short
// list of classes may create, see the friend declarations in
// api/frame_transformer_interface.h. This helper borrows one of those names:
// libwebrtc's own test classes of the same name are not part of the shipped
// library, so the name is free to use here.
class MockTransformableFrame {
 public:
  static TransformableFrameInterface::Passkey CreatePasskey() {
    return TransformableFrameInterface::Passkey();
  }
};
}  // namespace webrtc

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

constexpr uint32_t kSsrc = 0x1234;
constexpr uint8_t kPayload[] = {0x00, 0x00, 0x00, 0x01, 0x65, 0xAB};

// A received H.264 frame as it reaches the transformer.
class FakeVideoFrame : public webrtc::TransformableVideoFrameInterface {
 public:
  FakeVideoFrame()
      : webrtc::TransformableVideoFrameInterface(
            webrtc::MockTransformableFrame::CreatePasskey()) {}

  std::span<const uint8_t> GetData() const override { return kPayload; }
  void SetData(std::span<const uint8_t> data) override {}
  uint8_t GetPayloadType() const override { return 96; }
  uint32_t GetSsrc() const override { return kSsrc; }
  uint32_t GetTimestamp() const override { return 4242; }
  void SetRTPTimestamp(uint32_t timestamp) override {}
  std::string GetMimeType() const override { return "video/H264"; }
  Direction GetDirection() const override { return Direction::kReceiver; }
  std::optional<webrtc::Timestamp> ReceiveTime() const override {
    return std::nullopt;
  }
  std::optional<webrtc::Timestamp> CaptureTime() const override {
    return std::nullopt;
  }
  std::optional<webrtc::TimeDelta> SenderCaptureTimeOffset() const override {
    return std::nullopt;
  }

  bool IsKeyFrame() const override { return true; }
  webrtc::VideoFrameMetadata Metadata() const override { return metadata_; }
  void SetMetadata(const webrtc::VideoFrameMetadata& metadata) override {
    metadata_ = metadata;
  }
  const webrtc::RTPVideoHeader& header() const override { return header_; }

 private:
  webrtc::VideoFrameMetadata metadata_;
  webrtc::RTPVideoHeader header_ = [] {
    webrtc::RTPVideoHeader header;
    header.codec = webrtc::VideoCodecType::kVideoCodecH264;
    return header;
  }();
};

// A received Opus frame as it reaches the transformer.
class FakeAudioFrame : public webrtc::TransformableAudioFrameInterface {
 public:
  FakeAudioFrame()
      : webrtc::TransformableAudioFrameInterface(
            webrtc::MockTransformableFrame::CreatePasskey()) {}

  std::span<const uint8_t> GetData() const override { return kPayload; }
  void SetData(std::span<const uint8_t> data) override {}
  uint8_t GetPayloadType() const override { return 111; }
  uint32_t GetSsrc() const override { return kSsrc; }
  uint32_t GetTimestamp() const override { return 999; }
  void SetRTPTimestamp(uint32_t timestamp) override {}
  std::string GetMimeType() const override { return "audio/opus"; }
  Direction GetDirection() const override { return Direction::kReceiver; }
  std::optional<webrtc::Timestamp> ReceiveTime() const override {
    return std::nullopt;
  }
  std::optional<webrtc::Timestamp> CaptureTime() const override {
    return std::nullopt;
  }
  std::optional<webrtc::TimeDelta> SenderCaptureTimeOffset() const override {
    return std::nullopt;
  }
  std::span<const uint32_t> GetContributingSources() const override {
    return {};
  }
  const std::optional<uint16_t> SequenceNumber() const override { return 7; }
  std::optional<uint64_t> AbsoluteCaptureTimestamp() const override {
    return std::nullopt;
  }
  std::optional<uint8_t> AudioLevel() const override { return std::nullopt; }
};

// Stands in for the receiver's callback: a frame that arrives here is on its
// way back to the decoder.
class RecordingSink : public webrtc::TransformedFrameCallback {
 public:
  void OnTransformedFrame(
      std::unique_ptr<webrtc::TransformableFrameInterface> frame) override {
    if (!frame) {
      return;
    }
    if (frame->GetMimeType().rfind("video/", 0) == 0) {
      ++video_frames;
    } else {
      ++audio_frames;
    }
  }

  int video_frames = 0;
  int audio_frames = 0;
};

class RecordingVideoObserver : public libwebrtc::RTCEncodedVideoFrameObserver {
 public:
  void OnEncodedVideoFrame(const uint8_t* data,
                           size_t size,
                           libwebrtc::RTCEncodedVideoCodec codec,
                           bool is_key_frame,
                           int width,
                           int height,
                           uint32_t rtp_timestamp) override {
    ++frames;
    last_size = size;
    last_matches_payload =
        size == sizeof(kPayload) && 0 == std::memcmp(data, kPayload, size);
    last_codec = codec;
    last_key_frame = is_key_frame;
    last_timestamp = rtp_timestamp;
  }

  int frames = 0;
  size_t last_size = 0;
  bool last_matches_payload = false;
  libwebrtc::RTCEncodedVideoCodec last_codec =
      libwebrtc::RTCEncodedVideoCodec::kUnknown;
  bool last_key_frame = false;
  uint32_t last_timestamp = 0;
};

class RecordingAudioObserver : public libwebrtc::RTCEncodedAudioFrameObserver {
 public:
  void OnEncodedAudioFrame(const uint8_t* data,
                           size_t size,
                           const char* mime_type,
                           uint32_t rtp_timestamp) override {
    ++frames;
    last_mime_type = mime_type;
    last_matches_payload =
        size == sizeof(kPayload) && 0 == std::memcmp(data, kPayload, size);
  }

  int frames = 0;
  std::string last_mime_type;
  bool last_matches_payload = false;
};

}  // namespace

int main() {
  webrtc::scoped_refptr<libwebrtc::EncodedFrameTransformer> transformer =
      webrtc::make_ref_counted<libwebrtc::EncodedFrameTransformer>();
  webrtc::scoped_refptr<RecordingSink> sink =
      webrtc::make_ref_counted<RecordingSink>();

  // What the receiver delegate does when the transformer is installed.
  transformer->RegisterTransformedFrameSinkCallback(sink, kSsrc);
  transformer->RegisterTransformedFrameCallback(sink);

  RecordingVideoObserver video_observer;
  RecordingAudioObserver audio_observer;

  // No observer: every frame goes back to the receiver.
  Check(!transformer->HasObserver(), "a fresh transformer has no observer");
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  Check(sink->video_frames == 1,
        "a video frame goes back to the receiver when no observer is set");
  Check(video_observer.frames == 0, "the observer sees nothing yet");

  transformer->Transform(std::make_unique<FakeAudioFrame>());
  Check(sink->audio_frames == 1,
        "an audio frame goes back to the receiver when no observer is set");
  Check(audio_observer.frames == 0, "the audio observer sees nothing yet");

  // Observer set: frames go to it instead of to the decoder.
  transformer->SetVideoObserver(&video_observer);
  Check(transformer->HasObserver(), "the video observer is reported");
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  Check(video_observer.frames == 1, "the observer receives the video frame");
  Check(sink->video_frames == 1, "the receiver does not get the frame twice");
  Check(video_observer.last_matches_payload, "the payload is relayed as is");
  Check(video_observer.last_codec == libwebrtc::RTCEncodedVideoCodec::kH264,
        "the codec is reported as H.264");
  Check(video_observer.last_key_frame, "the key frame flag is relayed");
  Check(video_observer.last_timestamp == 4242, "the RTP timestamp is relayed");

  transformer->SetAudioObserver(&audio_observer);
  transformer->Transform(std::make_unique<FakeAudioFrame>());
  Check(audio_observer.frames == 1, "the observer receives the audio frame");
  Check(audio_observer.last_matches_payload, "the audio payload is relayed");
  Check(audio_observer.last_mime_type == "audio/opus",
        "the audio mime type is relayed");
  Check(sink->audio_frames == 1, "the receiver does not get audio twice");

  // Detaching the observers is the case that used to drop every frame: the
  // transformer stays installed, so the frames have to flow back out.
  transformer->SetVideoObserver(nullptr);
  transformer->SetAudioObserver(nullptr);
  Check(!transformer->HasObserver(), "detach clears the observer flag");
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  transformer->Transform(std::make_unique<FakeAudioFrame>());
  Check(sink->video_frames == 2, "video resumes after detach");
  Check(sink->audio_frames == 2, "audio resumes after detach");
  Check(video_observer.frames == 1, "the detached observer stays silent");
  Check(audio_observer.frames == 1, "the detached audio observer is silent");

  // Unregistering is what the delegate does when it is reset. Frames are then
  // dropped rather than crashing, and re-registering resumes the flow.
  transformer->UnregisterTransformedFrameSinkCallback(kSsrc);
  transformer->UnregisterTransformedFrameCallback();
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  Check(sink->video_frames == 2, "a frame with no callback is dropped");
  transformer->RegisterTransformedFrameSinkCallback(sink, kSsrc);
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  Check(sink->video_frames == 3, "re-registering resumes the flow");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("all checks passed\n");
  return 0;
}
