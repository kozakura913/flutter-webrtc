#ifndef FLUTTER_WEBRTC_ENCODED_RELAY_HXX
#define FLUTTER_WEBRTC_ENCODED_RELAY_HXX

#include "flutter_common.h"
#include "flutter_webrtc_base.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace flutter_webrtc_plugin {

// Forwards an already encoded H.264 stream from an RTCRtpReceiver to a local
// video source without decoding it. The receiver side needs the encoded-frame
// observer added by third_party/libwebrtc/patches/01-receiver-encoded-frames,
// and the source side needs RTCVideoFrame::CreateEncoded from patch 02.
//
// The implementation is compiled only when FLUTTER_WEBRTC_ENCODED_RELAY is
// defined. Without it the class still exists so FlutterWebRTC can dispatch
// encodedRelayIsSupported (which returns false) and report a clear error for
// the other methods.
class FlutterEncodedRelay {
 public:
  explicit FlutterEncodedRelay(FlutterWebRTCBase* base);
  ~FlutterEncodedRelay();

  FlutterEncodedRelay(const FlutterEncodedRelay&) = delete;
  FlutterEncodedRelay& operator=(const FlutterEncodedRelay&) = delete;

  // Source ids of relay-backed screen shares look like
  // "whip-relay:<relay id>".
  static bool IsEncodedRelaySourceId(const std::string& source_id) {
    return source_id.rfind("whip-relay:", 0) == 0;
  }

  // Returns true when this class handled the method call. On a miss the
  // caller still owns `result` (the same contract as the frame cryptor
  // dispatcher).
  bool HandleEncodedRelayMethodCall(
      const MethodCallProxy& method_call,
      std::unique_ptr<MethodResultProxy> result,
      std::unique_ptr<MethodResultProxy>* out_result);

  // Creates a local track backed by the relay source and returns the same map
  // shape as the regular getDisplayMedia. Only the source id is used; cursor,
  // maxWidth, maxHeight and audio are ignored because the relay is a
  // passthrough and cannot scale or decode.
  void GetDisplayMediaFromEncodedRelay(
      const std::string& source_id,
      const EncodableMap& constraints,
      std::unique_ptr<MethodResultProxy> result);

  // Ends every relay attached to the peer connection. Called from
  // peerConnectionClose and peerConnectionDispose.
  void DisposeEncodedRelaysForPeerConnection(
      const std::string& peer_connection_id);

 private:
  struct RelayState;

  bool IsSupported() const;

  void CreateEncodedRelay(const EncodableMap& params,
                          std::unique_ptr<MethodResultProxy> result);
  void GetStats(const EncodableMap& params,
                std::unique_ptr<MethodResultProxy> result);
  void RequestKeyFrame(const EncodableMap& params,
                       std::unique_ptr<MethodResultProxy> result);
  void DisposeRelayMethod(const EncodableMap& params,
                          std::unique_ptr<MethodResultProxy> result);

  // Removes `relay_id` from the map and detaches it from the receiver. When
  // `notify` is true, sends "ended" on the relay event channel and ends the
  // tracks created from its source.
  void DisposeRelay(const std::string& relay_id, bool notify);
  void DisposeAll();

  FlutterWebRTCBase* base_;
  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<RelayState>> relays_;
};

}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_WEBRTC_ENCODED_RELAY_HXX
