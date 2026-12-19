// Regression test for the encoded relay detach path.
//
// A SIGSEGV was reported when a relay was disposed: detaching the encoded
// frame observer called RTCRtpReceiver::SetFrameTransformer(nullptr), and at
// this WebRTC milestone RtpVideoStreamReceiver2::
// SetDepacketizerToDecoderFrameTransformer() builds a
// RtpVideoStreamReceiverFrameTransformerDelegate for whatever it is given and
// Init() dereferences it right away, so a nullptr transformer crashes the
// process (frame_transformer_ == 0, mov (%rbx),%rax).
//
// The receiver wrapper must therefore never uninstall the transformer by
// passing nullptr. It keeps the transformer installed and lets
// EncodedFrameTransformer pass frames back to the decoder instead.
//
// The test drives RTCRtpReceiverImpl through a fake RtpReceiverInterface, so
// it needs neither a peer connection nor an audio device. It compiles against
// both the old and the current patch; with the old patch the detach call
// reaches SetFrameTransformer(nullptr) and the test fails.

#include "src/rtc_rtp_receiver_impl.h"

#include <cstdio>
#include <string>
#include <utility>

#include "api/make_ref_counted.h"
#include "api/rtp_parameters.h"
#include "api/rtp_receiver_interface.h"
#include "api/scoped_refptr.h"
#include "base/refcountedobject.h"
#include "base/scoped_ref_ptr.h"
#include "rtc_rtp_receiver.h"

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

  // How many times a transformer was installed, and how many of those calls
  // passed nullptr.
  int install_count = 0;
  int null_installs = 0;
  webrtc::scoped_refptr<webrtc::FrameTransformerInterface> last_transformer;
};

class TestVideoObserver : public libwebrtc::RTCEncodedVideoFrameObserver {
 public:
  void OnEncodedVideoFrame(const uint8_t* data,
                           size_t size,
                           libwebrtc::RTCEncodedVideoCodec codec,
                           bool is_key_frame,
                           int width,
                           int height,
                           uint32_t rtp_timestamp) override {
    ++frames;
  }

  int frames = 0;
};

class TestAudioObserver : public libwebrtc::RTCEncodedAudioFrameObserver {
 public:
  void OnEncodedAudioFrame(const uint8_t* data,
                           size_t size,
                           const char* mime_type,
                           uint32_t rtp_timestamp) override {
    ++frames;
  }

  int frames = 0;
};

// The wrapper keeps its receivers reference counted, like the plugin does.
libwebrtc::scoped_refptr<libwebrtc::RTCRtpReceiver> NewReceiver(
    webrtc::scoped_refptr<webrtc::RtpReceiverInterface> rtp_receiver) {
  return new libwebrtc::RefCountedObject<libwebrtc::RTCRtpReceiverImpl>(
      std::move(rtp_receiver));
}

}  // namespace

int main() {
  webrtc::scoped_refptr<FakeRtpReceiver> fake_receiver =
      webrtc::make_ref_counted<FakeRtpReceiver>();
  libwebrtc::scoped_refptr<libwebrtc::RTCRtpReceiver> receiver =
      NewReceiver(fake_receiver);

  TestVideoObserver video_observer;
  TestAudioObserver audio_observer;

  // Attaching an observer installs the transformer, as before.
  receiver->SetEncodedVideoFrameObserver(&video_observer);
  Check(fake_receiver->install_count == 1, "video observer installs once");
  Check(fake_receiver->last_transformer.get() != nullptr,
        "the installed transformer is not null");

  webrtc::scoped_refptr<webrtc::FrameTransformerInterface> transformer =
      fake_receiver->last_transformer;

  // The second media type reuses the same transformer.
  receiver->SetEncodedAudioFrameObserver(&audio_observer);
  Check(fake_receiver->null_installs == 0, "no null transformer so far");
  Check(fake_receiver->last_transformer == transformer,
        "the audio observer reuses the transformer");

  // This is the order the plugin uses when a relay is disposed, and the one
  // that crashed: detach the video observer, then the audio observer.
  receiver->SetEncodedVideoFrameObserver(nullptr);
  receiver->SetEncodedAudioFrameObserver(nullptr);

  Check(fake_receiver->null_installs == 0,
        "detaching the observers never installs a null transformer");
  Check(fake_receiver->last_transformer == transformer,
        "the transformer stays installed after detach");

  // Attaching again works, and the same receiver instance is reused, so no
  // receiver is left without a transformer in between.
  receiver->SetEncodedVideoFrameObserver(&video_observer);
  Check(fake_receiver->null_installs == 0, "re-attach installs no null");
  Check(fake_receiver->last_transformer == transformer,
        "re-attach installs the same transformer");

  // A receiver that never had an observer must not get a transformer either.
  webrtc::scoped_refptr<FakeRtpReceiver> unused_receiver =
      webrtc::make_ref_counted<FakeRtpReceiver>();
  libwebrtc::scoped_refptr<libwebrtc::RTCRtpReceiver> untouched =
      NewReceiver(unused_receiver);
  untouched->SetEncodedVideoFrameObserver(nullptr);
  untouched->SetEncodedAudioFrameObserver(nullptr);
  Check(unused_receiver->install_count == 0,
        "detaching without a previous attach installs nothing");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("all checks passed\n");
  return 0;
}
