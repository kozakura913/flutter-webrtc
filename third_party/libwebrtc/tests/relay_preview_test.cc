// Test for the relay preview decoding switch (F1).
//
// With an encoded frame observer installed the receiver stops delivering
// frames to its decoder, so a relay-backed receiver cannot render its own
// media track. SetEncodedVideoFrameDecodingEnabled() is the opt-in that keeps
// the relay path intact and additionally hands every video frame to the
// receiver's decoder after the observer has seen it.
//
// What this test checks:
//   - with an observer set and the switch off, only the observer sees frames;
//   - with the switch on, the observer and the decoder callback each receive
//     every frame exactly once, in that order;
//   - switching off stops the decoder callbacks while the observer keeps
//     running;
//   - the audio path and the detach pass-through path are unaffected;
//   - a flag set before the transformer exists is applied when the observer
//     installs it.
//
// Like the detach tests this drives the wrapper directly through fakes, so it
// needs neither a peer connection nor an audio device.

#include "src/rtc_rtp_receiver_impl.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "api/frame_transformer_interface.h"
#include "api/make_ref_counted.h"
#include "api/rtp_receiver_interface.h"
#include "api/scoped_refptr.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "api/video/video_frame_metadata.h"
#include "base/refcountedobject.h"
#include "modules/rtp_rtcp/source/rtp_video_header.h"
#include "rtc_rtp_receiver.h"

namespace webrtc {
// The frame interfaces need the passkey that only a short list of classes may
// create, see the friend declarations in api/frame_transformer_interface.h.
// This helper borrows one of those names: libwebrtc's own test classes of the
// same name are not part of the shipped library, so the name is free here.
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

// The receiver's decoder callback: a video frame that arrives here is on its
// way to the decoder.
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

// Records that the observer runs before the decoder callback: on every frame
// the relay must have seen the frame first, so the preview cannot steal it.
class OrderingObserver : public libwebrtc::RTCEncodedVideoFrameObserver {
 public:
  OrderingObserver(RecordingSink* sink) : sink_(sink) {}

  void OnEncodedVideoFrame(const uint8_t* data,
                           size_t size,
                           libwebrtc::RTCEncodedVideoCodec codec,
                           bool is_key_frame,
                           int width,
                           int height,
                           uint32_t rtp_timestamp) override {
    ++frames;
    sink_frames_at_call = sink_->video_frames;
  }

  RecordingSink* sink_;
  int frames = 0;
  int sink_frames_at_call = 0;
};

class RecordingAudioObserver : public libwebrtc::RTCEncodedAudioFrameObserver {
 public:
  void OnEncodedAudioFrame(const uint8_t* data,
                           size_t size,
                           const char* mime_type,
                           uint32_t rtp_timestamp) override {
    ++frames;
  }

  int frames = 0;
};

// Stands in for the receiver that libwebrtc would hand the wrapper. It records
// what the wrapper does with the frame transformer.
class FakeRtpReceiver : public webrtc::RtpReceiverInterface {
 public:
  std::string id() const override { return "fake-receiver"; }

  webrtc::MediaType media_type() const override {
    return webrtc::MediaType::VIDEO;
  }

  webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track() const
      override {
    return nullptr;
  }

  webrtc::RtpParameters GetParameters() const override {
    return webrtc::RtpParameters();
  }

  void SetObserver(webrtc::RtpReceiverObserverInterface* observer) override {}

  void SetJitterBufferMinimumDelay(
      std::optional<double> delay_seconds) override {}

  void SetFrameTransformer(
      webrtc::scoped_refptr<webrtc::FrameTransformerInterface> transformer)
      override {
    ++install_count;
    if (transformer == nullptr) {
      ++null_installs;
    }
    last_transformer = transformer;
  }

  int install_count = 0;
  int null_installs = 0;
  webrtc::scoped_refptr<webrtc::FrameTransformerInterface> last_transformer;
};

libwebrtc::scoped_refptr<libwebrtc::RTCRtpReceiver> NewReceiver(
    webrtc::scoped_refptr<webrtc::RtpReceiverInterface> rtp_receiver) {
  return new libwebrtc::RefCountedObject<libwebrtc::RTCRtpReceiverImpl>(
      std::move(rtp_receiver));
}

}  // namespace

int main() {
  // --- transformer level --------------------------------------------------
  webrtc::scoped_refptr<libwebrtc::EncodedFrameTransformer> transformer =
      webrtc::make_ref_counted<libwebrtc::EncodedFrameTransformer>();
  webrtc::scoped_refptr<RecordingSink> sink =
      webrtc::make_ref_counted<RecordingSink>();
  transformer->RegisterTransformedFrameSinkCallback(sink, kSsrc);
  transformer->RegisterTransformedFrameCallback(sink);

  OrderingObserver observer(sink.get());
  RecordingAudioObserver audio_observer;

  // Observer set, decoding off (the default): the decoder callback stays
  // silent and the observer sees every frame.
  transformer->SetVideoObserver(&observer);
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  Check(observer.frames == 1, "the observer receives the first frame");
  Check(sink->video_frames == 0,
        "decoding is off by default while the observer is set");

  // Turning decoding on: both the observer and the decoder callback get the
  // frame exactly once, and the observer runs first.
  transformer->SetDecodeVideoFrames(true);
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  Check(observer.frames == 2, "the observer still receives every frame");
  Check(sink->video_frames == 1, "the decoder callback receives the frame");
  Check(observer.sink_frames_at_call == 0,
        "the observer runs before the decoder callback");

  // The switch does not touch audio: the audio observer keeps consuming.
  transformer->SetAudioObserver(&audio_observer);
  transformer->Transform(std::make_unique<FakeAudioFrame>());
  Check(audio_observer.frames == 1, "the audio observer receives the frame");
  Check(sink->audio_frames == 0,
        "preview decoding does not forward audio frames");

  // Turning it off again stops the decoder callbacks while the observer
  // keeps running.
  transformer->SetDecodeVideoFrames(false);
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  Check(observer.frames == 3, "the observer keeps receiving after off");
  Check(sink->video_frames == 1, "decoding stops when switched off");

  // Detaching the observers resumes the untouched pass-through path.
  transformer->SetVideoObserver(nullptr);
  transformer->SetAudioObserver(nullptr);
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  transformer->Transform(std::make_unique<FakeAudioFrame>());
  Check(observer.frames == 3, "the detached observer stays silent");
  Check(sink->video_frames == 2, "video pass-through resumes after detach");
  Check(sink->audio_frames == 1, "audio pass-through resumes after detach");

  // With no sink registered the extra forward must be skipped, not crash.
  transformer->SetVideoObserver(&observer);
  transformer->SetDecodeVideoFrames(true);
  transformer->UnregisterTransformedFrameSinkCallback(kSsrc);
  transformer->Transform(std::make_unique<FakeVideoFrame>());
  Check(observer.frames == 4, "the observer still runs without a sink");
  transformer->RegisterTransformedFrameSinkCallback(sink, kSsrc);
  transformer->SetVideoObserver(nullptr);

  // --- receiver wrapper level ---------------------------------------------
  // The flag is set before any observer installs the transformer; creating
  // the transformer must apply the saved flag.
  webrtc::scoped_refptr<FakeRtpReceiver> fake_receiver =
      webrtc::make_ref_counted<FakeRtpReceiver>();
  libwebrtc::scoped_refptr<libwebrtc::RTCRtpReceiver> receiver =
      NewReceiver(fake_receiver);
  receiver->SetEncodedVideoFrameDecodingEnabled(true);

  OrderingObserver receiver_observer(sink.get());
  receiver->SetEncodedVideoFrameObserver(&receiver_observer);
  Check(fake_receiver->install_count == 1, "the observer installs once");
  Check(fake_receiver->null_installs == 0, "no null transformer");
  auto* installed = static_cast<libwebrtc::EncodedFrameTransformer*>(
      fake_receiver->last_transformer.get());
  installed->RegisterTransformedFrameSinkCallback(sink, kSsrc);
  installed->Transform(std::make_unique<FakeVideoFrame>());
  Check(receiver_observer.frames == 1,
        "the observer installed through the receiver receives the frame");
  Check(sink->video_frames == 3,
        "the flag set before the transformer existed enables decoding");

  // Switching off through the public API reaches the installed transformer.
  receiver->SetEncodedVideoFrameDecodingEnabled(false);
  installed->Transform(std::make_unique<FakeVideoFrame>());
  Check(receiver_observer.frames == 2, "the observer still receives");
  Check(sink->video_frames == 3, "the receiver switch off stops decoding");

  // Detaching through the public API keeps the pass-through contract.
  receiver->SetEncodedVideoFrameObserver(nullptr);
  Check(fake_receiver->null_installs == 0, "detach installs no null");
  installed->Transform(std::make_unique<FakeVideoFrame>());
  Check(receiver_observer.frames == 2, "the detached observer stays silent");
  Check(sink->video_frames == 4, "pass-through resumes after detach");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("all checks passed\n");
  return 0;
}
