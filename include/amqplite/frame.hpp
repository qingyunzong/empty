#ifndef AMQPLITE_FRAME_HPP
#define AMQPLITE_FRAME_HPP

#include <initializer_list>
#include <map>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "amqplite/types.hpp"

namespace amqplite {

inline constexpr uint8_t kFrameMethod = 1;
inline constexpr uint8_t kFrameHeader = 2;
inline constexpr uint8_t kFrameBody = 3;
inline constexpr uint8_t kFrameHeartbeat = 8;
inline constexpr uint8_t kFrameEnd = 0xCE;
inline constexpr uint32_t kDefaultFrameMax = 131072;
inline constexpr uint32_t kMinFrameMax = 4096;

// AMQP class ids we care about.
inline constexpr uint16_t kClassBasic = 60;

// Basic method ids.
inline constexpr uint16_t kBasicQos = 10;
inline constexpr uint16_t kBasicConsume = 20;
inline constexpr uint16_t kBasicCancel = 30;
inline constexpr uint16_t kBasicPublish = 40;
inline constexpr uint16_t kBasicReturn = 50;
inline constexpr uint16_t kBasicDeliver = 60;
inline constexpr uint16_t kBasicGet = 70;
inline constexpr uint16_t kBasicAck = 80;
inline constexpr uint16_t kBasicReject = 90;
inline constexpr uint16_t kBasicNack = 120;

// Big-endian primitive writer.
class ByteWriter {
public:
    explicit ByteWriter(std::vector<uint8_t>& out) : out_(out) {}

    void u8(uint8_t v) { out_.push_back(v); }
    void u16(uint16_t v) {
        out_.push_back(static_cast<uint8_t>(v >> 8));
        out_.push_back(static_cast<uint8_t>(v));
    }
    void u32(uint32_t v) {
        out_.push_back(static_cast<uint8_t>(v >> 24));
        out_.push_back(static_cast<uint8_t>(v >> 16));
        out_.push_back(static_cast<uint8_t>(v >> 8));
        out_.push_back(static_cast<uint8_t>(v));
    }
    void u64(uint64_t v) {
        for (int shift = 56; shift >= 0; shift -= 8) {
            out_.push_back(static_cast<uint8_t>(v >> shift));
        }
    }
    void raw(const uint8_t* data, std::size_t n) {
        out_.insert(out_.end(), data, data + n);
    }
    void str(const std::string& s) {
        u8(static_cast<uint8_t>(s.size()));
        raw(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
    void longstr(const std::string& s) {
        u32(static_cast<uint32_t>(s.size()));
        raw(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
    // Pack up to 8 booleans into one octet, first argument in the high bit.
    void bits8(std::initializer_list<bool> flags) {
        uint8_t octet = 0;
        int bit = 7;
        for (bool f : flags) {
            if (f) octet |= static_cast<uint8_t>(1u << bit);
            --bit;
        }
        u8(octet);
    }

private:
    std::vector<uint8_t>& out_;
};

// Big-endian primitive reader over a bounded byte span.
class ByteReader {
public:
    ByteReader(const uint8_t* data, std::size_t size)
        : data_(data), size_(size), pos_(0) {}

    bool ok() const { return pos_ <= size_; }
    std::size_t remaining() const { return size_ - pos_; }
    std::size_t position() const { return pos_; }

    bool u8(uint8_t& v) {
        if (pos_ + 1 > size_) return false;
        v = data_[pos_++];
        return true;
    }
    bool u16(uint16_t& v) {
        if (pos_ + 2 > size_) return false;
        v = static_cast<uint16_t>(static_cast<uint16_t>(data_[pos_]) << 8 |
                                  data_[pos_ + 1]);
        pos_ += 2;
        return true;
    }
    bool u32(uint32_t& v) {
        if (pos_ + 4 > size_) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            v = (v << 8) | data_[pos_ + static_cast<std::size_t>(i)];
        }
        pos_ += 4;
        return true;
    }
    bool u64(uint64_t& v) {
        if (pos_ + 8 > size_) return false;
        v = 0;
        for (int i = 0; i < 8; ++i) {
            v = (v << 8) | data_[pos_ + static_cast<std::size_t>(i)];
        }
        pos_ += 8;
        return true;
    }
    bool str(std::string& v) {
        uint8_t n;
        if (!u8(n)) return false;
        if (pos_ + n > size_) return false;
        v.assign(reinterpret_cast<const char*>(data_ + pos_), n);
        pos_ += n;
        return true;
    }
    bool longstr(std::string& v) {
        uint32_t n;
        if (!u32(n)) return false;
        if (pos_ + n > size_) return false;
        v.assign(reinterpret_cast<const char*>(data_ + pos_), n);
        pos_ += n;
        return true;
    }
    bool bits8(uint8_t& v) { return u8(v); }

    const uint8_t* take(std::size_t n) {
        if (pos_ + n > size_) return nullptr;
        const uint8_t* p = data_ + pos_;
        pos_ += n;
        return p;
    }

private:
    const uint8_t* data_;
    std::size_t size_;
    std::size_t pos_;
};

// AMQP 0-9-1 field table / field array wire encoding.
void encode_table(ByteWriter& w, const FieldTable& table);
bool decode_table(ByteReader& r, FieldTable& table);

struct Frame {
    uint8_t type = 0;
    uint16_t channel = 0;
    std::vector<uint8_t> payload;
};

// Encodes complete frames (header + payload + 0xCE end marker).
class FrameWriter {
public:
    explicit FrameWriter(uint32_t frame_max = kDefaultFrameMax)
        : frame_max_(frame_max) {}

    uint32_t frame_max() const { return frame_max_; }

    Error write_frame(uint8_t type, uint16_t channel,
                      const std::vector<uint8_t>& payload,
                      std::vector<uint8_t>& out) const;
    Error write_heartbeat(std::vector<uint8_t>& out) const;
    Error write_method(uint16_t channel, const std::vector<uint8_t>& payload,
                       std::vector<uint8_t>& out) const {
        return write_frame(kFrameMethod, channel, payload, out);
    }

    // Basic.Publish method payload (class-id 60, method-id 40).
    static std::vector<uint8_t> encode_basic_publish(
        uint16_t reserved, const std::string& exchange,
        const std::string& routing_key, bool mandatory, bool immediate);

private:
    uint32_t frame_max_;
};

// Streaming, zero-copy-ish frame reassembler. Feed arbitrary byte chunks;
// whole frames are emitted once their last byte arrives.
class FrameStreamReader {
public:
    explicit FrameStreamReader(uint32_t frame_max = kDefaultFrameMax)
        : frame_max_(frame_max) {}

    void reset();
    // Consumes as many complete frames as the buffer contains.
    Error feed(const uint8_t* data, std::size_t size,
               std::vector<Frame>& out_frames);

private:
    enum class State : uint8_t { kHeader, kPayload, kEnd };

    uint32_t frame_max_;
    State state_ = State::kHeader;
    std::vector<uint8_t> header_buf_;
    Frame current_;
    std::size_t payload_need_ = 0;
};

// Basic content properties (content header frame payload minus the fixed
// class/weight/body-size prefix).
struct BasicProperties {
    std::string content_type;
    std::string content_encoding;
    FieldTablePtr headers;
    uint8_t delivery_mode = 0;   // 1 transient, 2 persistent
    uint8_t priority = 0;
    std::string correlation_id;
    std::string reply_to;
    std::string expiration;       // per-message TTL in milliseconds
    std::string message_id;
    uint64_t timestamp = 0;
    std::string type;
    std::string user_id;
    std::string app_id;

    uint16_t presence_flags() const;
};

struct ContentHeader {
    uint16_t class_id = 0;
    uint16_t weight = 0;
    uint64_t body_size = 0;
    BasicProperties properties;
};

bool encode_content_header_payload(const ContentHeader& h,
                                   std::vector<uint8_t>& out);
bool decode_content_header_payload(const uint8_t* data, std::size_t size,
                                   ContentHeader& h);

struct BasicPublishMethod {
    uint16_t reserved1 = 0;
    std::string exchange;
    std::string routing_key;
    bool mandatory = false;
    bool immediate = false;
};

bool decode_basic_publish(const Frame& f, BasicPublishMethod& out);

struct AssembledMessage {
    uint16_t channel = 0;
    BasicPublishMethod publish;
    ContentHeader header;
    std::vector<uint8_t> body;
};

struct ChannelEvent {
    enum class Kind : uint8_t {
        kAssembled,
        kMethod,
        kHeartbeat,
    } kind = Kind::kMethod;
    uint16_t channel = 0;
    AssembledMessage message;  // valid for kAssembled
    Frame frame;               // valid for kMethod
};

// Per-channel state machine over decoded frames. Strictly enforces the
// Basic.Publish sequence: method -> content header -> zero/more body.
class FrameAssembler {
public:
    explicit FrameAssembler(uint32_t frame_max = kDefaultFrameMax)
        : frame_max_(frame_max) {}

    void reset();
    Error feed_bytes(const uint8_t* data, std::size_t size,
                     std::vector<ChannelEvent>& events);
    Error feed_frame(const Frame& frame, std::vector<ChannelEvent>& events);

private:
    struct ChannelState {
        enum class Phase : uint8_t { kIdle, kAwaitHeader, kAwaitBody };
        Phase phase = Phase::kIdle;
        AssembledMessage partial;
        uint64_t body_received = 0;
    };

    ChannelState& channel(uint16_t id);
    Error handle_method(const Frame& frame,
                        std::vector<ChannelEvent>& events);
    Error handle_header(const Frame& frame,
                        std::vector<ChannelEvent>& events);
    Error handle_body(const Frame& frame,
                      std::vector<ChannelEvent>& events);

    uint32_t frame_max_;
    FrameStreamReader reader_;
    std::map<uint16_t, ChannelState> channels_;
};

}  // namespace amqplite

#endif  // AMQPLITE_FRAME_HPP
