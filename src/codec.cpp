#include "mldv2/mldv2.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

namespace mldv2 {

namespace {

uint16_t read_be16(const uint8_t* data) {
    return static_cast<uint16_t>((static_cast<uint16_t>(data[0]) << 8) | data[1]);
}

void write_be16(uint8_t* data, uint16_t value) {
    data[0] = static_cast<uint8_t>(value >> 8);
    data[1] = static_cast<uint8_t>(value & 0xffU);
}

int hex_value(char character) noexcept {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    return -1;
}

std::vector<std::string> split_colon(const std::string& text) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t position = text.find(':', start);
        if (position == std::string::npos) {
            parts.push_back(text.substr(start));
            return parts;
        }
        parts.push_back(text.substr(start, position - start));
        start = position + 1;
    }
}

std::vector<std::string> split_dot(const std::string& text) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t position = text.find('.', start);
        if (position == std::string::npos) {
            parts.push_back(text.substr(start));
            return parts;
        }
        parts.push_back(text.substr(start, position - start));
        start = position + 1;
    }
}

bool parse_address_side(const std::string& side, std::vector<uint16_t>& groups) {
    if (side.empty()) {
        return true;
    }

    for (const std::string& part : split_colon(side)) {
        if (part.find('.') != std::string::npos) {
            const std::vector<std::string> octets = split_dot(part);
            if (octets.size() != 4) {
                return false;
            }

            uint32_t ipv4 = 0;
            for (const std::string& octet : octets) {
                if (octet.empty() || octet.size() > 3) {
                    return false;
                }
                uint32_t value = 0;
                for (char character : octet) {
                    if (character < '0' || character > '9') {
                        return false;
                    }
                    value = value * 10U + static_cast<uint32_t>(character - '0');
                }
                if (value > 255U) {
                    return false;
                }
                ipv4 = (ipv4 << 8) | value;
            }
            groups.push_back(static_cast<uint16_t>(ipv4 >> 16));
            groups.push_back(static_cast<uint16_t>(ipv4 & 0xffffU));
            continue;
        }

        if (part.empty() || part.size() > 4) {
            return false;
        }
        uint32_t value = 0;
        for (char character : part) {
            const int digit = hex_value(character);
            if (digit < 0) {
                return false;
            }
            value = value * 16U + static_cast<uint32_t>(digit);
        }
        groups.push_back(static_cast<uint16_t>(value));
    }
    return true;
}

bool decode_failure(std::string* error, const std::string& message) {
    if (error != nullptr) {
        *error = message;
    }
    return false;
}

void add_checksum_bytes(uint32_t& sum, const uint8_t* data, size_t length) {
    size_t index = 0;
    for (; index + 1 < length; index += 2) {
        sum += static_cast<uint32_t>((data[index] << 8) | data[index + 1]);
    }
    if (index < length) {
        sum += static_cast<uint32_t>(data[index] << 8);
    }
}

uint16_t finish_checksum(uint32_t sum) {
    while ((sum >> 16) != 0) {
        sum = (sum & 0xffffU) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
}

} // namespace

Ipv6Address Ipv6Address::from_bytes(const uint8_t* data) noexcept {
    Ipv6Address address;
    std::memcpy(address.bytes_.data(), data, 16);
    return address;
}

std::optional<Ipv6Address> Ipv6Address::from_string(std::string_view text) noexcept {
    try {
        std::string input(text);
        if (!input.empty() && input.front() == '[' && input.back() == ']') {
            input = input.substr(1, input.size() - 2);
        }

        const size_t zone = input.find('%');
        if (zone != std::string::npos) {
            input.resize(zone);
        }

        const size_t double_colon = input.find("::");
        if (double_colon != std::string::npos &&
            input.find("::", double_colon + 2) != std::string::npos) {
            return std::nullopt;
        }

        std::vector<uint16_t> groups;
        if (double_colon == std::string::npos) {
            if (!parse_address_side(input, groups) || groups.size() != 8) {
                return std::nullopt;
            }
        } else {
            const std::string left = input.substr(0, double_colon);
            const std::string right = input.substr(double_colon + 2);
            std::vector<uint16_t> left_groups;
            std::vector<uint16_t> right_groups;
            if (!parse_address_side(left, left_groups) ||
                !parse_address_side(right, right_groups)) {
                return std::nullopt;
            }

            const size_t supplied = left_groups.size() + right_groups.size();
            if (supplied > 8) {
                return std::nullopt;
            }

            groups.insert(groups.end(), left_groups.begin(), left_groups.end());
            groups.insert(groups.end(), 8 - supplied, 0);
            groups.insert(groups.end(), right_groups.begin(), right_groups.end());
        }

        Ipv6Address address;
        for (size_t index = 0; index < 8; ++index) {
            address.bytes_[index * 2] = static_cast<uint8_t>(groups[index] >> 8);
            address.bytes_[index * 2 + 1] =
                static_cast<uint8_t>(groups[index] & 0xffU);
        }
        return address;
    } catch (...) {
        return std::nullopt;
    }
}

std::string Ipv6Address::to_string() const {
    uint16_t groups[8] = {};
    for (size_t index = 0; index < 8; ++index) {
        groups[index] = static_cast<uint16_t>((bytes_[index * 2] << 8) |
                                             bytes_[index * 2 + 1]);
    }

    int best_start = -1;
    int best_length = 0;
    int current_start = -1;
    int current_length = 0;
    for (int index = 0; index < 8; ++index) {
        if (groups[index] == 0) {
            if (current_start < 0) {
                current_start = index;
                current_length = 0;
            }
            ++current_length;
            if (current_length > best_length) {
                best_start = current_start;
                best_length = current_length;
            }
        } else {
            current_start = -1;
            current_length = 0;
        }
    }

    auto group_text = [](uint16_t value) {
        std::string result;
        if (value == 0) {
            return std::string("0");
        }
        while (value != 0) {
            const int digit = value & 0xfU;
            result.push_back(static_cast<char>(digit < 10 ? '0' + digit : 'a' + digit - 10));
            value >>= 4;
        }
        std::reverse(result.begin(), result.end());
        return result;
    };

    std::string result;
    const bool compressed = best_length >= 2;
    for (int index = 0; index < 8;) {
        if (compressed && index == best_start) {
            result += "::";
            index += best_length;
            if (index < 8) {
                result += group_text(groups[index]);
                ++index;
                while (index < 8) {
                    result.push_back(':');
                    result += group_text(groups[index]);
                    ++index;
                }
            }
            break;
        }
        if (!result.empty()) {
            result.push_back(':');
        }
        result += group_text(groups[index]);
        ++index;
    }
    return result;
}

bool Ipv6Address::is_unspecified() const noexcept {
    for (uint8_t byte : bytes_) {
        if (byte != 0) return false;
    }
    return true;
}

bool Ipv6Address::is_link_local() const noexcept {
    return bytes_[0] == 0xfe && (bytes_[1] & 0xc0U) == 0x80U;
}

bool Ipv6Address::is_multicast() const noexcept {
    return bytes_[0] == 0xff;
}

bool Ipv6Address::is_link_local_multicast() const noexcept {
    return is_multicast() && bytes_[1] == 0x02;
}

bool Ipv6Address::is_valid_unicast_source() const noexcept {
    return !is_unspecified() && !is_multicast();
}

uint32_t decode_max_response_code(uint16_t code) noexcept {
    if (code < 0x8000U) {
        return code;
    }
    const uint32_t exponent = (code >> 12) & 0x07U;
    const uint32_t mantissa = code & 0x0fffU;
    return (0x1000U | mantissa) << (exponent + 3U);
}

uint16_t encode_max_response_delay_ms(uint32_t delay_ms) noexcept {
    if (delay_ms < 0x8000U) {
        return static_cast<uint16_t>(delay_ms);
    }

    uint16_t best_code = 0x8000U;
    uint32_t best_distance = std::numeric_limits<uint32_t>::max();
    for (uint32_t code = 0x8000U; code <= 0xffffU; ++code) {
        const uint32_t decoded = decode_max_response_code(static_cast<uint16_t>(code));
        const uint32_t distance = decoded >= delay_ms ? decoded - delay_ms
                                                      : delay_ms - decoded;
        if (distance < best_distance) {
            best_distance = distance;
            best_code = static_cast<uint16_t>(code);
        }
        if (code == 0xffffU) break;
    }
    return best_code;
}

uint32_t decode_query_interval_code(uint8_t code) noexcept {
    if (code < 0x80U) {
        return code;
    }
    const uint32_t exponent = (code >> 4) & 0x07U;
    const uint32_t mantissa = code & 0x0fU;
    return (0x10U | mantissa) << (exponent + 3U);
}

uint8_t encode_query_interval_seconds(uint32_t seconds) noexcept {
    if (seconds < 0x80U) {
        return static_cast<uint8_t>(seconds);
    }

    uint8_t best_code = 0x80U;
    uint32_t best_distance = std::numeric_limits<uint32_t>::max();
    for (uint32_t code = 0x80U; code <= 0xffU; ++code) {
        const uint32_t decoded = decode_query_interval_code(static_cast<uint8_t>(code));
        const uint32_t distance = decoded >= seconds ? decoded - seconds
                                                     : seconds - decoded;
        if (distance < best_distance) {
            best_distance = distance;
            best_code = static_cast<uint8_t>(code);
        }
        if (code == 0xffU) break;
    }
    return best_code;
}

uint16_t compute_icmpv6_checksum(const Ipv6Address& source,
                                const Ipv6Address& destination,
                                const uint8_t* message,
                                size_t length) noexcept {
    uint8_t pseudo_header[40] = {};
    std::memcpy(pseudo_header, source.bytes().data(), 16);
    std::memcpy(pseudo_header + 16, destination.bytes().data(), 16);

    const uint32_t upper_length = static_cast<uint32_t>(length);
    pseudo_header[32] = static_cast<uint8_t>(upper_length >> 24);
    pseudo_header[33] = static_cast<uint8_t>(upper_length >> 16);
    pseudo_header[34] = static_cast<uint8_t>(upper_length >> 8);
    pseudo_header[35] = static_cast<uint8_t>(upper_length);
    pseudo_header[39] = ICMPV6_NEXT_HEADER;

    uint32_t sum = 0;
    add_checksum_bytes(sum, pseudo_header, sizeof(pseudo_header));
    add_checksum_bytes(sum, message, length);
    return finish_checksum(sum);
}

void set_icmpv6_checksum(std::vector<uint8_t>& packet,
                        const Ipv6Address& source,
                        const Ipv6Address& destination) noexcept {
    if (packet.size() < 4) {
        return;
    }
    packet[2] = 0;
    packet[3] = 0;
    const uint16_t checksum =
        compute_icmpv6_checksum(source, destination, packet.data(), packet.size());
    write_be16(packet.data() + 2, checksum);
}

bool verify_icmpv6_checksum(const uint8_t* packet,
                           size_t length,
                           const Ipv6Address& source,
                           const Ipv6Address& destination) noexcept {
    if (packet == nullptr || length < 4) {
        return false;
    }
    std::vector<uint8_t> normalized(packet, packet + length);
    normalized[2] = 0;
    normalized[3] = 0;
    const uint16_t expected = compute_icmpv6_checksum(
        source, destination, normalized.data(), normalized.size());
    return read_be16(packet + 2) == expected;
}

bool decode_query(const uint8_t* data,
                 size_t length,
                 QueryMessage& output,
                 std::string* error) {
    if (data == nullptr || length < 28) {
        return decode_failure(error, "MLD query is shorter than its 28-byte fixed header");
    }
    if (data[0] != MLD_QUERY_TYPE) {
        return decode_failure(error, "not an MLDv2 Listener Query");
    }

    QueryMessage query{};
    query.maximum_response_code = read_be16(data + 4);
    query.group = Ipv6Address::from_bytes(data + 8);

    const uint8_t flags = data[24];
    query.suppress_router_processing = (flags & 0x08U) != 0;
    query.robustness_variable = static_cast<uint8_t>(flags & 0x07U);
    query.query_interval_code = data[25];
    const uint16_t source_count = read_be16(data + 26);
    const size_t expected_length = 28U + static_cast<size_t>(source_count) * 16U;
    if (length != expected_length) {
        return decode_failure(error, "query length does not match Number of Sources");
    }

    query.sources.reserve(source_count);
    for (uint16_t index = 0; index < source_count; ++index) {
        query.sources.push_back(Ipv6Address::from_bytes(data + 28 + index * 16));
    }

    query.max_response_delay_ms = decode_max_response_code(query.maximum_response_code);
    query.query_interval_seconds = decode_query_interval_code(query.query_interval_code);
    output = std::move(query);
    return true;
}

bool decode_query(const std::vector<uint8_t>& packet,
                 QueryMessage& output,
                 std::string* error) {
    return decode_query(packet.data(), packet.size(), output, error);
}

bool encode_query(const QueryMessage& query,
                 std::vector<uint8_t>& output,
                 uint16_t checksum,
                 std::string* error) {
    if (query.sources.size() > 0xffffU) {
        return decode_failure(error, "too many query source addresses");
    }

    const size_t length = 28U + query.sources.size() * 16U;
    output.assign(length, 0);
    output[0] = MLD_QUERY_TYPE;
    output[1] = 0;
    write_be16(output.data() + 2, checksum);
    write_be16(output.data() + 4, query.maximum_response_code);
    std::memcpy(output.data() + 8, query.group.bytes().data(), 16);

    output[24] = static_cast<uint8_t>((query.suppress_router_processing ? 0x08U : 0U) |
                                      (query.robustness_variable & 0x07U));
    output[25] = query.query_interval_code;
    write_be16(output.data() + 26, static_cast<uint16_t>(query.sources.size()));

    for (size_t index = 0; index < query.sources.size(); ++index) {
        std::memcpy(output.data() + 28 + index * 16,
                    query.sources[index].bytes().data(), 16);
    }
    return true;
}

bool encode_query_icmpv6(const QueryMessage& query,
                         const Ipv6Address& source,
                         const Ipv6Address& destination,
                         std::vector<uint8_t>& output,
                         std::string* error) {
    if (!encode_query(query, output, 0, error)) {
        return false;
    }
    set_icmpv6_checksum(output, source, destination);
    return true;
}

bool decode_report(const uint8_t* data,
                  size_t length,
                  ReportMessage& output,
                  std::string* error) {
    if (data == nullptr || length < 8) {
        return decode_failure(error, "MLD report is shorter than its 8-byte header");
    }
    if (data[0] != MLD_REPORT_TYPE) {
        return decode_failure(error, "not an MLDv2 Listener Report");
    }

    const uint16_t record_count = read_be16(data + 6);
    ReportMessage report;
    report.records.reserve(record_count);

    size_t position = 8;
    for (uint16_t record_index = 0; record_index < record_count; ++record_index) {
        if (position + 20 > length) {
            return decode_failure(error, "truncated multicast address record");
        }

        ReportRecord record;
        const uint8_t record_type = data[position];
        switch (static_cast<ReportRecordType>(record_type)) {
            case ReportRecordType::IsInclude:
            case ReportRecordType::IsExclude:
            case ReportRecordType::ChangeToInclude:
            case ReportRecordType::ChangeToExclude:
            case ReportRecordType::AllowNewSources:
            case ReportRecordType::BlockOldSources:
                record.type = static_cast<ReportRecordType>(record_type);
                break;
            default:
                return decode_failure(error, "unsupported MLDv2 record type");
        }

        const uint8_t auxiliary_words = data[position + 1];
        const uint16_t source_count = read_be16(data + position + 2);
        record.group = Ipv6Address::from_bytes(data + position + 4);

        const size_t source_start = position + 20;
        const size_t source_bytes = static_cast<size_t>(source_count) * 16U;
        const size_t auxiliary_bytes = static_cast<size_t>(auxiliary_words) * 4U;
        const size_t record_end = source_start + source_bytes + auxiliary_bytes;
        if (record_end > length) {
            return decode_failure(error, "truncated source or auxiliary data");
        }

        record.sources.reserve(source_count);
        for (uint16_t source_index = 0; source_index < source_count; ++source_index) {
            record.sources.push_back(
                Ipv6Address::from_bytes(data + source_start + source_index * 16));
        }
        if (auxiliary_bytes != 0) {
            record.auxiliary_data.assign(data + source_start + source_bytes,
                                        data + record_end);
        }

        report.records.push_back(std::move(record));
        position = record_end;
    }

    if (position != length) {
        return decode_failure(error, "trailing bytes after MLD report records");
    }

    output = std::move(report);
    return true;
}

bool decode_report(const std::vector<uint8_t>& packet,
                  ReportMessage& output,
                  std::string* error) {
    return decode_report(packet.data(), packet.size(), output, error);
}

bool encode_report(const ReportMessage& report,
                  std::vector<uint8_t>& output,
                  uint16_t checksum,
                  std::string* error) {
    if (report.records.size() > 0xffffU) {
        return decode_failure(error, "too many report records");
    }

    size_t length = 8;
    for (const ReportRecord& record : report.records) {
        if (record.sources.size() > 0xffffU) {
            return decode_failure(error, "too many report sources");
        }
        if (record.auxiliary_data.size() % 4U != 0 ||
            record.auxiliary_data.size() / 4U > 0xffU) {
            return decode_failure(error, "auxiliary data length is invalid");
        }
        length += 20U + record.sources.size() * 16U + record.auxiliary_data.size();
    }

    output.assign(length, 0);
    output[0] = MLD_REPORT_TYPE;
    output[1] = 0;
    write_be16(output.data() + 2, checksum);
    write_be16(output.data() + 6, static_cast<uint16_t>(report.records.size()));

    size_t position = 8;
    for (const ReportRecord& record : report.records) {
        output[position] = static_cast<uint8_t>(record.type);
        output[position + 1] =
            static_cast<uint8_t>(record.auxiliary_data.size() / 4U);
        write_be16(output.data() + position + 2,
                   static_cast<uint16_t>(record.sources.size()));
        std::memcpy(output.data() + position + 4, record.group.bytes().data(), 16);

        size_t source_position = position + 20;
        for (size_t index = 0; index < record.sources.size(); ++index) {
            std::memcpy(output.data() + source_position + index * 16,
                        record.sources[index].bytes().data(), 16);
        }
        const size_t auxiliary_position = source_position + record.sources.size() * 16U;
        if (!record.auxiliary_data.empty()) {
            std::memcpy(output.data() + auxiliary_position,
                        record.auxiliary_data.data(),
                        record.auxiliary_data.size());
        }
        position = auxiliary_position + record.auxiliary_data.size();
    }
    return true;
}

bool encode_report_icmpv6(const ReportMessage& report,
                          const Ipv6Address& source,
                          const Ipv6Address& destination,
                          std::vector<uint8_t>& output,
                          std::string* error) {
    if (!encode_report(report, output, 0, error)) {
        return false;
    }
    set_icmpv6_checksum(output, source, destination);
    return true;
}

ReceptionProblem PacketContext::validate() const noexcept {
    if (!source.is_link_local() &&
        !(allow_unspecified_source && source.is_unspecified())) {
        return ReceptionProblem::InvalidSourceAddress;
    }
    if (hop_limit != 1) {
        return ReceptionProblem::BadHopLimit;
    }
    if (!router_alert_present) {
        return ReceptionProblem::MissingRouterAlert;
    }
    return ReceptionProblem::None;
}

bool is_mld_link_local_source(const Ipv6Address& source) noexcept {
    return source.is_link_local();
}

} // namespace mldv2
