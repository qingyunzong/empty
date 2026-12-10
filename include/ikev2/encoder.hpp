#pragma once

#include "ikev2/codec.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ikev2 {

class BufferWriter {
public:
    explicit BufferWriter(std::size_t reserve_bytes = 0) {
        if (reserve_bytes != 0U) {
            buffer_.reserve(reserve_bytes);
        }
    }

    void reserve(std::size_t bytes) { buffer_.reserve(bytes); }
    std::size_t size() const noexcept { return buffer_.size(); }
    bool empty() const noexcept { return buffer_.empty(); }
    Byte* data() noexcept { return buffer_.data(); }
    const Byte* data() const noexcept { return buffer_.data(); }
    ByteSpan span() const noexcept { return ByteSpan(buffer_.data(), buffer_.size()); }
    const std::vector<Byte>& bytes() const noexcept { return buffer_; }
    std::vector<Byte> release() noexcept { return std::move(buffer_); }

    void write_u8(Byte value) { buffer_.push_back(value); }

    void write_u16(std::uint16_t value) {
        const Byte encoded[2] = {static_cast<Byte>(value >> 8), static_cast<Byte>(value)};
        write_bytes(ByteSpan(encoded, sizeof(encoded)));
    }

    void write_u32(std::uint32_t value) {
        const Byte encoded[4] = {
            static_cast<Byte>(value >> 24), static_cast<Byte>(value >> 16),
            static_cast<Byte>(value >> 8),  static_cast<Byte>(value)};
        write_bytes(ByteSpan(encoded, sizeof(encoded)));
    }

    void write_u64(std::uint64_t value) {
        write_u32(static_cast<std::uint32_t>(value >> 32));
        write_u32(static_cast<std::uint32_t>(value));
    }

    void write_bytes(ByteSpan value) {
        buffer_.insert(buffer_.end(), value.begin(), value.end());
    }

private:
    std::vector<Byte> buffer_;
};

struct IkeHeaderSpec {
    std::uint64_t initiator_spi = 1;
    std::uint64_t responder_spi = 0;
    std::uint32_t message_id = 0;
    Byte exchange_type = exchange_type::IkeSaInit;
    Byte flags = header_flag::Initiator;
    Byte version = 0x20;
};

class MessageEncoder {
public:
    explicit MessageEncoder(const IkeHeaderSpec& spec = {}, std::size_t reserve_bytes = 256)
        : writer_(reserve_bytes),
          next_payload_position_(20U),
          message_length_position_(24U) {
        writer_.write_u64(spec.initiator_spi);
        writer_.write_u64(spec.responder_spi);
        writer_.write_u32(spec.message_id);
        writer_.write_u8(payload_type::None);
        writer_.write_u8(spec.version);
        writer_.write_u8(spec.exchange_type);
        writer_.write_u8(spec.flags);
        writer_.write_u32(28U);
    }

    void begin_payload(Byte type, bool critical = false) {
        assert(!payload_open_ && "end_payload() before beginning another payload");
        writer_.data()[next_payload_position_] = type;
        payload_start_ = writer_.size();
        writer_.write_u8(payload_type::None);
        writer_.write_u8(static_cast<Byte>(critical ? 0x80U : 0U));
        payload_length_position_ = writer_.size();
        writer_.write_u16(0);
        next_payload_position_ = payload_start_;
        current_next_fixed_ = false;
        payload_open_ = true;
    }

    void set_current_next_payload(Byte next_payload) {
        assert(payload_open_);
        writer_.data()[payload_start_] = next_payload;
        current_next_fixed_ = true;
    }

    BufferWriter& body() noexcept {
        assert(payload_open_);
        return writer_;
    }

    void write_body(ByteSpan body) {
        assert(payload_open_);
        writer_.write_bytes(body);
    }

    void end_payload() {
        assert(payload_open_);
        const std::size_t payload_length = writer_.size() - payload_start_;
        if (payload_length > 0xffffU) {
            throw std::length_error("IKE payload length exceeds 16 bits");
        }
        store_be16(writer_.data() + payload_length_position_,
                   static_cast<std::uint16_t>(payload_length));
        payload_open_ = false;
    }

    std::vector<Byte> finish() {
        if (payload_open_) {
            end_payload();
        }
        if (!current_next_fixed_) {
            writer_.data()[next_payload_position_] = payload_type::None;
        }
        store_be32(writer_.data() + message_length_position_,
                   static_cast<std::uint32_t>(writer_.size()));
        return writer_.release();
    }

    ByteSpan span() const noexcept { return writer_.span(); }
    std::size_t size() const noexcept { return writer_.size(); }

private:
    BufferWriter writer_;
    std::size_t next_payload_position_;
    std::size_t message_length_position_;
    std::size_t payload_start_ = 0;
    std::size_t payload_length_position_ = 0;
    bool payload_open_ = false;
    bool current_next_fixed_ = false;
};

class SaPayloadBuilder {
public:
    explicit SaPayloadBuilder(std::size_t reserve_bytes = 128) : body_(reserve_bytes) {}

    void begin_proposal(Byte proposal_number, Byte protocol_id = 1, ByteSpan spi = {}) {
        assert(!proposal_open_);
        assert(spi.size() <= 0xffU);
        proposal_marker_position_ = body_.size();
        body_.write_u8(0);
        body_.write_u8(0);
        proposal_length_position_ = body_.size();
        body_.write_u16(0);
        body_.write_u8(proposal_number);
        body_.write_u8(protocol_id);
        body_.write_u8(static_cast<Byte>(spi.size()));
        transform_count_position_ = body_.size();
        body_.write_u8(0);
        body_.write_bytes(spi);
        proposal_open_ = true;
        transform_count_ = 0;
    }

    void begin_transform(Byte transform_type, std::uint16_t transform_id) {
        assert(proposal_open_);
        assert(!transform_open_);
        transform_marker_position_ = body_.size();
        body_.write_u8(0);
        body_.write_u8(0);
        transform_length_position_ = body_.size();
        body_.write_u16(0);
        body_.write_u8(transform_type);
        body_.write_u16(transform_id);
        body_.write_u8(0);
        ++transform_count_;
        transform_open_ = true;
    }

    void add_attribute_tlv(std::uint16_t attribute_type, ByteSpan value) {
        assert(transform_open_);
        if (value.size() > 0xffffU) {
            throw std::length_error("Transform attribute value exceeds 16 bits");
        }
        body_.write_u16(static_cast<std::uint16_t>(attribute_type & 0x7fffU));
        body_.write_u16(static_cast<std::uint16_t>(value.size()));
        body_.write_bytes(value);
    }

    void add_attribute_tv(std::uint16_t attribute_type, std::uint16_t value) {
        assert(transform_open_);
        body_.write_u16(static_cast<std::uint16_t>(0x8000U | (attribute_type & 0x7fffU)));
        body_.write_u16(value);
    }

    void end_transform(bool last) {
        assert(transform_open_);
        body_.data()[transform_marker_position_] = last ? 0U : 3U;
        const std::size_t transform_length = body_.size() - transform_marker_position_;
        if (transform_length > 0xffffU) {
            throw std::length_error("Transform length exceeds 16 bits");
        }
        store_be16(body_.data() + transform_length_position_,
                   static_cast<std::uint16_t>(transform_length));
        transform_open_ = false;
    }

    void end_proposal(bool last) {
        assert(proposal_open_);
        assert(!transform_open_);
        body_.data()[proposal_marker_position_] = last ? 0U : 2U;
        const std::size_t proposal_length = body_.size() - proposal_marker_position_;
        if (proposal_length > 0xffffU) {
            throw std::length_error("Proposal length exceeds 16 bits");
        }
        store_be16(body_.data() + proposal_length_position_,
                   static_cast<std::uint16_t>(proposal_length));
        body_.data()[transform_count_position_] = transform_count_;
        proposal_open_ = false;
    }

    ByteSpan body() const noexcept { return body_.span(); }
    std::vector<Byte> release() {
        assert(!proposal_open_);
        return body_.release();
    }

private:
    BufferWriter body_;
    std::size_t proposal_marker_position_ = 0;
    std::size_t proposal_length_position_ = 0;
    std::size_t transform_count_position_ = 0;
    std::size_t transform_marker_position_ = 0;
    std::size_t transform_length_position_ = 0;
    Byte transform_count_ = 0;
    bool proposal_open_ = false;
    bool transform_open_ = false;
};

} // namespace ikev2
