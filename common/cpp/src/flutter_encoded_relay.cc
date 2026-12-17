#include "flutter_encoded_relay.h"

#include "task_runner.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
#include "rtc_media_track.h"
#include "rtc_rtp_parameters.h"
#include "rtc_rtp_receiver.h"
#include "rtc_video_frame.h"
#include "rtc_video_source.h"
#include "rtc_video_track.h"
#endif

namespace flutter_webrtc_plugin {

namespace {

constexpr char kEncodedRelaySourcePrefix[] = "whip-relay:";
constexpr char kEncodedRelayEventPrefix[] =
    "FlutterWebRTC/encodedRelayEvent";

bool IsEncodedRelayMethodName(const std::string& name) {
  return name == "createEncodedRelay" || name == "encodedRelayGetStats" ||
         name == "encodedRelayRequestKeyFrame" ||
         name == "disposeEncodedRelay";
}

std::string Lowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

}  // namespace

#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)

namespace {

struct RelayStats {
  int64_t frames = 0;
  int64_t key_frames = 0;
  int64_t dropped = 0;
  int width = 0;
  int height = 0;
};

// State shared by the receiver callback and the platform-thread API. The
// callback can run on the network thread, so every field is guarded by the
// mutex. Stop() detaches the source before the relay is freed; a callback that
// already copied the source reference is harmless because it checks `stopped_`
// again before pushing the frame.
class RelaySink {
 public:
  RelaySink(const std::string& relay_id,
            scoped_refptr<RTCVideoSource> source,
            std::shared_ptr<EventChannelProxy> event_channel,
            TaskRunner* task_runner,
            bool is_h264)
      : relay_id_(relay_id),
        source_(std::move(source)),
        event_channel_(std::move(event_channel)),
        task_runner_(task_runner),
        is_h264_(is_h264) {}

  void OnEncodedFrame(const uint8_t* data,
                      size_t size,
                      bool is_key_frame,
                      int width,
                      int height,
                      uint32_t rtp_timestamp_us,
                      int64_t h264_profile_level_id) {
    (void)rtp_timestamp_us;
    (void)h264_profile_level_id;

    scoped_refptr<RTCVideoSource> source;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      if (!is_h264_) {
        ++stats_.dropped;
        if (!logged_non_h264_) {
          logged_non_h264_ = true;
          std::cerr << "[encoded relay " << relay_id_
                    << "] dropping non-H.264 frames" << std::endl;
        }
        return;
      }
      if (data == nullptr || size == 0) {
        ++stats_.dropped;
        return;
      }
      // Wait for a key frame, otherwise the receiver would start the relay in
      // the middle of a GOP.
      if (!seen_key_frame_ && !is_key_frame) {
        ++stats_.dropped;
        return;
      }
      source = source_;
    }

    scoped_refptr<RTCVideoFrame> frame = RTCVideoFrame::CreateEncoded(
        data, size, width, height, is_key_frame,
        RTCVideoFrame::kVideoRotation_0);
    if (!frame.get()) {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.dropped;
      return;
    }

    const int frame_width = frame->width();
    const int frame_height = frame->height();
    bool send_first_key_frame = false;
    bool send_resolution = false;

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      if (!seen_key_frame_) {
        if (!is_key_frame) {
          ++stats_.dropped;
          return;
        }
        seen_key_frame_ = true;
        send_first_key_frame = true;
      }
      if (is_key_frame) {
        ++stats_.key_frames;
      }
      ++stats_.frames;

      if (frame_width > 0 && frame_height > 0 &&
          (frame_width != stats_.width || frame_height != stats_.height)) {
        stats_.width = frame_width;
        stats_.height = frame_height;
        send_resolution = true;
      }
    }

    if (send_first_key_frame) {
      PostEvent("firstKeyFrame");
    }
    if (send_resolution) {
      EncodableMap event;
      event[EncodableValue("event")] = EncodableValue("resolutionChanged");
      event[EncodableValue("width")] =
          EncodableValue(static_cast<int32_t>(frame_width));
      event[EncodableValue("height")] =
          EncodableValue(static_cast<int32_t>(frame_height));
      PostEvent(EncodableValue(event));
    }

    if (source.get()) {
      source->OnCapturedFrame(frame);
    }
  }

  void Stop(bool notify) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      stopped_ = true;
      source_ = nullptr;
    }

    if (notify) {
      PostEvent("ended");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    event_channel_.reset();
    task_runner_ = nullptr;
  }

  RelayStats Snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
  }

 private:
  void PostEvent(const char* name) {
    EncodableMap event;
    event[EncodableValue("event")] = EncodableValue(name);
    PostEvent(EncodableValue(event));
  }

  void PostEvent(const EncodableValue& event) {
    std::shared_ptr<EventChannelProxy> channel;
    TaskRunner* task_runner = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      channel = event_channel_;
      task_runner = task_runner_;
    }
    if (!channel) {
      return;
    }

    // The callback usually runs on the network thread. Post to the platform
    // thread explicitly instead of touching the event sink from there.
    if (task_runner) {
      task_runner->EnqueueTask([channel, event]() { channel->Success(event); });
    } else {
      channel->Success(event);
    }
  }

  const std::string relay_id_;
  scoped_refptr<RTCVideoSource> source_;
  std::shared_ptr<EventChannelProxy> event_channel_;
  TaskRunner* task_runner_;
  const bool is_h264_;

  std::mutex mutex_;
  bool stopped_ = false;
  bool seen_key_frame_ = false;
  bool logged_non_h264_ = false;
  RelayStats stats_;
};

class EncodedRelayFrameObserver : public RTCEncodedVideoFrameObserver,
                                  public RefCountInterface {
 public:
  explicit EncodedRelayFrameObserver(std::shared_ptr<RelaySink> sink)
      : sink_(std::move(sink)) {}

  void OnEncodedVideoFrame(const uint8_t* data,
                           size_t size,
                           bool is_key_frame,
                           int width,
                           int height,
                           uint32_t rtp_timestamp_us,
                           int64_t h264_profile_level_id) override {
    sink_->OnEncodedFrame(data, size, is_key_frame, width, height,
                          rtp_timestamp_us, h264_profile_level_id);
  }

 private:
  std::shared_ptr<RelaySink> sink_;
};

}  // namespace

struct FlutterEncodedRelay::RelayState {
  std::string id;
  std::string peer_connection_id;
  scoped_refptr<RTCRtpReceiver> receiver;
  scoped_refptr<RTCVideoSource> source;
  scoped_refptr<EncodedRelayFrameObserver> observer;
  std::shared_ptr<RelaySink> sink;
  std::vector<scoped_refptr<RTCVideoTrack>> tracks;
};

#else

struct FlutterEncodedRelay::RelayState {};

#endif  // FLUTTER_WEBRTC_ENCODED_RELAY

FlutterEncodedRelay::FlutterEncodedRelay(FlutterWebRTCBase* base)
    : base_(base) {}

FlutterEncodedRelay::~FlutterEncodedRelay() {
  DisposeAll();
}

bool FlutterEncodedRelay::IsSupported() const {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  return true;
#else
  return false;
#endif
}

bool FlutterEncodedRelay::HandleEncodedRelayMethodCall(
    const MethodCallProxy& method_call,
    std::unique_ptr<MethodResultProxy> result,
    std::unique_ptr<MethodResultProxy>* out_result) {
  const std::string& name = method_call.method_name();

  if (name == "encodedRelayIsSupported") {
    result->Success(EncodableValue(IsSupported()));
    return true;
  }

  if (!IsEncodedRelayMethodName(name)) {
    *out_result = std::move(result);
    return false;
  }

  if (!method_call.arguments()) {
    result->Error("Bad Arguments", "Null arguments received");
    return true;
  }
  const EncodableMap params = GetValue<EncodableMap>(*method_call.arguments());

#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  if (name == "createEncodedRelay") {
    CreateEncodedRelay(params, std::move(result));
  } else if (name == "encodedRelayGetStats") {
    GetStats(params, std::move(result));
  } else if (name == "encodedRelayRequestKeyFrame") {
    RequestKeyFrame(params, std::move(result));
  } else if (name == "disposeEncodedRelay") {
    DisposeRelayMethod(params, std::move(result));
  }
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
  return true;
}

void FlutterEncodedRelay::CreateEncodedRelay(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  const std::string peer_connection_id =
      findString(params, "peerConnectionId");
  const std::string receiver_id = findString(params, "receiverId");
  if (peer_connection_id.empty() || receiver_id.empty()) {
    result->Error("createEncodedRelayFailed",
                  "peerConnectionId and receiverId are required");
    return;
  }

  RTCPeerConnection* pc = base_->PeerConnectionForId(peer_connection_id);
  if (pc == nullptr) {
    result->Error("createEncodedRelayFailed", "peerConnection is null");
    return;
  }

  scoped_refptr<RTCRtpReceiver> receiver =
      base_->GetRtpReceiverById(pc, receiver_id);
  if (!receiver.get()) {
    result->Error("createEncodedRelayFailed", "receiver is null");
    return;
  }
  if (receiver->media_type() != RTCMediaType::VIDEO) {
    result->Error("createEncodedRelayFailed", "receiver is not video");
    return;
  }

  bool is_h264 = false;
  scoped_refptr<RTCRtpParameters> parameters = receiver->parameters();
  if (parameters.get()) {
    for (scoped_refptr<RTCRtpCodecParameters> codec :
         parameters->codecs().std_vector()) {
      if (Lowercase(codec->name().std_string()) == "h264") {
        is_h264 = true;
        break;
      }
    }
  }
  if (!is_h264) {
    result->Error("createEncodedRelayFailed",
                  "receiver codec is not H.264");
    return;
  }

  const std::string relay_id = base_->GenerateUUID();
  const std::string channel_name =
      std::string(kEncodedRelayEventPrefix) + relay_id;
  std::shared_ptr<EventChannelProxy> event_channel(
      EventChannelProxy::Create(base_->messenger_, base_->task_runner_,
                                channel_name)
          .release());

  scoped_refptr<RTCMediaConstraints> constraints =
      base_->ParseMediaConstraints(EncodableMap());
  scoped_refptr<RTCVideoSource> source =
      base_->factory_->CreateCustomVideoSource(
          std::string("encoded_relay_") + relay_id, constraints);
  if (!source.get()) {
    result->Error("createEncodedRelayFailed",
                  "failed to create the relay video source");
    return;
  }

  std::shared_ptr<RelaySink> sink = std::make_shared<RelaySink>(
      relay_id, source, event_channel, base_->task_runner_, is_h264);
  scoped_refptr<EncodedRelayFrameObserver> observer(
      new RefCountedObject<EncodedRelayFrameObserver>(sink));

  auto state = std::make_shared<RelayState>();
  state->id = relay_id;
  state->peer_connection_id = peer_connection_id;
  state->receiver = receiver;
  state->source = source;
  state->observer = observer;
  state->sink = sink;

  receiver->SetEncodedVideoFrameObserver(observer.get());

  {
    std::lock_guard<std::mutex> lock(mutex_);
    relays_[relay_id] = state;
  }

  EncodableMap response;
  response[EncodableValue("relayId")] = EncodableValue(relay_id);
  result->Success(EncodableValue(response));
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::GetStats(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  const std::string relay_id = findString(params, "relayId");
  std::shared_ptr<RelaySink> sink;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it != relays_.end()) {
      sink = it->second->sink;
    }
  }
  if (!sink) {
    result->Error("encodedRelayGetStatsFailed", "relay is null");
    return;
  }

  const RelayStats stats = sink->Snapshot();
  EncodableMap response;
  response[EncodableValue("frames")] = EncodableValue(stats.frames);
  response[EncodableValue("keyFrames")] = EncodableValue(stats.key_frames);
  response[EncodableValue("dropped")] = EncodableValue(stats.dropped);
  response[EncodableValue("width")] =
      EncodableValue(static_cast<int32_t>(stats.width));
  response[EncodableValue("height")] =
      EncodableValue(static_cast<int32_t>(stats.height));
  result->Success(EncodableValue(response));
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::RequestKeyFrame(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  const std::string relay_id = findString(params, "relayId");
  scoped_refptr<RTCRtpReceiver> receiver;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it != relays_.end()) {
      receiver = it->second->receiver;
    }
  }
  if (!receiver.get()) {
    result->Error("encodedRelayRequestKeyFrameFailed", "relay is null");
    return;
  }
  receiver->RequestKeyFrame();
  result->Success();
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::DisposeRelayMethod(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  const std::string relay_id = findString(params, "relayId");
  DisposeRelay(relay_id, true);
  result->Success();
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::GetDisplayMediaFromEncodedRelay(
    const std::string& source_id,
    const EncodableMap& constraints,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  if (!IsEncodedRelaySourceId(source_id) ||
      source_id.size() <= sizeof(kEncodedRelaySourcePrefix) - 1) {
    result->Error("GetDisplayMediaFailed",
                  "video->deviceId->exact is not a relay source id");
    return;
  }
  const std::string relay_id =
      source_id.substr(sizeof(kEncodedRelaySourcePrefix) - 1);

  // The relay forwards the sender's encoded stream unchanged, so these
  // constraints cannot be honoured.
  const EncodableMap video = findMap(constraints, "video");
  if (constraints.find(EncodableValue("audio")) != constraints.end()) {
    std::cerr << "[encoded relay " << relay_id
              << "] ignoring audio; the PoC relays video only" << std::endl;
  }
  if (video.find(EncodableValue("cursor")) != video.end()) {
    std::cerr << "[encoded relay " << relay_id
              << "] ignoring cursor; the relay is a passthrough" << std::endl;
  }
  const EncodableMap mandatory = findMap(video, "mandatory");
  if (mandatory.find(EncodableValue("maxWidth")) != mandatory.end() ||
      mandatory.find(EncodableValue("maxHeight")) != mandatory.end()) {
    std::cerr << "[encoded relay " << relay_id
              << "] ignoring maxWidth/maxHeight; the relay cannot scale"
              << std::endl;
  }

  scoped_refptr<RTCVideoSource> source;
  std::shared_ptr<RelayState> state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it != relays_.end()) {
      state = it->second;
      source = state->source;
    }
  }
  if (!state || !source.get()) {
    result->Error("GetDisplayMediaFailed", "relay not found");
    return;
  }

  const std::string stream_id = base_->GenerateUUID();
  scoped_refptr<RTCMediaStream> stream =
      base_->factory_->CreateStream(stream_id.c_str());
  scoped_refptr<RTCVideoTrack> track =
      base_->factory_->CreateVideoTrack(source, stream_id.c_str());
  if (!stream.get() || !track.get()) {
    result->Error("GetDisplayMediaFailed",
                  "failed to create the relay video track");
    return;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it == relays_.end() || it->second != state) {
      result->Error("GetDisplayMediaFailed", "relay ended");
      return;
    }
    it->second->tracks.push_back(track);
  }

  stream->AddTrack(track);
  base_->local_tracks_[track->id().std_string()] = track;
  base_->local_streams_[stream_id] = stream;

  EncodableMap info;
  info[EncodableValue("id")] = EncodableValue(track->id().std_string());
  info[EncodableValue("label")] = EncodableValue(track->id().std_string());
  info[EncodableValue("kind")] = EncodableValue(track->kind().std_string());
  info[EncodableValue("enabled")] = EncodableValue(track->enabled());

  EncodableList video_tracks;
  video_tracks.push_back(EncodableValue(info));

  EncodableMap response;
  response[EncodableValue("streamId")] = EncodableValue(stream_id);
  response[EncodableValue("audioTracks")] = EncodableValue(EncodableList());
  response[EncodableValue("videoTracks")] = EncodableValue(video_tracks);
  result->Success(EncodableValue(response));
#else
  (void)source_id;
  (void)constraints;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::DisposeEncodedRelaysForPeerConnection(
    const std::string& peer_connection_id) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  std::vector<std::string> relay_ids;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : relays_) {
      if (entry.second->peer_connection_id == peer_connection_id) {
        relay_ids.push_back(entry.first);
      }
    }
  }
  for (const std::string& relay_id : relay_ids) {
    DisposeRelay(relay_id, true);
  }
#else
  (void)peer_connection_id;
#endif
}

void FlutterEncodedRelay::DisposeRelay(const std::string& relay_id,
                                       bool notify) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  std::shared_ptr<RelayState> state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it == relays_.end()) {
      return;
    }
    state = it->second;
    relays_.erase(it);
  }

  // SetEncodedVideoFrameObserver(nullptr) must return before the observer and
  // the sink are released; patch 01 holds a lock while invoking the observer.
  if (state->receiver.get()) {
    state->receiver->SetEncodedVideoFrameObserver(nullptr);
  }
  if (state->sink) {
    state->sink->Stop(notify);
  }

  if (notify && base_->event_channel()) {
    for (const scoped_refptr<RTCVideoTrack>& track : state->tracks) {
      if (!track.get()) {
        continue;
      }
      track->set_enabled(false);
      EncodableMap event;
      event[EncodableValue("event")] =
          EncodableValue("onDesktopCaptureEnded");
      event[EncodableValue("trackId")] =
          EncodableValue(track->id().std_string());
      base_->event_channel()->Success(EncodableValue(event));
    }
  }

  state->tracks.clear();
  state->observer = nullptr;
  state->source = nullptr;
  state->receiver = nullptr;
#else
  (void)relay_id;
  (void)notify;
#endif
}

void FlutterEncodedRelay::DisposeAll() {
  std::vector<std::string> relay_ids;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : relays_) {
      relay_ids.push_back(entry.first);
    }
  }
  for (const std::string& relay_id : relay_ids) {
    DisposeRelay(relay_id, false);
  }
}

}  // namespace flutter_webrtc_plugin
