#include "flutter_encoded_relay.h"

#include "encoded_relay_policy.h"
#include "task_runner.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
#include "rtc_audio_source.h"
#include "rtc_audio_track.h"
#include "rtc_media_track.h"
#include "rtc_passthrough_audio.h"
#include "rtc_rtp_parameters.h"
#include "rtc_rtp_receiver.h"
#include "rtc_video_frame.h"
#include "rtc_video_source.h"
#include "rtc_video_track.h"
#endif

namespace flutter_webrtc_plugin {

namespace {

bool IsEncodedRelayMethodName(const std::string& name) {
  return name == "createEncodedRelay" || name == "encodedRelayGetStats" ||
         name == "encodedRelayRequestKeyFrame" ||
         name == "encodedRelaySetPreviewEnabled" ||
         name == "disposeEncodedRelay";
}

// The remaining helpers are used only by the guarded implementation below.
// Keeping them unguarded would make the stub build (the option is off on
// embedded targets) fail -Werror's unused-function checks.
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)

constexpr char kEncodedRelaySourcePrefix[] = "whip-relay:";
constexpr char kEncodedRelayEventPrefix[] =
    "FlutterWebRTC/encodedRelayEvent";

std::string Lowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

bool WantsAudio(const EncodableMap& constraints) {
  auto audio_it = constraints.find(EncodableValue("audio"));
  if (audio_it == constraints.end()) {
    return false;
  }
  if (TypeIs<bool>(audio_it->second)) {
    return GetValue<bool>(audio_it->second);
  }
  return TypeIs<EncodableMap>(audio_it->second);
}

#endif  // FLUTTER_WEBRTC_ENCODED_RELAY

}  // namespace

#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)

namespace {

struct RelayStats {
  int64_t frames = 0;
  int64_t key_frames = 0;
  int64_t dropped = 0;
  int64_t audio_packets = 0;
  int64_t audio_dropped = 0;
  int width = 0;
  int height = 0;
  std::string codec;
};

// --- AV1 bitstream helpers -------------------------------------------------

// Reads bits from the MSB of the first byte, as AV1 does.
class BitReader {
 public:
  BitReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  bool ReadBits(int bits, uint32_t* out) {
    uint32_t value = 0;
    for (int i = 0; i < bits; ++i) {
      if (bit_ >= size_ * 8) {
        return false;
      }
      const uint8_t byte = data_[bit_ >> 3];
      value = (value << 1) | ((byte >> (7 - (bit_ & 7))) & 1);
      ++bit_;
    }
    *out = value;
    return true;
  }

  bool ReadBit(bool* out) {
    uint32_t value = 0;
    if (!ReadBits(1, &value)) {
      return false;
    }
    *out = value != 0;
    return true;
  }

  bool ReadUvlc(uint32_t* out) {
    int leading_zeros = 0;
    bool bit = false;
    while (true) {
      if (!ReadBit(&bit)) {
        return false;
      }
      if (bit) {
        break;
      }
      if (++leading_zeros >= 32) {
        // The specification treats 32 leading zeros as the maximum value.
        *out = 0xFFFFFFFFu;
        return true;
      }
    }
    uint32_t rest = 0;
    if (leading_zeros > 0 && !ReadBits(leading_zeros, &rest)) {
      return false;
    }
    *out = ((1u << leading_zeros) - 1) + rest;
    return true;
  }

 private:
  const uint8_t* data_;
  size_t size_;
  size_t bit_ = 0;
};

bool ReadLeb128(const uint8_t* data,
                size_t size,
                size_t* offset,
                size_t* value) {
  uint64_t result = 0;
  int shift = 0;
  while (true) {
    if (*offset >= size || shift > 56) {
      return false;
    }
    const uint8_t byte = data[(*offset)++];
    result |= static_cast<uint64_t>(byte & 0x7F) << shift;
    if ((byte & 0x80) == 0) {
      break;
    }
    shift += 7;
  }
  *value = static_cast<size_t>(result);
  return true;
}

// Splits the OBU stream into OBU payloads. `data` is the output of WebRTC's AV1
// depacketizer, so every OBU carries an obu_size field.
bool ReadAv1Obu(const uint8_t* data,
                size_t size,
                size_t* offset,
                int* obu_type,
                const uint8_t** payload,
                size_t* payload_size) {
  if (*offset >= size) {
    return false;
  }
  const uint8_t header = data[*offset];
  if ((header & 0x80) != 0) {
    return false;  // obu_forbidden_bit
  }
  *obu_type = (header >> 3) & 0x0F;
  const bool has_extension = (header & 0x04) != 0;
  const bool has_size = (header & 0x02) != 0;
  size_t header_size = 1 + (has_extension ? 1 : 0);
  *offset += header_size;
  if (*offset > size) {
    return false;
  }
  if (has_size) {
    if (!ReadLeb128(data, size, offset, payload_size)) {
      return false;
    }
  } else {
    *payload_size = size - *offset;
  }
  if (*payload_size > size - *offset) {
    return false;
  }
  *payload = data + *offset;
  *offset += *payload_size;
  return true;
}

bool ParseAv1SequenceHeader(const uint8_t* data,
                            size_t size,
                            int* width,
                            int* height) {
  BitReader reader(data, size);
  uint32_t profile = 0;
  bool still_picture = false;
  bool reduced_still_picture_header = false;
  if (!reader.ReadBits(3, &profile) || !reader.ReadBit(&still_picture) ||
      !reader.ReadBit(&reduced_still_picture_header)) {
    return false;
  }

  bool decoder_model_info_present = false;
  int buffer_delay_length = 0;
  bool initial_display_delay_present = false;
  int operating_points = 1;
  if (!reduced_still_picture_header) {
    bool timing_info_present = false;
    if (!reader.ReadBit(&timing_info_present)) {
      return false;
    }
    if (timing_info_present) {
      uint32_t value = 0;
      if (!reader.ReadBits(32, &value) || !reader.ReadBits(32, &value)) {
        return false;
      }
      bool equal_picture_interval = false;
      if (!reader.ReadBit(&equal_picture_interval)) {
        return false;
      }
      if (equal_picture_interval && !reader.ReadUvlc(&value)) {
        return false;
      }
      bool decoder_model_info_present_flag = false;
      if (!reader.ReadBit(&decoder_model_info_present_flag)) {
        return false;
      }
      decoder_model_info_present = decoder_model_info_present_flag;
      if (decoder_model_info_present) {
        uint32_t length_minus_1 = 0;
        uint32_t value32 = 0;
        if (!reader.ReadBits(5, &length_minus_1)) {
          return false;
        }
        buffer_delay_length = static_cast<int>(length_minus_1) + 1;
        if (!reader.ReadBits(32, &value32)) {
          return false;
        }
        if (!reader.ReadBits(5, &length_minus_1) ||
            !reader.ReadBits(5, &length_minus_1)) {
          return false;
        }
      }
    }
    if (!reader.ReadBit(&initial_display_delay_present)) {
      return false;
    }
    uint32_t operating_points_minus_1 = 0;
    if (!reader.ReadBits(5, &operating_points_minus_1)) {
      return false;
    }
    operating_points = static_cast<int>(operating_points_minus_1) + 1;
    for (int i = 0; i < operating_points; ++i) {
      uint32_t value = 0;
      if (!reader.ReadBits(12, &value) || !reader.ReadBits(5, &value)) {
        return false;
      }
      if (value > 7) {
        bool tier = false;
        if (!reader.ReadBit(&tier)) {
          return false;
        }
      }
      if (decoder_model_info_present) {
        bool decoder_model_present = false;
        if (!reader.ReadBit(&decoder_model_present)) {
          return false;
        }
        if (decoder_model_present) {
          if (buffer_delay_length <= 0) {
            return false;
          }
          uint32_t value32 = 0;
          if (!reader.ReadBits(buffer_delay_length, &value32) ||
              !reader.ReadBits(buffer_delay_length, &value32)) {
            return false;
          }
          bool low_delay_mode = false;
          if (!reader.ReadBit(&low_delay_mode)) {
            return false;
          }
        }
      }
      if (initial_display_delay_present) {
        bool initial_display_delay_present_for_this_op = false;
        if (!reader.ReadBit(&initial_display_delay_present_for_this_op)) {
          return false;
        }
        if (initial_display_delay_present_for_this_op) {
          uint32_t delay = 0;
          if (!reader.ReadBits(4, &delay)) {
            return false;
          }
        }
      }
    }
  }

  uint32_t width_bits_minus_1 = 0;
  uint32_t height_bits_minus_1 = 0;
  uint32_t max_width_minus_1 = 0;
  uint32_t max_height_minus_1 = 0;
  if (!reader.ReadBits(4, &width_bits_minus_1) ||
      !reader.ReadBits(4, &height_bits_minus_1) ||
      !reader.ReadBits(static_cast<int>(width_bits_minus_1) + 1,
                       &max_width_minus_1) ||
      !reader.ReadBits(static_cast<int>(height_bits_minus_1) + 1,
                       &max_height_minus_1)) {
    return false;
  }
  *width = static_cast<int>(max_width_minus_1) + 1;
  *height = static_cast<int>(max_height_minus_1) + 1;
  return *width > 0 && *height > 0;
}

struct Av1FrameInfo {
  bool key_frame = false;
  int width = 0;
  int height = 0;
};

// Finds the first frame header in the OBU stream and reports whether it starts
// a key frame, and reads the resolution from a sequence header when the frame
// carries one. `width` and `height` are left at 0 when no sequence header is
// present.
bool InspectAv1Frame(const uint8_t* data, size_t size, Av1FrameInfo* info) {
  bool saw_frame_header = false;
  size_t offset = 0;
  while (offset < size) {
    int obu_type = 0;
    const uint8_t* payload = nullptr;
    size_t payload_size = 0;
    if (!ReadAv1Obu(data, size, &offset, &obu_type, &payload, &payload_size)) {
      return false;
    }
    if (obu_type == 1) {  // OBU_SEQUENCE_HEADER
      int width = 0;
      int height = 0;
      if (ParseAv1SequenceHeader(payload, payload_size, &width, &height)) {
        info->width = width;
        info->height = height;
      }
      continue;
    }
    if (saw_frame_header || (obu_type != 3 && obu_type != 6)) {
      // OBU_FRAME_HEADER or OBU_FRAME starts a coded frame.
      continue;
    }
    BitReader reader(payload, payload_size);
    bool show_existing_frame = false;
    uint32_t frame_type = 0xFF;
    if (!reader.ReadBit(&show_existing_frame)) {
      return false;
    }
    if (show_existing_frame) {
      info->key_frame = false;
      return true;
    }
    if (!reader.ReadBits(2, &frame_type)) {
      return false;
    }
    // frame_type 0 is KEY_FRAME.
    info->key_frame = frame_type == 0;
    saw_frame_header = true;
  }
  return saw_frame_header;
}

// --- Opus helpers ----------------------------------------------------------

// Samples of one Opus frame at 48 kHz, derived from the TOC configuration.
// Returns 0 for an unknown configuration.
int OpusFrameSamples(uint8_t config) {
  static constexpr int kSilk[4] = {480, 960, 1920, 2880};   // 10/20/40/60 ms
  static constexpr int kHybrid[2] = {480, 960};             // 10/20 ms
  static constexpr int kCelt[4] = {120, 240, 480, 960};     // 2.5/5/10/20 ms
  if (config < 12) {
    return kSilk[config & 3];
  }
  if (config < 16) {
    return kHybrid[config & 1];
  }
  return kCelt[config & 3];
}

// Duration of an Opus packet at 48 kHz, or 0 when it cannot be parsed.
int OpusPacketSamples(const uint8_t* data, size_t size) {
  if (data == nullptr || size == 0) {
    return 0;
  }
  const uint8_t toc = data[0];
  const int frame_samples = OpusFrameSamples(toc >> 3);
  if (frame_samples == 0) {
    return 0;
  }
  const uint8_t code = toc & 0x03;
  int frames = 1;
  if (code == 1 || code == 2) {
    frames = 2;
  } else if (code == 3) {
    if (size < 2) {
      return 0;
    }
    frames = data[1] & 0x3F;
    if (frames <= 0) {
      return 0;
    }
  }
  return frame_samples * frames;
}

// State shared by the receiver callbacks and the platform-thread API. The
// callbacks can run on the network thread, so every field is guarded by the
// mutex. Stop() detaches the sources before the relay is freed; a callback that
// already copied a source reference is harmless because it checks `stopped_`
// again before pushing a frame.
struct PendingVideoFrame {
  scoped_refptr<RTCVideoFrame> frame;
  uint32_t rtp_timestamp;
  uint64_t generation;
};

class RelaySink;

// libwebrtc.so calls this sink when the passthrough encoder needs a key
// frame. Only ref-counted interfaces may cross the library boundary: the
// plugin is built with the system libstdc++ while libwebrtc.so carries its
// own libc++, so a std::function built here would be destroyed and invoked
// with the wrong layout inside libwebrtc.so.
class RelayKeyFrameSink : public RTCKeyFrameRequestSink {
 public:
  explicit RelayKeyFrameSink(std::weak_ptr<RelaySink> sink)
      : sink_(std::move(sink)) {}

  void OnKeyFrameRequest() override;

 private:
  std::weak_ptr<RelaySink> sink_;
};

class RelaySink : public std::enable_shared_from_this<RelaySink> {
 public:
  RelaySink(const std::string& relay_id,
            scoped_refptr<RTCVideoSource> video_source,
            scoped_refptr<RTCAudioSource> audio_source,
            std::shared_ptr<EventChannelProxy> event_channel,
            TaskRunner* task_runner,
            std::function<void()> key_frame_requester)
      : relay_id_(relay_id),
        video_source_(std::move(video_source)),
        audio_source_(std::move(audio_source)),
        event_channel_(std::move(event_channel)),
        task_runner_(task_runner),
        key_frame_requester_(std::move(key_frame_requester)) {
    video_thread_ = std::thread([this]() { VideoLoop(); });
    if (audio_source_.get()) {
      audio_thread_ = std::thread([this]() { AudioLoop(); });
    }
  }

  ~RelaySink() {
    Stop(false);
    if (audio_thread_.joinable()) {
      audio_thread_.join();
    }
    if (video_thread_.joinable()) {
      video_thread_.join();
    }
  }

  void OnEncodedVideoFrame(const uint8_t* data,
                           size_t size,
                           RTCEncodedVideoCodec codec,
                           bool is_key_frame,
                           int width,
                           int height,
                           uint32_t rtp_timestamp) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      if (codec != RTCEncodedVideoCodec::kH264 &&
          codec != RTCEncodedVideoCodec::kAV1) {
        ++stats_.dropped;
        if (!logged_unsupported_codec_) {
          logged_unsupported_codec_ = true;
          std::cerr << "[encoded relay " << relay_id_
                    << "] dropping frames with an unsupported codec"
                    << std::endl;
        }
        return;
      }
      if (data == nullptr || size == 0) {
        ++stats_.dropped;
        return;
      }
    }

    if (codec == RTCEncodedVideoCodec::kAV1) {
      Av1FrameInfo info;
      if (InspectAv1Frame(data, size, &info)) {
        // The AV1 depacketizer derives the key frame flag from the aggregation
        // header only, so trust the bitstream when it says key frame.
        is_key_frame = is_key_frame || info.key_frame;
        if (info.width > 0 && info.height > 0) {
          width = info.width;
          height = info.height;
        }
      } else if (is_key_frame) {
        // A key frame without a readable sequence header cannot be relayed:
        // the passthrough encoder needs a resolution.
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.dropped;
        return;
      }
    }

    bool wait_for_stream_change = false;
    bool log_resolution_change = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      // Wait for a key frame, otherwise the receiver would start the relay in
      // the middle of a GOP. The check runs after the AV1 bitstream inspection
      // because the RTP metadata alone may mark an AV1 key frame as a delta.
      if (!seen_key_frame_ && !is_key_frame) {
        ++stats_.dropped;
        return;
      }
      if (width <= 0 || height <= 0) {
        // Only a frame that carries its own parameter set reports a resolution
        // in the RTP metadata (an H.264 SPS or an AV1 sequence header), so
        // every delta frame arrives with 0x0. The stream is forwarded
        // unchanged, so the size of the last relayed frame is the correct one;
        // without the fallback CreateEncoded() fails and every delta frame is
        // dropped.
        width = stats_.width;
        height = stats_.height;
      }
      if (relay_policy::ShouldWaitForKeyFrame(dropping_frames_, is_key_frame,
                                              width, height, stats_.width,
                                              stats_.height)) {
        // The sender switched its stream parameters: the parameter sets of the
        // new stream travel with the next key frame, so nothing from the new
        // stream can be relayed before it.
        dropping_frames_ = true;
        if (!logged_resolution_change_) {
          logged_resolution_change_ = true;
          log_resolution_change = true;
        }
        ++stats_.dropped;
        wait_for_stream_change = true;
      } else if (dropping_frames_ && is_key_frame) {
        dropping_frames_ = false;
        logged_resolution_change_ = false;
      }
    }
    if (wait_for_stream_change) {
      if (log_resolution_change) {
        std::cerr << "[encoded relay " << relay_id_
                  << "] stream parameters changed, dropping frames until the "
                     "next key frame"
                  << std::endl;
      }
      return;
    }

    scoped_refptr<RTCVideoFrame> frame = RTCVideoFrame::CreateEncoded(
        data, size, codec, width, height, is_key_frame,
        RTCVideoFrame::kVideoRotation_0, rtp_timestamp);
    if (!frame.get()) {
      if (!logged_create_failed_) {
        logged_create_failed_ = true;
        std::cerr << "[encoded relay " << relay_id_
                  << "] no resolution for an incoming frame, dropping frames "
                     "until the next key frame"
                  << std::endl;
      }
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.dropped;
      return;
    }
    frame->SetKeyFrameRequestCallback(
        new RefCountedObject<RelayKeyFrameSink>(weak_from_this()));

    const int frame_width = frame->width();
    const int frame_height = frame->height();
    bool send_first_key_frame = false;
    bool send_resolution = false;
    std::string codec_name;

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

      codec_name =
          codec == RTCEncodedVideoCodec::kAV1 ? "av1" : "h264";
      stats_.codec = codec_name;

      if (frame_width > 0 && frame_height > 0 &&
          (frame_width != stats_.width || frame_height != stats_.height)) {
        stats_.width = frame_width;
        stats_.height = frame_height;
        send_resolution = true;
      }
      video_frames_.push_back(
          PendingVideoFrame{frame, rtp_timestamp, video_generation_});
    }
    video_cv_.notify_one();

    if (send_first_key_frame) {
      EncodableMap event;
      event[EncodableValue("event")] = EncodableValue("firstKeyFrame");
      event[EncodableValue("codec")] = EncodableValue(codec_name);
      PostEvent(EncodableValue(event));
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
  }

  void OnEncodedAudioFrame(const uint8_t* data,
                           size_t size,
                           const char* mime_type) {
    if (audio_source_.get() == nullptr) {
      return;
    }

    const std::string mime = mime_type != nullptr ? Lowercase(mime_type) : "";
    const int duration_samples = OpusPacketSamples(data, size);
    if (mime != "audio/opus" || duration_samples <= 0) {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.audio_dropped;
      return;
    }

    const size_t units = static_cast<size_t>(duration_samples) /
                         passthrough_audio::kCarrierSamplesPer10Ms;
    const size_t chunks = passthrough_audio::CarrierTotalFor(size);
    if (units == 0 || units > 6 || chunks == 0 || chunks > units) {
      // The packet does not fit the carrier: 10 ms units have to match the
      // packet duration, and a unit holds at most kMaxPayloadSize bytes.
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.audio_dropped;
      if (!logged_large_audio_packet_) {
        logged_large_audio_packet_ = true;
        std::cerr << "[encoded relay " << relay_id_ << "] dropping a "
                  << size << " byte Opus packet with " << duration_samples
                  << " samples; it does not fit the audio carrier"
                  << std::endl;
      }
      return;
    }

    std::deque<std::vector<int16_t>> carriers;
    const uint8_t sequence = audio_sequence_++;
    for (size_t unit_index = 0; unit_index < units; ++unit_index) {
      std::vector<int16_t> unit(passthrough_audio::kCarrierSamplesPer10Ms, 0);
      if (unit_index < chunks) {
        const size_t offset = unit_index * passthrough_audio::kMaxPayloadSize;
        const size_t length =
            std::min(passthrough_audio::kMaxPayloadSize, size - offset);
        passthrough_audio::WriteCarrier(
            reinterpret_cast<uint8_t*>(unit.data()),
            passthrough_audio::kCarrierBytesPer10Ms, sequence,
            static_cast<uint8_t>(unit_index), static_cast<uint8_t>(chunks),
            data + offset, length);
      }
      carriers.push_back(std::move(unit));
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) {
      return;
    }
    ++stats_.audio_packets;
    constexpr size_t kMaxQueuedUnits = 100;  // one second of audio
    while (audio_units_.size() + carriers.size() > kMaxQueuedUnits &&
           !audio_units_.empty()) {
      audio_units_.pop_front();
      ++stats_.audio_dropped;
    }
    if (audio_units_.size() + carriers.size() > kMaxQueuedUnits) {
      ++stats_.audio_dropped;
      return;
    }
    for (std::vector<int16_t>& unit : carriers) {
      audio_units_.push_back(std::move(unit));
    }
  }

  void WaitForKeyFrame() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      seen_key_frame_ = false;
      dropping_frames_ = false;
      logged_resolution_change_ = false;
      ++video_generation_;
      video_frames_.clear();
    }
    video_cv_.notify_all();
  }

  void RequestKeyFrame() {
    std::function<void()> requester;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      requester = key_frame_requester_;
    }
    if (requester) {
      requester();
    }
  }

  void Stop(bool notify) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      stopped_ = true;
      video_source_ = nullptr;
      audio_source_ = nullptr;
      key_frame_requester_ = nullptr;
      video_frames_.clear();
      ++video_generation_;
      audio_units_.clear();
    }
    audio_cv_.notify_all();
    video_cv_.notify_all();

    if (notify) {
      PostEvent("ended");
    }

    if (audio_thread_.joinable() &&
        audio_thread_.get_id() != std::this_thread::get_id()) {
      audio_thread_.join();
    }
    if (video_thread_.joinable() &&
        video_thread_.get_id() != std::this_thread::get_id()) {
      video_thread_.join();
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
  void VideoLoop() {
    using Clock = std::chrono::steady_clock;
    Clock::time_point anchor_delivery;
    bool has_anchor = false;
    uint64_t cumulative_ticks = 0;
    uint32_t last_rtp = 0;
    uint64_t generation = 0;
    constexpr auto kMaxPacingLateness = std::chrono::milliseconds(5);

    while (true) {
      PendingVideoFrame pending;
      uint64_t next_cumulative_ticks = 0;
      bool rebase_after_delivery = false;
      Clock::time_point target;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
          if (stopped_) {
            return;
          }
          if (video_generation_ != generation) {
            generation = video_generation_;
            has_anchor = false;
            cumulative_ticks = 0;
            last_rtp = 0;
          }
          if (video_frames_.empty()) {
            video_cv_.wait(lock, [this]() {
              return stopped_ || !video_frames_.empty();
            });
            continue;
          }
          PendingVideoFrame& next = video_frames_.front();
          if (next.generation != generation) {
            video_frames_.pop_front();
            continue;
          }
          if (has_anchor) {
            const uint32_t delta_ticks =
                relay_policy::FrameIntervalTicks(last_rtp, next.rtp_timestamp);
            if (delta_ticks == 0) {
              rebase_after_delivery = true;
            } else {
              next_cumulative_ticks = cumulative_ticks + delta_ticks;
              target = anchor_delivery +
                       std::chrono::microseconds(
                           relay_policy::RtpTicksToMicros(
                               next_cumulative_ticks));
              if (Clock::now() < target) {
                video_cv_.wait_until(lock, target, [this, generation]() {
                  return stopped_ || video_generation_ != generation;
                });
                continue;
              }
            }
          }
          pending = std::move(next);
          video_frames_.pop_front();
          break;
        }
      }

      scoped_refptr<RTCVideoSource> source;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || pending.generation != video_generation_) {
          continue;
        }
        source = video_source_;
      }
      if (!source.get() || !pending.frame.get()) {
        continue;
      }
      const Clock::time_point delivery_time = Clock::now();
      source->OnCapturedFrame(pending.frame);
      if (!has_anchor || rebase_after_delivery) {
        anchor_delivery = delivery_time;
        cumulative_ticks = 0;
        last_rtp = pending.rtp_timestamp;
        has_anchor = true;
      } else {
        cumulative_ticks = next_cumulative_ticks;
        last_rtp = pending.rtp_timestamp;
        const auto lateness = delivery_time - target;
        if (lateness > kMaxPacingLateness) {
          // The thread woke late; shift the anchor so queued frames do not
          // catch up in a burst.
          anchor_delivery += lateness;
        }
      }
    }
  }

  void AudioLoop() {
    using Clock = std::chrono::steady_clock;
    auto next = Clock::now();
    while (true) {
      std::vector<int16_t> unit;
      scoped_refptr<RTCAudioSource> source;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        if (stopped_) {
          return;
        }
        if (!audio_units_.empty()) {
          unit = std::move(audio_units_.front());
          audio_units_.pop_front();
        }
        source = audio_source_;
      }

      if (!unit.empty() && source.get()) {
        source->CaptureFrame(
            unit.data(), 16,
            static_cast<int>(passthrough_audio::kCarrierSampleRateHz), 1,
            passthrough_audio::kCarrierSamplesPer10Ms);
      }
      // Push at most one carrier per 10 ms. When nothing arrived the send
      // stream keeps its timestamps, so the next packet resumes where the
      // relay stopped instead of compressing the timeline.
      next += std::chrono::milliseconds(10);
      const auto now = Clock::now();
      if (now > next + std::chrono::milliseconds(200)) {
        next = now;
      }
      std::unique_lock<std::mutex> lock(mutex_);
      audio_cv_.wait_until(lock, next, [this]() { return stopped_; });
      if (stopped_) {
        return;
      }
    }
  }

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

    // The callbacks usually run on the network thread. Post to the platform
    // thread explicitly instead of touching the event sink from there.
    if (task_runner) {
      task_runner->EnqueueTask([channel, event]() { channel->Success(event); });
    } else {
      channel->Success(event);
    }
  }

  const std::string relay_id_;
  scoped_refptr<RTCVideoSource> video_source_;
  scoped_refptr<RTCAudioSource> audio_source_;
  std::shared_ptr<EventChannelProxy> event_channel_;
  TaskRunner* task_runner_;
  std::function<void()> key_frame_requester_;

  std::mutex mutex_;
  std::condition_variable audio_cv_;
  std::thread audio_thread_;
  std::deque<std::vector<int16_t>> audio_units_;
  uint8_t audio_sequence_ = 0;
  std::condition_variable video_cv_;
  std::thread video_thread_;
  std::deque<PendingVideoFrame> video_frames_;
  uint64_t video_generation_ = 0;

  bool stopped_ = false;
  bool seen_key_frame_ = false;
  bool logged_unsupported_codec_ = false;
  bool logged_large_audio_packet_ = false;
  // Frames are skipped while the stream switched resolution without carrying
  // its parameter sets yet; cleared by the next key frame. Reported once per
  // episode so the drop counter can be read in the log.
  bool dropping_frames_ = false;
  bool logged_resolution_change_ = false;
  // Reported once when CreateEncoded() first refuses a frame, so a stream that
  // cannot be relayed at all is visible without one line per frame.
  bool logged_create_failed_ = false;
  RelayStats stats_;
};

void RelayKeyFrameSink::OnKeyFrameRequest() {
  if (auto relay = sink_.lock()) {
    relay->RequestKeyFrame();
  }
}

class EncodedRelayFrameObserver : public RTCEncodedVideoFrameObserver,
                                  public RTCEncodedAudioFrameObserver,
                                  public RefCountInterface {
 public:
  explicit EncodedRelayFrameObserver(std::shared_ptr<RelaySink> sink)
      : sink_(std::move(sink)) {}

  void OnEncodedVideoFrame(const uint8_t* data,
                           size_t size,
                           RTCEncodedVideoCodec codec,
                           bool is_key_frame,
                           int width,
                           int height,
                           uint32_t rtp_timestamp) override {
    sink_->OnEncodedVideoFrame(data, size, codec, is_key_frame, width, height,
                               rtp_timestamp);
  }

  void OnEncodedAudioFrame(const uint8_t* data,
                           size_t size,
                           const char* mime_type,
                           uint32_t rtp_timestamp) override {
    (void)rtp_timestamp;
    sink_->OnEncodedAudioFrame(data, size, mime_type);
  }

 private:
  std::shared_ptr<RelaySink> sink_;
};

}  // namespace

struct FlutterEncodedRelay::RelayState {
  std::string id;
  std::string peer_connection_id;
  scoped_refptr<RTCRtpReceiver> receiver;
  scoped_refptr<RTCRtpReceiver> audio_receiver;
  scoped_refptr<RTCVideoSource> source;
  scoped_refptr<RTCAudioSource> audio_source;
  scoped_refptr<EncodedRelayFrameObserver> observer;
  std::shared_ptr<RelaySink> sink;
  std::vector<scoped_refptr<RTCVideoTrack>> tracks;
  std::vector<scoped_refptr<RTCAudioTrack>> audio_tracks;
  // Whether the receiver also decodes the relayed frames for preview. Only
  // the platform thread reads and writes it; the effective switch lives
  // inside the receiver's frame transformer.
  bool preview_enabled = false;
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
    EncodedRelayGetStats(params, std::move(result));
  } else if (name == "encodedRelayRequestKeyFrame") {
    RequestKeyFrame(params, std::move(result));
  } else if (name == "encodedRelaySetPreviewEnabled") {
    SetPreviewEnabledMethod(params, std::move(result));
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
  const std::string audio_receiver_id = findString(params, "audioReceiverId");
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

  scoped_refptr<RTCRtpReceiver> audio_receiver;
  if (!audio_receiver_id.empty()) {
    audio_receiver = base_->GetRtpReceiverById(pc, audio_receiver_id);
    if (!audio_receiver.get()) {
      result->Error("createEncodedRelayFailed", "audio receiver is null");
      return;
    }
    if (audio_receiver->media_type() != RTCMediaType::AUDIO) {
      result->Error("createEncodedRelayFailed",
                    "audio receiver is not audio");
      return;
    }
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

  scoped_refptr<RTCAudioSource> audio_source;
  if (audio_receiver.get()) {
    audio_source = base_->factory_->CreateAudioSource(
        std::string("encoded_relay_audio_") + relay_id,
        RTCAudioSource::SourceType::kCustom);
    if (!audio_source.get()) {
      result->Error("createEncodedRelayFailed",
                    "failed to create the relay audio source");
      return;
    }
  }

  std::shared_ptr<RelaySink> sink = std::make_shared<RelaySink>(
      relay_id, source, audio_source, event_channel, base_->task_runner_,
      [receiver]() { receiver->RequestKeyFrame(); });
  scoped_refptr<EncodedRelayFrameObserver> observer(
      new RefCountedObject<EncodedRelayFrameObserver>(sink));

  auto state = std::make_shared<RelayState>();
  state->id = relay_id;
  state->peer_connection_id = peer_connection_id;
  state->receiver = receiver;
  state->audio_receiver = audio_receiver;
  state->source = source;
  state->audio_source = audio_source;
  state->observer = observer;
  state->sink = sink;

  bool preview_enabled = false;
  auto preview_it = params.find(EncodableValue("previewEnabled"));
  if (preview_it != params.end() && TypeIs<bool>(preview_it->second)) {
    preview_enabled = GetValue<bool>(preview_it->second);
  }
  state->preview_enabled = preview_enabled;
  // Set the flag before the observer exists so that creating the receiver's
  // frame transformer picks it up.
  if (preview_enabled) {
    receiver->SetEncodedVideoFrameDecodingEnabled(true);
  }

  receiver->SetEncodedVideoFrameObserver(observer.get());
  if (preview_enabled) {
    // The decoder starts at a key frame. Best effort: OBS ignores PLI but
    // emits a key frame every one to two seconds.
    receiver->RequestKeyFrame();
  }
  if (audio_receiver.get()) {
    audio_receiver->SetEncodedAudioFrameObserver(observer.get());
  }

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

void FlutterEncodedRelay::EncodedRelayGetStats(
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
  response[EncodableValue("codec")] = EncodableValue(stats.codec);
  response[EncodableValue("audioPackets")] =
      EncodableValue(stats.audio_packets);
  response[EncodableValue("audioDropped")] =
      EncodableValue(stats.audio_dropped);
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

void FlutterEncodedRelay::SetPreviewEnabledMethod(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  auto enabled_it = params.find(EncodableValue("enabled"));
  if (enabled_it == params.end() || !TypeIs<bool>(enabled_it->second)) {
    result->Error("encodedRelaySetPreviewEnabledFailed",
                  "enabled must be a bool");
    return;
  }
  const bool enabled = GetValue<bool>(enabled_it->second);

  const std::string relay_id = findString(params, "relayId");
  scoped_refptr<RTCRtpReceiver> receiver;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it != relays_.end()) {
      receiver = it->second->receiver;
      it->second->preview_enabled = enabled;
    }
  }
  if (!receiver.get()) {
    result->Error("encodedRelaySetPreviewEnabledFailed", "relay is null");
    return;
  }
  receiver->SetEncodedVideoFrameDecodingEnabled(enabled);
  if (enabled) {
    // Resume at a key frame. Best effort: OBS ignores PLI but emits a key
    // frame every one to two seconds, so a freshly enabled preview may take
    // a moment and can briefly look broken until one arrives.
    receiver->RequestKeyFrame();
  }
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
  const bool wants_audio = WantsAudio(constraints);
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
  scoped_refptr<RTCAudioSource> audio_source;
  std::shared_ptr<RelayState> state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it != relays_.end()) {
      state = it->second;
      source = state->source;
      audio_source = state->audio_source;
    }
  }
  if (!state || !source.get()) {
    result->Error("GetDisplayMediaFailed", "relay not found");
    return;
  }
  if (wants_audio && !audio_source.get()) {
    std::cerr << "[encoded relay " << relay_id
              << "] the relay has no audio receiver; returning video only"
              << std::endl;
  }

  // A new track starts without the frames already sent to older tracks, so
  // wait for the next key frame before relaying deltas to it and ask the
  // sender for one.
  if (state->sink) {
    state->sink->WaitForKeyFrame();
  }
  if (state->receiver.get()) {
    state->receiver->RequestKeyFrame();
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

  scoped_refptr<RTCAudioTrack> audio_track;
  if (wants_audio && audio_source.get()) {
    audio_track = base_->factory_->CreateAudioTrack(
        audio_source, base_->GenerateUUID().c_str());
    if (!audio_track.get()) {
      std::cerr << "[encoded relay " << relay_id
                << "] failed to create the relay audio track" << std::endl;
    }
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it == relays_.end() || it->second != state) {
      result->Error("GetDisplayMediaFailed", "relay ended");
      return;
    }
    it->second->tracks.push_back(track);
    if (audio_track.get()) {
      it->second->audio_tracks.push_back(audio_track);
    }
  }

  stream->AddTrack(track);
  base_->local_tracks_[track->id().std_string()] = track;

  EncodableMap info;
  info[EncodableValue("id")] = EncodableValue(track->id().std_string());
  info[EncodableValue("label")] = EncodableValue(track->id().std_string());
  info[EncodableValue("kind")] = EncodableValue(track->kind().std_string());
  info[EncodableValue("enabled")] = EncodableValue(track->enabled());
  EncodableMap audio_info;
  if (audio_track.get()) {
    stream->AddTrack(audio_track);
    base_->local_tracks_[audio_track->id().std_string()] = audio_track;
    audio_info[EncodableValue("id")] =
        EncodableValue(audio_track->id().std_string());
    audio_info[EncodableValue("label")] =
        EncodableValue(audio_track->id().std_string());
    audio_info[EncodableValue("kind")] =
        EncodableValue(audio_track->kind().std_string());
    audio_info[EncodableValue("enabled")] =
        EncodableValue(audio_track->enabled());
  }

  EncodableList video_tracks;
  video_tracks.push_back(EncodableValue(info));
  EncodableList audio_tracks;
  if (!audio_info.empty()) {
    audio_tracks.push_back(EncodableValue(audio_info));
  }

  EncodableMap response;
  response[EncodableValue("streamId")] = EncodableValue(stream_id);
  response[EncodableValue("audioTracks")] = EncodableValue(audio_tracks);
  response[EncodableValue("videoTracks")] = EncodableValue(video_tracks);
  base_->local_streams_[stream_id] = stream;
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
  // Clear the preview flag first so no frame is decoded after detach.
  if (state->receiver.get()) {
    state->receiver->SetEncodedVideoFrameDecodingEnabled(false);
    state->receiver->SetEncodedVideoFrameObserver(nullptr);
  }
  if (state->audio_receiver.get()) {
    state->audio_receiver->SetEncodedAudioFrameObserver(nullptr);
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
    for (const scoped_refptr<RTCAudioTrack>& track : state->audio_tracks) {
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
  state->audio_tracks.clear();
  state->observer = nullptr;
  state->source = nullptr;
  state->audio_source = nullptr;
  state->receiver = nullptr;
  state->audio_receiver = nullptr;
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
