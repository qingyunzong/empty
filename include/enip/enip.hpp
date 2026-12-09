#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace enip {

inline constexpr std::size_t kHeaderSize = 24;
inline constexpr std::size_t kMaxPayloadLength = 65511;
inline constexpr std::size_t kSendPrefixSize = 6;

enum class ParseStatus : std::uint8_t {
    ok,
    need_more_data,
    length_exceeds_protocol_limit,
    invalid_send_prefix,
    invalid_interface_handle,
    cpf_truncated_item_count,
    cpf_truncated_item_header,
    cpf_truncated_item_data,
    cpf_reader_exhausted,
    cpf_count_mismatch,
    cpf_tail_not_consumed,
    invalid_send_item_count,
    invalid_send_address_item,
    invalid_send_data_item,
    invalid_datagram,
    datagram_truncated,
    datagram_trailing_bytes,
};

struct ParseResult;
constexpr std::uint16_t read_be16(const std::uint8_t* bytes, std::size_t offset) noexcept;
constexpr std::uint32_t read_be32(const std::uint8_t* bytes, std::size_t offset) noexcept;
constexpr std::uint64_t read_be64(const std::uint8_t* bytes, std::size_t offset) noexcept;
constexpr ParseResult make_ok() noexcept;
constexpr ParseResult make_error(ParseStatus status, std::size_t offset) noexcept;

enum class Command : std::uint16_t {
    nop = 0x0000,
    list_services = 0x0004,
    list_identity = 0x0063,
    list_interfaces = 0x0064,
    register_session = 0x0065,
    unregister_session = 0x0066,
    send_rr_data = 0x006f,
    send_unit_data = 0x0070,
    indicate_status = 0x0072,
    cancel = 0x0073,
};

enum class CpfItemType : std::uint16_t {
    null_address = 0x0000,
    identity = 0x000c,
    connected_address = 0x00a1,
    sequenced_address = 0x8002,
    connected_data = 0x00b1,
    unconnected_data = 0x00b2,
};

struct ParseOptions {
    bool validate_send_commands = true;
    bool require_zero_interface_handle = true;
    bool require_send_address_data_pair = true;
};

struct CpfItemView {
    std::uint16_t type_id = 0;
    std::uint16_t length = 0;
    std::span<const std::uint8_t> data;
    std::size_t offset = 0;
};

struct CpfView {
    std::uint16_t item_count = 0;
    std::size_t parsed_item_count = 0;
    std::size_t encoded_size = 0;
    CpfItemView address{};
    CpfItemView data{};
    bool has_address = false;
    bool has_data = false;
};

struct SendInfo {
    std::uint32_t interface_handle = 0;
    std::uint16_t timeout = 0;
    CpfView cpf{};
    bool present = false;
};

struct FrameView {
    std::uint16_t command = 0;
    std::uint16_t payload_length = 0;
    std::uint32_t session_handle = 0;
    std::uint32_t status_code = 0;
    std::uint64_t sender_context = 0;
    std::uint32_t options_flags = 0;
    std::span<const std::uint8_t> bytes;
    std::span<const std::uint8_t> header;
    std::span<const std::uint8_t> payload;
    SendInfo send{};
    bool has_send = false;
};

struct ParseResult {
    ParseStatus status = ParseStatus::ok;
    std::size_t error_offset = 0;
    std::size_t frame_size = 0;
    FrameView frame{};

    [[nodiscard]] constexpr bool ok() const noexcept {
        return status == ParseStatus::ok;
    }

    [[nodiscard]] constexpr bool need_more_data() const noexcept {
        return status == ParseStatus::need_more_data;
    }
};

struct StreamValidation {
    ParseStatus status = ParseStatus::ok;
    std::size_t error_offset = 0;
    std::size_t bytes_consumed = 0;
    std::size_t frames = 0;
};

constexpr ParseResult make_ok() noexcept {
    return ParseResult{};
}

constexpr ParseResult make_error(ParseStatus status, std::size_t offset) noexcept {
    ParseResult result{};
    result.status = status;
    result.error_offset = offset;
    return result;
}

[[nodiscard]] constexpr ParseResult validate_cpf_closure(std::span<const std::uint8_t> cpf) noexcept {
    if (cpf.size() < 2) {
        return make_error(ParseStatus::cpf_truncated_item_count, cpf.size());
    }

    const std::uint16_t item_count = read_be16(cpf.data(), 0);
    std::size_t offset = 2;
    for (std::uint16_t index = 0; index < item_count; ++index) {
        if (cpf.size() - offset < 4) {
            return make_error(ParseStatus::cpf_truncated_item_header, offset);
        }

        const std::uint16_t item_length = read_be16(cpf.data(), offset + 2);
        const std::size_t item_size = 4 + static_cast<std::size_t>(item_length);
        if (cpf.size() - offset < item_size) {
            return make_error(ParseStatus::cpf_truncated_item_data, offset);
        }
        offset += item_size;
    }

    if (offset != cpf.size()) {
        return make_error(ParseStatus::cpf_tail_not_consumed, offset);
    }
    return make_ok();
}

class CpfReader {
public:
    constexpr CpfReader() = default;

    [[nodiscard]] constexpr std::uint16_t item_count() const noexcept {
        return item_count_;
    }

    [[nodiscard]] constexpr std::size_t parsed_count() const noexcept {
        return next_index_;
    }

    [[nodiscard]] constexpr std::size_t remaining() const noexcept {
        return remaining_;
    }

    [[nodiscard]] constexpr bool has_next() const noexcept {
        return next_index_ < item_count_;
    }

    [[nodiscard]] constexpr ParseResult next(CpfItemView& item) noexcept {
        if (next_index_ >= item_count_) {
            return make_error(ParseStatus::cpf_reader_exhausted, consumed_);
        }
        if (remaining_ < 4) {
            return make_error(ParseStatus::cpf_truncated_item_header, consumed_);
        }

        const std::uint16_t type_id = read_be16(cursor_, 0);
        const std::uint16_t item_length = read_be16(cursor_, 2);
        const std::size_t item_offset = consumed_;
        if (remaining_ - 4 < static_cast<std::size_t>(item_length)) {
            return make_error(ParseStatus::cpf_truncated_item_data, item_offset);
        }

        item.type_id = type_id;
        item.length = item_length;
        item.data = std::span<const std::uint8_t>(cursor_ + 4, item_length);
        item.offset = item_offset;

        const std::size_t advance = 4 + static_cast<std::size_t>(item_length);
        cursor_ += advance;
        remaining_ -= advance;
        consumed_ += advance;
        ++next_index_;
        return make_ok();
    }

    [[nodiscard]] constexpr ParseResult finish() const noexcept {
        if (next_index_ != item_count_) {
            return make_error(ParseStatus::cpf_count_mismatch, consumed_);
        }
        if (remaining_ != 0) {
            return make_error(ParseStatus::cpf_tail_not_consumed, consumed_);
        }
        return make_ok();
    }

private:
    const std::uint8_t* base_ = nullptr;
    const std::uint8_t* cursor_ = nullptr;
    std::size_t cpf_size_ = 0;
    std::size_t remaining_ = 0;
    std::size_t consumed_ = 0;
    std::uint16_t item_count_ = 0;
    std::uint16_t next_index_ = 0;

    friend constexpr ParseResult open_cpf(std::span<const std::uint8_t> cpf, CpfReader& reader) noexcept;
};

[[nodiscard]] constexpr ParseResult open_cpf(std::span<const std::uint8_t> cpf, CpfReader& reader) noexcept {
    if (cpf.size() < 2) {
        return make_error(ParseStatus::cpf_truncated_item_count, cpf.size());
    }

    reader = CpfReader{};
    reader.base_ = cpf.data();
    reader.cursor_ = cpf.data() + 2;
    reader.cpf_size_ = cpf.size();
    reader.remaining_ = cpf.size() - 2;
    reader.consumed_ = 2;
    reader.item_count_ = read_be16(cpf.data(), 0);
    reader.next_index_ = 0;
    return make_ok();
}

[[nodiscard]] constexpr ParseResult parse_cpf(std::span<const std::uint8_t> cpf, CpfView& view) noexcept {
    view = CpfView{};

    ParseResult closure = validate_cpf_closure(cpf);
    if (!closure.ok()) {
        return closure;
    }

    view.item_count = read_be16(cpf.data(), 0);
    std::size_t offset = 2;
    for (std::uint16_t index = 0; index < view.item_count; ++index) {
        CpfItemView item{};
        item.type_id = read_be16(cpf.data(), offset);
        item.length = read_be16(cpf.data(), offset + 2);
        item.offset = offset;
        item.data = std::span<const std::uint8_t>(cpf.data() + offset + 4, item.length);

        if (index == 0) {
            view.address = item;
            view.has_address = true;
        } else if (index == 1) {
            view.data = item;
            view.has_data = true;
        }

        offset += 4 + static_cast<std::size_t>(item.length);
        ++view.parsed_item_count;
    }

    view.encoded_size = cpf.size();
    return make_ok();
}

[[nodiscard]] constexpr ParseResult parse_frame(
    std::span<const std::uint8_t> input,
    ParseOptions options = ParseOptions{}
) noexcept {
    if (input.size() < kHeaderSize) {
        return make_error(ParseStatus::need_more_data, input.size());
    }

    const std::uint16_t payload_length = read_be16(input.data(), 2);
    if (static_cast<std::size_t>(payload_length) > kMaxPayloadLength) {
        return make_error(ParseStatus::length_exceeds_protocol_limit, 2);
    }

    const std::size_t frame_size = kHeaderSize + static_cast<std::size_t>(payload_length);
    if (input.size() < frame_size) {
        ParseResult result = make_error(ParseStatus::need_more_data, input.size());
        result.frame_size = frame_size;
        return result;
    }

    FrameView frame{};
    frame.command = read_be16(input.data(), 0);
    frame.payload_length = payload_length;
    frame.session_handle = read_be32(input.data(), 4);
    frame.status_code = read_be32(input.data(), 8);
    frame.sender_context = read_be64(input.data(), 12);
    frame.options_flags = read_be32(input.data(), 20);
    frame.bytes = input.first(frame_size);
    frame.header = input.first(kHeaderSize);
    frame.payload = input.subspan(kHeaderSize, payload_length);

    if (options.validate_send_commands &&
        (frame.command == static_cast<std::uint16_t>(Command::send_rr_data) ||
         frame.command == static_cast<std::uint16_t>(Command::send_unit_data))) {
        if (frame.payload.size() < kSendPrefixSize) {
            return make_error(ParseStatus::invalid_send_prefix, kHeaderSize + frame.payload.size());
        }

        SendInfo send{};
        send.present = true;
        send.interface_handle = read_be32(frame.payload.data(), 0);
        send.timeout = read_be16(frame.payload.data(), 4);

        if (options.require_zero_interface_handle && send.interface_handle != 0) {
            return make_error(ParseStatus::invalid_interface_handle, kHeaderSize);
        }

        const std::size_t cpf_offset = kHeaderSize + kSendPrefixSize;
        const auto cpf_bytes = frame.payload.subspan(kSendPrefixSize);
        ParseResult cpf_result = parse_cpf(cpf_bytes, send.cpf);
        if (!cpf_result.ok()) {
            cpf_result.error_offset += cpf_offset;
            return cpf_result;
        }

        if (send.cpf.item_count != 2 || !send.cpf.has_address || !send.cpf.has_data) {
            return make_error(ParseStatus::invalid_send_item_count, cpf_offset);
        }

        if (options.require_send_address_data_pair) {
            const bool rr_data = frame.command == static_cast<std::uint16_t>(Command::send_rr_data);
            const CpfItemView& address = send.cpf.address;
            const CpfItemView& data = send.cpf.data;
            const bool address_ok = rr_data
                ? address.type_id == static_cast<std::uint16_t>(CpfItemType::null_address) && address.length == 0
                : ((address.type_id == static_cast<std::uint16_t>(CpfItemType::connected_address) && address.length == 4) ||
                   (address.type_id == static_cast<std::uint16_t>(CpfItemType::sequenced_address) && address.length == 8));

            if (!address_ok) {
                return make_error(ParseStatus::invalid_send_address_item, cpf_offset + address.offset);
            }

            const std::uint16_t expected_data_type = rr_data
                ? static_cast<std::uint16_t>(CpfItemType::unconnected_data)
                : static_cast<std::uint16_t>(CpfItemType::connected_data);

            if (data.type_id != expected_data_type) {
                return make_error(ParseStatus::invalid_send_data_item, cpf_offset + data.offset);
            }
        }

        frame.has_send = true;
        frame.send = send;
    }

    ParseResult result = make_ok();
    result.frame_size = frame_size;
    result.frame = frame;
    return result;
}

[[nodiscard]] constexpr ParseResult parse_datagram(
    std::span<const std::uint8_t> datagram,
    ParseOptions options = ParseOptions{}
) noexcept {
    if (datagram.empty()) {
        return make_error(ParseStatus::invalid_datagram, 0);
    }
    if (datagram.size() < kHeaderSize) {
        return make_error(ParseStatus::datagram_truncated, datagram.size());
    }

    ParseResult result = parse_frame(datagram, options);
    if (result.status == ParseStatus::need_more_data) {
        return make_error(ParseStatus::datagram_truncated, result.error_offset);
    }
    if (result.ok() && result.frame_size != datagram.size()) {
        return make_error(ParseStatus::datagram_trailing_bytes, result.frame_size);
    }
    return result;
}

[[nodiscard]] constexpr StreamValidation validate_stream(
    std::span<const std::uint8_t> stream,
    ParseOptions options = ParseOptions{}
) noexcept {
    StreamValidation summary{};

    while (summary.bytes_consumed < stream.size()) {
        ParseResult result = parse_frame(stream.subspan(summary.bytes_consumed), options);
        if (result.status == ParseStatus::need_more_data) {
            return summary;
        }
        if (!result.ok()) {
            summary.status = result.status;
            summary.error_offset = summary.bytes_consumed + result.error_offset;
            return summary;
        }

        summary.bytes_consumed += result.frame_size;
        ++summary.frames;
    }

    return summary;
}

[[nodiscard]] constexpr ParseResult validate_send_payload_fast(
    std::span<const std::uint8_t> payload,
    std::uint16_t command,
    bool require_zero_interface_handle,
    bool require_send_address_data_pair
) noexcept {
    if (payload.size() < kSendPrefixSize) {
        return make_error(ParseStatus::invalid_send_prefix, kHeaderSize + payload.size());
    }

    const std::uint32_t interface_handle = read_be32(payload.data(), 0);
    if (require_zero_interface_handle && interface_handle != 0) {
        return make_error(ParseStatus::invalid_interface_handle, kHeaderSize);
    }

    const auto cpf = payload.subspan(kSendPrefixSize);
    if (cpf.size() < 2) {
        return make_error(
            ParseStatus::cpf_truncated_item_count,
            kHeaderSize + kSendPrefixSize + cpf.size()
        );
    }

    const std::uint16_t item_count = read_be16(cpf.data(), 0);
    if (item_count != 2) {
        return make_error(ParseStatus::invalid_send_item_count, kHeaderSize + kSendPrefixSize);
    }

    std::size_t offset = 2;
    std::uint16_t first_type = 0;
    std::uint16_t first_length = 0;
    std::uint16_t second_type = 0;
    std::uint16_t second_length = 0;

    for (std::uint16_t index = 0; index < item_count; ++index) {
        if (cpf.size() - offset < 4) {
            return make_error(
                ParseStatus::cpf_truncated_item_header,
                kHeaderSize + kSendPrefixSize + offset
            );
        }

        const std::uint16_t item_type = read_be16(cpf.data(), offset);
        const std::uint16_t item_length = read_be16(cpf.data(), offset + 2);
        const std::size_t item_size = 4 + static_cast<std::size_t>(item_length);
        if (cpf.size() - offset < item_size) {
            return make_error(
                ParseStatus::cpf_truncated_item_data,
                kHeaderSize + kSendPrefixSize + offset
            );
        }

        if (index == 0) {
            first_type = item_type;
            first_length = item_length;
        } else {
            second_type = item_type;
            second_length = item_length;
        }
        offset += item_size;
    }

    if (offset != cpf.size()) {
        return make_error(
            ParseStatus::cpf_tail_not_consumed,
            kHeaderSize + kSendPrefixSize + offset
        );
    }

    if (!require_send_address_data_pair) {
        return make_ok();
    }

    const bool rr_data = command == static_cast<std::uint16_t>(Command::send_rr_data);
    const bool address_ok = rr_data
        ? first_type == static_cast<std::uint16_t>(CpfItemType::null_address) && first_length == 0
        : ((first_type == static_cast<std::uint16_t>(CpfItemType::connected_address) && first_length == 4) ||
           (first_type == static_cast<std::uint16_t>(CpfItemType::sequenced_address) && first_length == 8));

    if (!address_ok) {
        return make_error(ParseStatus::invalid_send_address_item, kHeaderSize + kSendPrefixSize + 2);
    }

    const std::uint16_t expected_data_type = rr_data
        ? static_cast<std::uint16_t>(CpfItemType::unconnected_data)
        : static_cast<std::uint16_t>(CpfItemType::connected_data);
    if (second_type != expected_data_type) {
        return make_error(
            ParseStatus::invalid_send_data_item,
            kHeaderSize + kSendPrefixSize + 6 + static_cast<std::size_t>(first_length)
        );
    }

    const std::size_t encoded_size = 2 + 4 + static_cast<std::size_t>(first_length) +
        4 + static_cast<std::size_t>(second_length);

    return encoded_size == cpf.size()
        ? make_ok()
        : make_error(
            ParseStatus::cpf_tail_not_consumed,
            kHeaderSize + kSendPrefixSize + encoded_size
        );
}

[[nodiscard]] constexpr StreamValidation validate_stream_fast(
    std::span<const std::uint8_t> stream,
    ParseOptions options = ParseOptions{}
) noexcept {
    StreamValidation summary{};
    const std::uint8_t* cursor = stream.data();
    std::size_t remaining = stream.size();
    const bool validate_send = options.validate_send_commands;
    const bool require_zero_handle = options.require_zero_interface_handle;
    const bool require_pair = options.require_send_address_data_pair;

    while (remaining >= kHeaderSize) {
        const std::uint16_t command = read_be16(cursor, 0);
        const std::uint16_t payload_length = read_be16(cursor, 2);
        if (static_cast<std::size_t>(payload_length) > kMaxPayloadLength) {
            summary.status = ParseStatus::length_exceeds_protocol_limit;
            summary.error_offset = summary.bytes_consumed + 2;
            return summary;
        }

        const std::size_t frame_size = kHeaderSize + static_cast<std::size_t>(payload_length);
        if (remaining < frame_size) {
            return summary;
        }

        if (validate_send &&
            (command == static_cast<std::uint16_t>(Command::send_rr_data) ||
             command == static_cast<std::uint16_t>(Command::send_unit_data))) {
            ParseResult result = validate_send_payload_fast(
                std::span<const std::uint8_t>(cursor + kHeaderSize, payload_length),
                command,
                require_zero_handle,
                require_pair);
            if (!result.ok()) {
                summary.status = result.status;
                summary.error_offset = summary.bytes_consumed + result.error_offset;
                return summary;
            }
        }

        summary.bytes_consumed += frame_size;
        remaining -= frame_size;
        cursor += frame_size;
        ++summary.frames;
    }

    return summary;
}

constexpr std::uint16_t read_be16(const std::uint8_t* bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(bytes[offset]) << 8) |
        static_cast<std::uint16_t>(bytes[offset + 1])
    );
}

constexpr std::uint32_t read_be32(const std::uint8_t* bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(bytes[offset]) << 24) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 16) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 8) |
           static_cast<std::uint32_t>(bytes[offset + 3]);
}

constexpr std::uint64_t read_be64(const std::uint8_t* bytes, std::size_t offset) noexcept {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < 8; ++index) {
        value = (value << 8) | static_cast<std::uint64_t>(bytes[offset + index]);
    }
    return value;
}

}  // namespace enip
