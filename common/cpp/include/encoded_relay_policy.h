#ifndef FLUTTER_ENCODED_RELAY_POLICY_HXX
#define FLUTTER_ENCODED_RELAY_POLICY_HXX

// Frame-forwarding decisions of the encoded relay that are worth keeping free
// of libwebrtc and Flutter types so they can be unit tested on their own.

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace flutter_webrtc_plugin {
namespace relay_policy {

// Decides whether an incoming encoded video frame has to wait for a key frame
// before it can be relayed.
//
// The relay rewrites only the frame metadata, so the bitstream it forwards has
// to stay consistent with the resolution recorded on the frame: an H.264 delta
// frame is decoded against the parameter sets of the key frame it belongs to,
// and an AV1 OBU picture inherits the sequence header the same way. Once the
// sender switches its stream parameters (OBS changing its output resolution),
// frames from the new stream can only be forwarded together with the parameter
// sets that describe them, which arrive with the next key frame.
//
// `width`/`height` are what the frame itself reports; only frames carrying
// their own parameter set report one, so most delta frames arrive as 0x0.
// `known_width`/`known_height` are the values of the last frame that was
// relayed. `dropping` is the state left by the previous frame.
//
// Key frames always end the wait: they carry (or define the start of) the new
// parameter set, even when their own size cannot be read back out of the
// bitstream.
inline bool ShouldWaitForKeyFrame(bool dropping,
                                  bool is_key_frame,
                                  int width,
                                  int height,
                                  int known_width,
                                  int known_height) {
  if (is_key_frame) return false;
  if (dropping) return true;
  const bool known = known_width > 0 && known_height > 0;
  if (width > 0 && height > 0 && known &&
      (width != known_width || height != known_height)) {
    return true;
  }
  return false;
}

// Returns the 90 kHz ticks to advance the video pacer between two RTP
// timestamps. The subtraction is wrap-safe. Same or very small forward deltas
// map to 1 ms so repeated frames do not burst; a backward/out-of-order
// timestamp maps to 0 so the caller can rebase the timeline; very large
// forward jumps are clamped to 1 s.
inline uint32_t FrameIntervalTicks(uint32_t previous_rtp_timestamp,
                                   uint32_t next_rtp_timestamp) {
  const uint32_t delta = next_rtp_timestamp - previous_rtp_timestamp;
  if (delta > 0x80000000u) {
    return 0;
  }
  if (delta < 90u) {
    return 90u;
  }
  if (delta > 90000u) {
    return 90000u;
  }
  return delta;
}

// Scales a frame interval down smoothly when frames have queued up behind
// the video pacer so temporary bursts drain without jumping straight to
// back-to-back delivery. The result is clamped to at least 90 ticks (1 ms
// in 90 kHz units) so frames never collapse into the same millisecond.
inline uint32_t PacedFrameIntervalTicks(uint32_t interval_ticks,
                                        size_t queued_frames) {
  if (interval_ticks == 0) {
    return 0;
  }
  if (queued_frames <= 2) {
    return interval_ticks;
  }
  uint32_t scaled = interval_ticks;
  if (queued_frames <= 6) {
    scaled = static_cast<uint32_t>(
        (static_cast<uint64_t>(interval_ticks) * 85u) / 100u);
  } else if (queued_frames <= 15) {
    scaled = static_cast<uint32_t>(
        (static_cast<uint64_t>(interval_ticks) * 70u) / 100u);
  } else {
    scaled = static_cast<uint32_t>(
        (static_cast<uint64_t>(interval_ticks) * 50u) / 100u);
  }
  return scaled < 90u ? 90u : scaled;
}

// Converts a cumulative number of 90 kHz RTP ticks to microseconds, rounded to
// the nearest microsecond. Pacing from a cumulative tick total avoids the drift
// of rounding every frame interval separately.
inline int64_t RtpTicksToMicros(uint64_t ticks) {
  return static_cast<int64_t>((ticks * 1000u + 45u) / 90u);
}

// AV1 OBU type values (AV1 spec section 6.2.2).
constexpr int kAv1ObuSequenceHeader = 1;
constexpr int kAv1ObuTemporalDelimiter = 2;
constexpr int kAv1ObuFrameHeader = 3;
constexpr int kAv1ObuMetadata = 5;
constexpr int kAv1ObuFrame = 6;
constexpr int kAv1ObuTileList = 8;
constexpr int kAv1ObuPadding = 15;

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

inline bool ReadLeb128(const uint8_t* data,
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

inline void WriteLeb128(size_t value, std::vector<uint8_t>* out) {
  do {
    uint8_t byte = static_cast<uint8_t>(value & 0x7F);
    value >>= 7;
    if (value != 0) {
      byte |= 0x80;
    }
    out->push_back(byte);
  } while (value != 0);
}

// Splits the OBU stream into OBU payloads. `data` is normally the output of
// WebRTC's AV1 depacketizer, where every OBU carries an obu_size field, though
// a trailing OBU without obu_has_size_field is also accepted.
inline bool ReadAv1Obu(const uint8_t* data,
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
  const size_t header_size = 1 + (has_extension ? 1 : 0);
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

inline bool ParseAv1SequenceHeader(const uint8_t* data,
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

struct Av1ObuFilterResult {
  bool parse_ok = false;
  bool key_frame = false;
  bool has_frame_obu = false;
  bool has_sequence_header = false;
  bool has_show_existing_frame = false;
  int width = 0;
  int height = 0;
  int total_obus = 0;
  int kept_obus = 0;
  int skipped_non_rtp_obus = 0;
  uint16_t obu_types_mask = 0;
};

// Inspects an AV1 Temporal Unit OBU stream, strips OBUs that must not be
// transmitted over RTP (OBU_TEMPORAL_DELIMITER, OBU_TILE_LIST, OBU_PADDING),
// and ensures any OBU_SEQUENCE_HEADER precedes other OBUs so WebRTC's
// RtpPacketizerAv1 sets the N bit properly on key frames.
inline bool FilterAndInspectAv1TemporalUnit(const uint8_t* data,
                                            size_t size,
                                            std::vector<uint8_t>* filtered_out,
                                            Av1ObuFilterResult* result) {
  if (filtered_out) {
    filtered_out->clear();
  }
  Av1ObuFilterResult local;
  if (data == nullptr || size == 0) {
    if (result) {
      *result = local;
    }
    return false;
  }

  struct ObuSlice {
    size_t start;
    size_t end;
    int obu_type;
    const uint8_t* payload;
    size_t payload_size;
  };
  std::vector<ObuSlice> kept;
  bool saw_frame_header = false;
  size_t offset = 0;
  while (offset < size) {
    const size_t obu_start = offset;
    int obu_type = 0;
    const uint8_t* payload = nullptr;
    size_t payload_size = 0;
    if (!ReadAv1Obu(data, size, &offset, &obu_type, &payload, &payload_size)) {
      if (result) {
        *result = local;
      }
      return false;
    }
    ++local.total_obus;
    if (obu_type >= 0 && obu_type < 16) {
      local.obu_types_mask |= static_cast<uint16_t>(1u << obu_type);
    }

    if (obu_type == kAv1ObuTemporalDelimiter || obu_type == kAv1ObuTileList ||
        obu_type == kAv1ObuPadding) {
      ++local.skipped_non_rtp_obus;
      continue;
    }

    kept.push_back(ObuSlice{obu_start, offset, obu_type, payload, payload_size});

    if (obu_type == kAv1ObuSequenceHeader) {
      local.has_sequence_header = true;
      int width = 0;
      int height = 0;
      if (ParseAv1SequenceHeader(payload, payload_size, &width, &height)) {
        local.width = width;
        local.height = height;
      }
      continue;
    }

    if (obu_type == kAv1ObuFrameHeader || obu_type == kAv1ObuFrame) {
      local.has_frame_obu = true;
      if (!saw_frame_header) {
        BitReader reader(payload, payload_size);
        bool show_existing_frame = false;
        if (!reader.ReadBit(&show_existing_frame)) {
          if (result) {
            *result = local;
          }
          return false;
        }
        if (show_existing_frame) {
          local.has_show_existing_frame = true;
          local.key_frame = false;
        } else {
          uint32_t frame_type = 0xFF;
          if (!reader.ReadBits(2, &frame_type)) {
            if (result) {
              *result = local;
            }
            return false;
          }
          // frame_type 0 is KEY_FRAME.
          local.key_frame = (frame_type == 0);
        }
        saw_frame_header = true;
      }
    }
  }

  local.parse_ok = true;
  local.kept_obus = static_cast<int>(kept.size());

  if (filtered_out && !kept.empty()) {
    auto append_obu = [data, filtered_out](const ObuSlice& slice) {
      const uint8_t header = data[slice.start];
      const bool has_size = (header & 0x02) != 0;
      if (has_size) {
        filtered_out->insert(filtered_out->end(), data + slice.start,
                             data + slice.end);
      } else {
        const bool has_extension = (header & 0x04) != 0;
        filtered_out->push_back(static_cast<uint8_t>(header | 0x02));
        if (has_extension) {
          filtered_out->push_back(data[slice.start + 1]);
        }
        WriteLeb128(slice.payload_size, filtered_out);
        filtered_out->insert(filtered_out->end(), slice.payload,
                             slice.payload + slice.payload_size);
      }
    };

    filtered_out->reserve(size);
    const bool reorder_seq_header =
        local.has_sequence_header && kept[0].obu_type != kAv1ObuSequenceHeader;
    if (reorder_seq_header) {
      for (const ObuSlice& slice : kept) {
        if (slice.obu_type == kAv1ObuSequenceHeader) {
          append_obu(slice);
        }
      }
      for (const ObuSlice& slice : kept) {
        if (slice.obu_type != kAv1ObuSequenceHeader) {
          append_obu(slice);
        }
      }
    } else {
      for (const ObuSlice& slice : kept) {
        append_obu(slice);
      }
    }
  }

  if (result) {
    *result = local;
  }
  return true;
}

constexpr size_t kMaxAv1TemporalUnitBytes = 8 * 1024 * 1024;
constexpr size_t kMaxAv1FragmentsPerTu = 64;

struct Av1TemporalUnit {
  std::vector<uint8_t> data;
  bool is_key_frame = false;
  int width = 0;
  int height = 0;
  uint32_t rtp_timestamp = 0;
  size_t fragment_count = 0;
};

// Appends an AV1 fragment to `out`, ensuring every valid OBU carries
// `obu_has_size_field = 1` so concatenating multiple fragments of the same
// Temporal Unit cannot cause an unsized OBU to swallow subsequent fragments.
// Malformed fragments are appended verbatim so FilterAndInspectAv1TemporalUnit
// reports `parse_ok = false`. Returns false if appending would exceed
// `max_total_bytes`.
inline bool AppendAv1FragmentWithSizes(const uint8_t* data,
                                       size_t size,
                                       size_t max_total_bytes,
                                       std::vector<uint8_t>* out) {
  if (size > max_total_bytes - out->size()) {
    return false;
  }

  bool needs_rewrite = false;
  bool valid = true;
  size_t offset = 0;
  while (offset < size) {
    const uint8_t header = data[offset];
    if ((header & 0x02) == 0) {
      needs_rewrite = true;
    }
    int obu_type = 0;
    const uint8_t* payload = nullptr;
    size_t payload_size = 0;
    if (!ReadAv1Obu(data, size, &offset, &obu_type, &payload, &payload_size)) {
      valid = false;
      break;
    }
  }

  if (!valid || !needs_rewrite) {
    out->insert(out->end(), data, data + size);
    return true;
  }

  std::vector<uint8_t> normalized;
  normalized.reserve(size + 8);
  offset = 0;
  while (offset < size) {
    const size_t obu_start = offset;
    int obu_type = 0;
    const uint8_t* payload = nullptr;
    size_t payload_size = 0;
    if (!ReadAv1Obu(data, size, &offset, &obu_type, &payload, &payload_size)) {
      out->insert(out->end(), data, data + size);
      return true;
    }
    const uint8_t header = data[obu_start];
    if ((header & 0x02) != 0) {
      normalized.insert(normalized.end(), data + obu_start, data + offset);
    } else {
      const bool has_extension = (header & 0x04) != 0;
      normalized.push_back(static_cast<uint8_t>(header | 0x02));
      if (has_extension) {
        normalized.push_back(data[obu_start + 1]);
      }
      WriteLeb128(payload_size, &normalized);
      normalized.insert(normalized.end(), payload, payload + payload_size);
    }
  }

  if (normalized.size() > max_total_bytes - out->size()) {
    return false;
  }
  out->insert(out->end(), normalized.begin(), normalized.end());
  return true;
}

// Reassembles consecutive AV1 OBU fragments that share the same RTP timestamp
// into a single Temporal Unit. Some WHIP senders (e.g. OBS via libdatachannel)
// packetize each OBU independently with Z=0, Y=0, which causes WebRTC's AV1
// depacketizer to emit multiple RtpFrameObjects with the same RTP timestamp.
class Av1TemporalUnitAssembler {
 public:
  bool Push(const uint8_t* data,
            size_t size,
            bool is_key_frame,
            int width,
            int height,
            uint32_t rtp_timestamp,
            Av1TemporalUnit* out_completed,
            bool* out_overflow = nullptr) {
    last_overflow_ = false;
    if (out_overflow) {
      *out_overflow = false;
    }
    if (data == nullptr || size == 0) {
      return false;
    }

    if (has_overflowed_rtp_) {
      if (rtp_timestamp == overflowed_rtp_timestamp_) {
        last_overflow_ = true;
        if (out_overflow) {
          *out_overflow = true;
        }
        return false;
      }
      has_overflowed_rtp_ = false;
    }

    if (has_pending_ && rtp_timestamp == pending_.rtp_timestamp) {
      if (pending_.fragment_count >= kMaxAv1FragmentsPerTu ||
          !AppendAv1FragmentWithSizes(data, size, kMaxAv1TemporalUnitBytes,
                                      &pending_.data)) {
        pending_ = Av1TemporalUnit{};
        has_pending_ = false;
        has_overflowed_rtp_ = true;
        overflowed_rtp_timestamp_ = rtp_timestamp;
        last_overflow_ = true;
        if (out_overflow) {
          *out_overflow = true;
        }
        return false;
      }
      pending_.is_key_frame = pending_.is_key_frame || is_key_frame;
      if (width > 0 && height > 0) {
        pending_.width = width;
        pending_.height = height;
      }
      ++pending_.fragment_count;
      return false;
    }

    bool emitted = false;
    if (has_pending_) {
      if (out_completed) {
        *out_completed = std::move(pending_);
      }
      pending_ = Av1TemporalUnit{};
      has_pending_ = false;
      emitted = true;
    }

    Av1TemporalUnit next;
    if (!AppendAv1FragmentWithSizes(data, size, kMaxAv1TemporalUnitBytes,
                                    &next.data)) {
      has_overflowed_rtp_ = true;
      overflowed_rtp_timestamp_ = rtp_timestamp;
      last_overflow_ = true;
      if (out_overflow) {
        *out_overflow = true;
      }
      return emitted;
    }

    next.is_key_frame = is_key_frame;
    next.width = width;
    next.height = height;
    next.rtp_timestamp = rtp_timestamp;
    next.fragment_count = 1;
    pending_ = std::move(next);
    has_pending_ = true;
    return emitted;
  }

  void Reset() {
    pending_ = Av1TemporalUnit{};
    has_pending_ = false;
    has_overflowed_rtp_ = false;
    overflowed_rtp_timestamp_ = 0;
  }

  bool has_pending() const { return has_pending_; }
  bool last_overflow() const { return last_overflow_; }

 private:
  Av1TemporalUnit pending_;
  bool has_pending_ = false;
  bool has_overflowed_rtp_ = false;
  uint32_t overflowed_rtp_timestamp_ = 0;
  bool last_overflow_ = false;
};

}  // namespace relay_policy
}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_ENCODED_RELAY_POLICY_HXX
