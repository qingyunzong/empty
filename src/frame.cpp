#include "amqplite/frame.hpp"

#include <algorithm>
#include <cstring>

namespace amqplite {

namespace {

constexpr uint8_t kTagBool = 't';
constexpr uint8_t kTagSignedInt8 = 'b';
constexpr uint8_t kTagUnsignedInt8 = 'B';
constexpr uint8_t kTagSignedInt16 = 's';
constexpr uint8_t kTagUnsignedInt16 = 'u';
constexpr uint8_t kTagSignedInt32 = 'I';
constexpr uint8_t kTagUnsignedInt32 = 'i';
constexpr uint8_t kTagSignedInt64 = 'l';
constexpr uint8_t kTagUnsignedInt64 = 'L';
constexpr uint8_t kTagFloat = 'f';
constexpr uint8_t kTagDouble = 'd';
constexpr uint8_t kTagDecimal = 'D';
constexpr uint8_t kTagLongString = 'S';
constexpr uint8_t kTagFieldArray = 'A';
constexpr uint8_t kTagTimestamp = 'T';
constexpr uint8_t kTagFieldTable = 'F';
constexpr uint8_t kTagVoid = 'V';

void encode_value(ByteWriter& w, const FieldValue& v);

void encode_table_body(ByteWriter& w, const FieldTable& table) {
    std::vector<uint8_t> body;
    ByteWriter bw(body);
    for (const auto& [key, value] : table) {
        bw.u8(static_cast<uint8_t>(key.size()));
        bw.raw(reinterpret_cast<const uint8_t*>(key.data()), key.size());
        encode_value(bw, value);
    }
    w.u32(static_cast<uint32_t>(body.size()));
    w.raw(body.data(), body.size());
}

void encode_value(ByteWriter& w, const FieldValue& v) {
    std::visit(
        [&](const auto& x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                w.u8(kTagVoid);
            } else if constexpr (std::is_same_v<T, bool>) {
                w.u8(kTagBool);
                w.u8(x ? 1 : 0);
            } else if constexpr (std::is_same_v<T, int8_t>) {
                w.u8(kTagSignedInt8);
                w.u8(static_cast<uint8_t>(x));
            } else if constexpr (std::is_same_v<T, uint8_t>) {
                w.u8(kTagUnsignedInt8);
                w.u8(x);
            } else if constexpr (std::is_same_v<T, int16_t>) {
                w.u8(kTagSignedInt16);
                w.u16(static_cast<uint16_t>(x));
            } else if constexpr (std::is_same_v<T, uint16_t>) {
                w.u8(kTagUnsignedInt16);
                w.u16(x);
            } else if constexpr (std::is_same_v<T, int32_t>) {
                w.u8(kTagSignedInt32);
                w.u32(static_cast<uint32_t>(x));
            } else if constexpr (std::is_same_v<T, uint32_t>) {
                w.u8(kTagUnsignedInt32);
                w.u32(x);
            } else if constexpr (std::is_same_v<T, int64_t>) {
                w.u8(kTagSignedInt64);
                w.u64(static_cast<uint64_t>(x));
            } else if constexpr (std::is_same_v<T, uint64_t>) {
                w.u8(kTagUnsignedInt64);
                w.u64(x);
            } else if constexpr (std::is_same_v<T, float>) {
                w.u8(kTagFloat);
                uint32_t bits;
                std::memcpy(&bits, &x, sizeof(bits));
                w.u32(bits);
            } else if constexpr (std::is_same_v<T, double>) {
                w.u8(kTagDouble);
                uint64_t bits;
                std::memcpy(&bits, &x, sizeof(bits));
                w.u64(bits);
            } else if constexpr (std::is_same_v<T, std::string>) {
                w.u8(kTagLongString);
                w.longstr(x);
            } else if constexpr (std::is_same_v<T, FieldTablePtr>) {
                w.u8(kTagFieldTable);
                if (x) {
                    encode_table_body(w, *x);
                } else {
                    w.u32(0);
                }
            } else if constexpr (std::is_same_v<T,
                                               std::shared_ptr<FieldArray>>) {
                w.u8(kTagFieldArray);
                std::vector<uint8_t> body;
                ByteWriter bw(body);
                if (x) {
                    for (const auto& item : x->items) encode_value(bw, item);
                }
                w.u32(static_cast<uint32_t>(body.size()));
                w.raw(body.data(), body.size());
            }
        },
        v);
}

bool decode_value(ByteReader& r, uint8_t tag, FieldValue& out);

bool decode_table_body(ByteReader& r, FieldTable& table) {
    uint32_t table_size;
    if (!r.u32(table_size)) return false;
    if (r.remaining() < table_size) return false;
    const uint8_t* start = r.take(0);
    ByteReader sub(start, table_size);
    while (sub.remaining() > 0) {
        uint8_t key_len;
        if (!sub.u8(key_len)) return false;
        const uint8_t* key_ptr = sub.take(key_len);
        if (!key_ptr) return false;
        std::string key(reinterpret_cast<const char*>(key_ptr), key_len);
        uint8_t tag;
        if (!sub.u8(tag)) return false;
        FieldValue value;
        if (!decode_value(sub, tag, value)) return false;
        table.set(std::move(key), std::move(value));
    }
    r.take(table_size);
    return true;
}

bool decode_value(ByteReader& r, uint8_t tag, FieldValue& out) {
    switch (tag) {
        case kTagVoid:
            out = std::monostate{};
            return true;
        case kTagBool: {
            uint8_t v;
            if (!r.u8(v)) return false;
            out = v != 0;
            return true;
        }
        case kTagSignedInt8: {
            uint8_t v;
            if (!r.u8(v)) return false;
            out = static_cast<int8_t>(v);
            return true;
        }
        case kTagUnsignedInt8: {
            uint8_t v;
            if (!r.u8(v)) return false;
            out = v;
            return true;
        }
        case kTagSignedInt16: {
            uint16_t v;
            if (!r.u16(v)) return false;
            out = static_cast<int16_t>(v);
            return true;
        }
        case kTagUnsignedInt16: {
            uint16_t v;
            if (!r.u16(v)) return false;
            out = v;
            return true;
        }
        case kTagSignedInt32: {
            uint32_t v;
            if (!r.u32(v)) return false;
            out = static_cast<int32_t>(v);
            return true;
        }
        case kTagUnsignedInt32: {
            uint32_t v;
            if (!r.u32(v)) return false;
            out = v;
            return true;
        }
        case kTagSignedInt64: {
            uint64_t v;
            if (!r.u64(v)) return false;
            out = static_cast<int64_t>(v);
            return true;
        }
        case kTagUnsignedInt64:
        case kTagTimestamp: {
            uint64_t v;
            if (!r.u64(v)) return false;
            out = v;
            return true;
        }
        case kTagFloat: {
            uint32_t bits;
            if (!r.u32(bits)) return false;
            float f;
            std::memcpy(&f, &bits, sizeof(f));
            out = f;
            return true;
        }
        case kTagDouble: {
            uint64_t bits;
            if (!r.u64(bits)) return false;
            double d;
            std::memcpy(&d, &bits, sizeof(d));
            out = d;
            return true;
        }
        case kTagLongString: {
            std::string s;
            if (!r.longstr(s)) return false;
            out = std::move(s);
            return true;
        }
        case kTagFieldTable: {
            auto t = make_table();
            if (!decode_table_body(r, *t)) return false;
            out = t;
            return true;
        }
        case kTagFieldArray: {
            uint32_t arr_size;
            if (!r.u32(arr_size)) return false;
            if (r.remaining() < arr_size) return false;
            ByteReader sub(r.take(0), arr_size);
            auto arr = std::make_shared<FieldArray>();
            while (sub.remaining() > 0) {
                uint8_t elem_tag;
                if (!sub.u8(elem_tag)) return false;
                FieldValue elem;
                if (!decode_value(sub, elem_tag, elem)) return false;
                arr->items.push_back(std::move(elem));
            }
            r.take(arr_size);
            out = std::move(arr);
            return true;
        }
        case kTagDecimal: {
            uint8_t scale;
            uint32_t value;
            if (!r.u8(scale) || !r.u32(value)) return false;
            (void)scale;
            out = static_cast<int32_t>(value);
            return true;
        }
        default:
            return false;
    }
}

Error make_error(ErrorCode code, ErrorScope scope, uint16_t channel,
                 std::string message) {
    return Error{code, scope, channel, std::move(message)};
}

}  // namespace

void encode_table(ByteWriter& w, const FieldTable& table) {
    encode_table_body(w, table);
}

bool decode_table(ByteReader& r, FieldTable& table) {
    return decode_table_body(r, table);
}

Error FrameWriter::write_frame(uint8_t type, uint16_t channel,
                               const std::vector<uint8_t>& payload,
                               std::vector<uint8_t>& out) const {
    if (payload.size() > frame_max_) {
        return make_error(ErrorCode::kFrameMax, ErrorScope::kConnection,
                          channel, "frame payload exceeds frame_max");
    }
    ByteWriter w(out);
    w.u8(type);
    w.u16(channel);
    w.u32(static_cast<uint32_t>(payload.size()));
    w.raw(payload.data(), payload.size());
    w.u8(kFrameEnd);
    return Error{};
}

Error FrameWriter::write_heartbeat(std::vector<uint8_t>& out) const {
    ByteWriter w(out);
    w.u8(kFrameHeartbeat);
    w.u16(0);
    w.u32(0);
    w.u8(kFrameEnd);
    return Error{};
}

std::vector<uint8_t> FrameWriter::encode_basic_publish(
    uint16_t reserved, const std::string& exchange,
    const std::string& routing_key, bool mandatory, bool immediate) {
    std::vector<uint8_t> payload;
    ByteWriter w(payload);
    w.u16(kClassBasic);
    w.u16(kBasicPublish);
    w.u16(reserved);
    w.str(exchange);
    w.str(routing_key);
    w.bits8({mandatory, immediate});
    return payload;
}

void FrameStreamReader::reset() {
    state_ = State::kHeader;
    header_buf_.clear();
    current_ = Frame{};
    payload_need_ = 0;
}

Error FrameStreamReader::feed(const uint8_t* data, std::size_t size,
                              std::vector<Frame>& out_frames) {
    std::size_t pos = 0;
    while (pos < size) {
        if (state_ == State::kHeader) {
            while (header_buf_.size() < 7 && pos < size) {
                header_buf_.push_back(data[pos++]);
            }
            if (header_buf_.size() < 7) break;
            uint8_t type = header_buf_[0];
            uint16_t channel = static_cast<uint16_t>(
                (static_cast<uint16_t>(header_buf_[1]) << 8) |
                header_buf_[2]);
            uint32_t length =
                (static_cast<uint32_t>(header_buf_[3]) << 24) |
                (static_cast<uint32_t>(header_buf_[4]) << 16) |
                (static_cast<uint32_t>(header_buf_[5]) << 8) |
                static_cast<uint32_t>(header_buf_[6]);
            if (type != kFrameMethod && type != kFrameHeader &&
                type != kFrameBody && type != kFrameHeartbeat) {
                return make_error(ErrorCode::kFrameError,
                                  ErrorScope::kConnection, channel,
                                  "unknown frame type");
            }
            if (length > frame_max_) {
                return make_error(ErrorCode::kFrameMax,
                                  ErrorScope::kConnection, channel,
                                  "declared frame size exceeds frame_max");
            }
            if (type == kFrameHeartbeat && (length != 0 || channel != 0)) {
                return make_error(ErrorCode::kFrameError,
                                  ErrorScope::kConnection, channel,
                                  "malformed heartbeat frame");
            }
            current_ = Frame{};
            current_.type = type;
            current_.channel = channel;
            payload_need_ = length;
            header_buf_.clear();
            state_ = State::kPayload;
        }

        if (state_ == State::kPayload) {
            std::size_t take = std::min(payload_need_, size - pos);
            current_.payload.insert(current_.payload.end(), data + pos,
                                    data + pos + take);
            pos += take;
            payload_need_ -= take;
            if (payload_need_ != 0) break;
            state_ = State::kEnd;
        }

        if (state_ == State::kEnd) {
            if (pos >= size) break;
            uint8_t marker = data[pos++];
            if (marker != kFrameEnd) {
                return make_error(ErrorCode::kFrameEnd,
                                  ErrorScope::kConnection, current_.channel,
                                  "missing 0xCE frame-end marker");
            }
            out_frames.push_back(std::move(current_));
            current_ = Frame{};
            state_ = State::kHeader;
        }
    }
    return Error{};
}

namespace {

// Property flag bits (15 defined bits + continuation bit).
constexpr uint16_t kPropContentType = 0x8000;
constexpr uint16_t kPropContentEncoding = 0x4000;
constexpr uint16_t kPropHeaders = 0x2000;
constexpr uint16_t kPropDeliveryMode = 0x1000;
constexpr uint16_t kPropPriority = 0x0800;
constexpr uint16_t kPropCorrelationId = 0x0400;
constexpr uint16_t kPropReplyTo = 0x0200;
constexpr uint16_t kPropExpiration = 0x0100;
constexpr uint16_t kPropMessageId = 0x0080;
constexpr uint16_t kPropTimestamp = 0x0040;
constexpr uint16_t kPropType = 0x0020;
constexpr uint16_t kPropUserId = 0x0010;
constexpr uint16_t kPropAppId = 0x0008;

}  // namespace

uint16_t BasicProperties::presence_flags() const {
    uint16_t f = 0;
    if (!content_type.empty()) f |= kPropContentType;
    if (!content_encoding.empty()) f |= kPropContentEncoding;
    if (headers) f |= kPropHeaders;
    if (delivery_mode != 0) f |= kPropDeliveryMode;
    if (priority != 0) f |= kPropPriority;
    if (!correlation_id.empty()) f |= kPropCorrelationId;
    if (!reply_to.empty()) f |= kPropReplyTo;
    if (!expiration.empty()) f |= kPropExpiration;
    if (!message_id.empty()) f |= kPropMessageId;
    if (timestamp != 0) f |= kPropTimestamp;
    if (!type.empty()) f |= kPropType;
    if (!user_id.empty()) f |= kPropUserId;
    if (!app_id.empty()) f |= kPropAppId;
    return f;
}

bool encode_content_header_payload(const ContentHeader& h,
                                   std::vector<uint8_t>& out) {
    ByteWriter w(out);
    w.u16(h.class_id);
    w.u16(h.weight);
    w.u64(h.body_size);
    w.u16(h.properties.presence_flags());
    const BasicProperties& p = h.properties;
    if (!p.content_type.empty()) w.str(p.content_type);
    if (!p.content_encoding.empty()) w.str(p.content_encoding);
    if (p.headers) encode_table(w, *p.headers);
    if (p.delivery_mode != 0) w.u8(p.delivery_mode);
    if (p.priority != 0) w.u8(p.priority);
    if (!p.correlation_id.empty()) w.str(p.correlation_id);
    if (!p.reply_to.empty()) w.str(p.reply_to);
    if (!p.expiration.empty()) w.str(p.expiration);
    if (!p.message_id.empty()) w.str(p.message_id);
    if (p.timestamp != 0) w.u64(p.timestamp);
    if (!p.type.empty()) w.str(p.type);
    if (!p.user_id.empty()) w.str(p.user_id);
    if (!p.app_id.empty()) w.str(p.app_id);
    return true;
}

bool decode_content_header_payload(const uint8_t* data, std::size_t size,
                                   ContentHeader& h) {
    ByteReader r(data, size);
    if (!r.u16(h.class_id) || !r.u16(h.weight) || !r.u64(h.body_size)) {
        return false;
    }
    uint16_t flags;
    if (!r.u16(flags)) return false;
    if ((flags & 0x0001u) != 0) {
        // Continuation bit: extended property flags are unsupported.
        return false;
    }
    BasicProperties& p = h.properties;
    if ((flags & kPropContentType) != 0 && !r.str(p.content_type))
        return false;
    if ((flags & kPropContentEncoding) != 0 &&
        !r.str(p.content_encoding))
        return false;
    if ((flags & kPropHeaders) != 0) {
        p.headers = make_table();
        if (!decode_table(r, *p.headers)) return false;
    }
    if ((flags & kPropDeliveryMode) != 0 && !r.u8(p.delivery_mode))
        return false;
    if ((flags & kPropPriority) != 0 && !r.u8(p.priority)) return false;
    if ((flags & kPropCorrelationId) != 0 &&
        !r.str(p.correlation_id))
        return false;
    if ((flags & kPropReplyTo) != 0 && !r.str(p.reply_to)) return false;
    if ((flags & kPropExpiration) != 0 && !r.str(p.expiration))
        return false;
    if ((flags & kPropMessageId) != 0 && !r.str(p.message_id))
        return false;
    if ((flags & kPropTimestamp) != 0 && !r.u64(p.timestamp)) return false;
    if ((flags & kPropType) != 0 && !r.str(p.type)) return false;
    if ((flags & kPropUserId) != 0 && !r.str(p.user_id)) return false;
    if ((flags & kPropAppId) != 0 && !r.str(p.app_id)) return false;
    return true;
}

bool decode_basic_publish(const Frame& f, BasicPublishMethod& out) {
    if (f.type != kFrameMethod) return false;
    ByteReader r(f.payload.data(), f.payload.size());
    uint16_t class_id;
    uint16_t method_id;
    if (!r.u16(class_id) || !r.u16(method_id)) return false;
    if (class_id != kClassBasic || method_id != kBasicPublish) return false;
    if (!r.u16(out.reserved1) || !r.str(out.exchange) ||
        !r.str(out.routing_key)) {
        return false;
    }
    uint8_t flags;
    if (!r.u8(flags)) return false;
    out.mandatory = (flags & 0x80u) != 0;
    out.immediate = (flags & 0x40u) != 0;
    return true;
}

void FrameAssembler::reset() {
    reader_.reset();
    channels_.clear();
}

FrameAssembler::ChannelState& FrameAssembler::channel(uint16_t id) {
    auto [it, inserted] = channels_.emplace(id, ChannelState{});
    if (inserted) it->second.partial.channel = id;
    return it->second;
}

Error FrameAssembler::feed_bytes(const uint8_t* data, std::size_t size,
                                 std::vector<ChannelEvent>& events) {
    std::vector<Frame> frames;
    Error err = reader_.feed(data, size, frames);
    if (err) return err;
    for (const Frame& frame : frames) {
        err = feed_frame(frame, events);
        if (err) return err;
    }
    return Error{};
}

Error FrameAssembler::feed_frame(const Frame& frame,
                                 std::vector<ChannelEvent>& events) {
    if (frame.type == kFrameHeartbeat) {
        if (frame.channel != 0) {
            return make_error(ErrorCode::kNotAllowed,
                              ErrorScope::kConnection, frame.channel,
                              "heartbeat must use channel 0");
        }
        ChannelEvent ev;
        ev.kind = ChannelEvent::Kind::kHeartbeat;
        events.push_back(std::move(ev));
        return Error{};
    }
    if (frame.channel == 0) {
        return make_error(ErrorCode::kNotAllowed, ErrorScope::kConnection, 0,
                          "content frames must not use channel 0");
    }
    switch (frame.type) {
        case kFrameMethod:
            return handle_method(frame, events);
        case kFrameHeader:
            return handle_header(frame, events);
        case kFrameBody:
            return handle_body(frame, events);
        default:
            return make_error(ErrorCode::kFrameError,
                              ErrorScope::kConnection, frame.channel,
                              "unknown frame type");
    }
}

Error FrameAssembler::handle_method(const Frame& frame,
                                    std::vector<ChannelEvent>& events) {
    ChannelState& st = channel(frame.channel);
    if (st.phase != ChannelState::Phase::kIdle) {
        return make_error(ErrorCode::kCommandInvalid, ErrorScope::kChannel,
                          frame.channel,
                          "method frame while content assembly in progress");
    }
    BasicPublishMethod pub;
    if (decode_basic_publish(frame, pub)) {
        st.phase = ChannelState::Phase::kAwaitHeader;
        st.partial = AssembledMessage{};
        st.partial.channel = frame.channel;
        st.partial.publish = std::move(pub);
        st.body_received = 0;
        return Error{};
    }
    // Any other method frame is surfaced untouched.
    ChannelEvent ev;
    ev.kind = ChannelEvent::Kind::kMethod;
    ev.channel = frame.channel;
    ev.frame = frame;
    events.push_back(std::move(ev));
    return Error{};
}

Error FrameAssembler::handle_header(const Frame& frame,
                                    std::vector<ChannelEvent>& events) {
    ChannelState& st = channel(frame.channel);
    if (st.phase != ChannelState::Phase::kAwaitHeader) {
        return make_error(ErrorCode::kCommandInvalid, ErrorScope::kChannel,
                          frame.channel,
                          "content header frame out of order");
    }
    ContentHeader hdr;
    if (!decode_content_header_payload(frame.payload.data(),
                                       frame.payload.size(), hdr)) {
        return make_error(ErrorCode::kFrameError, ErrorScope::kChannel,
                          frame.channel, "malformed content header");
    }
    if (hdr.class_id != kClassBasic) {
        return make_error(ErrorCode::kNotImplemented, ErrorScope::kChannel,
                          frame.channel, "unsupported content class");
    }
    st.partial.header = std::move(hdr);
    st.body_received = 0;
    st.phase = st.partial.header.body_size == 0
                   ? ChannelState::Phase::kIdle
                   : ChannelState::Phase::kAwaitBody;
    if (st.partial.header.body_size == 0) {
        st.partial.body.clear();
        ChannelEvent ev;
        ev.kind = ChannelEvent::Kind::kAssembled;
        ev.channel = frame.channel;
        ev.message = std::move(st.partial);
        events.push_back(std::move(ev));
        st = ChannelState{};
        st.partial.channel = frame.channel;
    }
    return Error{};
}

Error FrameAssembler::handle_body(const Frame& frame,
                                  std::vector<ChannelEvent>& events) {
    ChannelState& st = channel(frame.channel);
    if (st.phase != ChannelState::Phase::kAwaitBody) {
        return make_error(ErrorCode::kCommandInvalid, ErrorScope::kChannel,
                          frame.channel, "content body frame out of order");
    }
    uint64_t expected = st.partial.header.body_size;
    uint64_t after = st.body_received + frame.payload.size();
    if (after > expected) {
        return make_error(ErrorCode::kContentTooLarge, ErrorScope::kChannel,
                          frame.channel,
                          "body frames exceed declared body size");
    }
    st.partial.body.insert(st.partial.body.end(), frame.payload.begin(),
                           frame.payload.end());
    st.body_received = after;
    if (after == expected) {
        st.phase = ChannelState::Phase::kIdle;
        ChannelEvent ev;
        ev.kind = ChannelEvent::Kind::kAssembled;
        ev.channel = frame.channel;
        ev.message = std::move(st.partial);
        events.push_back(std::move(ev));
        st = ChannelState{};
        st.partial.channel = frame.channel;
    }
    return Error{};
}

}  // namespace amqplite
