// Test the AV1 scalability mode contract of the passthrough encoder factory.
//
// Two different checks read the scalability modes of an AV1 stream, and they
// have to agree on what a passthrough stream can do:
//
//   * `CheckScalabilityModeValues()` (media/base/media_engine.cc) validates
//     every `RTCRtpSender::SetParameters()` against the modes advertised by the
//     negotiated codec. The AV1 format this factory adds used to advertise
//     none, so every setParameters() that carried a mode was refused with
//     INVALID_MODIFICATION, and an application could never switch livekit's
//     L1T3 screen-share encoding to the L1T1 the relay is able to forward.
//   * `QueryCodecSupport()` is asked by
//     `FallbackToDefaultScalabilityModeIfNotSupported()`
//     (media/engine/webrtc_video_engine.cc) in `SetCodec()` and
//     `ReconfigureEncoder()`, and it has to stay strict: the encoder forwards a
//     single spatial and a single temporal layer, so any other mode is rewritten
//     to L1T1 before `InitEncode()` sees it.
//
// The last block reproduces the reported failure with a codec that advertises
// no mode at all, so a regression re-arms a check that is known to fail.

#include "passthrough_video_encoder.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "api/rtp_parameters.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video_codecs/scalability_mode.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_encoder_factory.h"
#include "media/base/codec.h"
#include "media/base/media_engine.h"

namespace {

using webrtc::Codec;
using webrtc::RtpEncodingParameters;
using webrtc::RtpParameters;
using webrtc::SdpVideoFormat;

int failures = 0;

void Check(bool condition, const char* what) {
  if (condition) {
    std::printf("ok: %s\n", what);
  } else {
    std::printf("FAILED: %s\n", what);
    ++failures;
  }
}

bool IsAv1Name(const std::string& name) {
  std::string lower = name;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return lower == "av1" || lower == "av01";
}

const SdpVideoFormat* FindAv1Format(
    const std::vector<SdpVideoFormat>& formats) {
  for (const SdpVideoFormat& format : formats) {
    if (IsAv1Name(format.name)) {
      return &format;
    }
  }
  return nullptr;
}

const Codec* FindAv1Codec(const std::vector<Codec>& codecs) {
  for (const Codec& codec : codecs) {
    if (IsAv1Name(codec.name)) {
      return &codec;
    }
  }
  return nullptr;
}

bool Advertises(const SdpVideoFormat& format, const std::string& mode) {
  return std::any_of(format.scalability_modes.begin(),
                     format.scalability_modes.end(),
                     [&mode](webrtc::ScalabilityMode supported) {
                       return webrtc::ScalabilityModeToString(supported) ==
                              mode;
                     });
}

// One encoding with the given `scalabilityMode`, the shape a
// `RTCRtpSender::SetParameters()` call carries.
RtpParameters ParametersWithMode(const std::optional<std::string>& mode) {
  RtpParameters parameters;
  RtpEncodingParameters encoding;
  encoding.scalability_mode = mode;
  parameters.encodings.push_back(encoding);
  return parameters;
}

}  // namespace

int main() {
  libwebrtc::PassthroughVideoEncoderFactory factory(
      webrtc::CreateBuiltinVideoEncoderFactory());

  const std::vector<SdpVideoFormat> formats = factory.GetSupportedFormats();
  const SdpVideoFormat* av1 = FindAv1Format(formats);
  Check(av1 != nullptr, "the factory advertises an AV1 format");
  if (av1 == nullptr) {
    return 1;
  }
  Check(Advertises(*av1, "L1T1"), "the AV1 format advertises L1T1");
  Check(!Advertises(*av1, "L1T3"), "the AV1 format does not advertise L1T3");

  // `SelectSendVideoCodecs()` (media/engine/webrtc_video_engine.cc) chooses
  // the sender codec from GetImplementations(), not GetSupportedFormats().
  // AV1 missing there means the offer advertises AV1 but the sender falls back
  // to VP8/VP9.
  const std::vector<SdpVideoFormat> implementations =
      factory.GetImplementations();
  const SdpVideoFormat* av1_implementation = FindAv1Format(implementations);
  Check(av1_implementation != nullptr,
        "the factory lists AV1 in GetImplementations for sender selection");
  if (av1_implementation != nullptr) {
    Check(Advertises(*av1_implementation, "L1T1"),
          "the AV1 implementation advertises L1T1");
  }

  // The encoder itself only forwards one spatial and one temporal layer.
  Check(factory.QueryCodecSupport(*av1, "L1T1", std::nullopt).is_supported,
        "QueryCodecSupport accepts L1T1");
  Check(!factory.QueryCodecSupport(*av1, "L1T3", std::nullopt).is_supported,
        "QueryCodecSupport rejects L1T3");
  Check(!factory.QueryCodecSupport(*av1, "L1T2", std::nullopt).is_supported,
        "QueryCodecSupport rejects L1T2");
  Check(factory.QueryCodecSupport(*av1, std::nullopt, std::nullopt).is_supported,
        "QueryCodecSupport accepts a stream without a mode");

  // The sender-side check: the send codecs are built from the same formats, so
  // the advertised list is what validates setParameters().
  std::vector<Codec> send_codecs;
  for (const SdpVideoFormat& format : formats) {
    send_codecs.push_back(webrtc::CreateVideoCodec(format));
  }
  const Codec* av1_codec = FindAv1Codec(send_codecs);
  Check(av1_codec != nullptr, "a Codec exists for the advertised AV1 format");
  if (av1_codec == nullptr) {
    return 1;
  }
  Check(webrtc::CheckScalabilityModeValues(ParametersWithMode("L1T1"),
                                           send_codecs, *av1_codec)
            .ok(),
        "setParameters with L1T1 passes the sender check");
  Check(webrtc::CheckScalabilityModeValues(ParametersWithMode(std::nullopt),
                                           send_codecs, *av1_codec)
            .ok(),
        "setParameters without a mode passes the sender check");
  Check(!webrtc::CheckScalabilityModeValues(ParametersWithMode("L1T3"),
                                            send_codecs, *av1_codec)
             .ok(),
        "setParameters with L1T3 stays refused for a passthrough stream");

  // The reported failure: a codec advertising no mode at all refuses L1T1 even
  // though L1T1 is exactly what the encoder accepts.
  Codec without_modes = *av1_codec;
  without_modes.scalability_modes.clear();
  Check(!webrtc::CheckScalabilityModeValues(ParametersWithMode("L1T1"),
                                            send_codecs, without_modes)
             .ok(),
        "a codec advertising no modes refuses L1T1 (the reported failure)");

  return failures == 0 ? 0 : 1;
}
