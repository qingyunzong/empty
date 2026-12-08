#include "autopath/dns.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

#include "autopath/ip.hpp"

namespace autopath {
namespace dns {
namespace {

constexpr std::size_t kHeaderSize = 12;
constexpr std::size_t kMaxNameBytes = 253;
constexpr std::size_t kMaxLabelBytes = 63;

std::uint16_t read_u16(const std::vector<std::uint8_t>& data, std::size_t offset) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[offset]) << 8) |
                                      data[offset + 1]);
}

std::uint32_t read_u32(const std::vector<std::uint8_t>& data, std::size_t offset) {
    return (static_cast<std::uint32_t>(data[offset]) << 24) |
           (static_cast<std::uint32_t>(data[offset + 1]) << 16) |
           (static_cast<std::uint32_t>(data[offset + 2]) << 8) |
           static_cast<std::uint32_t>(data[offset + 3]);
}

void write_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value & 0xff));
}

void write_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
    out.push_back(static_cast<std::uint8_t>(value & 0xff));
}

void patch_u16(std::vector<std::uint8_t>& out, std::size_t offset, std::uint16_t value) {
    out[offset] = static_cast<std::uint8_t>(value >> 8);
    out[offset + 1] = static_cast<std::uint8_t>(value & 0xff);
}

char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

struct DecodedName {
    std::string presentation;
    std::string canonical;
    std::uint16_t label_count = 0;
    std::size_t next = 0;
};

ParseError decode_name(const std::vector<std::uint8_t>& data, std::size_t offset,
                       DecodedName& out) {
    if (offset >= data.size()) {
        return ParseError::Truncated;
    }
    std::size_t pos = offset;
    std::size_t next = 0;
    bool jumped = false;
    unsigned jumps = 0;
    std::size_t label_bytes = 0;
    std::uint16_t labels = 0;
    out.presentation.clear();

    while (true) {
        if (pos >= data.size()) {
            return ParseError::Truncated;
        }
        const std::uint8_t head = data[pos];
        if (head == 0) {
            ++pos;
            if (!jumped) {
                next = pos;
            }
            break;
        }
        if ((head & 0xc0U) == 0xc0U) {
            if (pos + 1 >= data.size()) {
                return ParseError::Truncated;
            }
            const std::size_t pointer =
                (static_cast<std::size_t>(head & 0x3fU) << 8) | data[pos + 1];
            // Compression pointers must target a prior domain name.  This
            // guarantees termination and rejects self/forward loops.
            if (pointer < kHeaderSize || pointer >= pos) {
                return ParseError::BadPointer;
            }
            if (++jumps > 128) {
                return ParseError::PointerLoop;
            }
            if (!jumped) {
                next = pos + 2;
            }
            jumped = true;
            pos = pointer;
            continue;
        }
        if (head >= 64) {
            // 64..127 look like an overlong label; 128..191 are a reserved
            // label type.  Both are rejected before any length arithmetic.
            return head < 128 ? ParseError::LabelTooLong
                              : ParseError::ReservedLabel;
        }
        const std::size_t length = head;
        if (length > kMaxLabelBytes) {
            return ParseError::LabelTooLong;
        }
        if (pos + 1 + length > data.size()) {
            return ParseError::Truncated;
        }
        for (std::size_t i = 0; i < length; ++i) {
            const std::uint8_t c = data[pos + 1 + i];
            if (c == 0 || c == static_cast<std::uint8_t>('.')) {
                return ParseError::BadName;
            }
        }
        if (labels != 0) {
            out.presentation.push_back('.');
        }
        out.presentation.append(
            reinterpret_cast<const char*>(data.data() + pos + 1), length);
        label_bytes += length;
        ++labels;
        const std::size_t textual = label_bytes + static_cast<std::size_t>(labels - 1);
        if (textual > kMaxNameBytes) {
            return ParseError::NameTooLong;
        }
        // 253 presentation bytes + final root octet == 255 wire bytes.
        if (label_bytes + labels + 1 > 255) {
            return ParseError::NameTooLong;
        }
        pos += 1 + length;
    }

    out.label_count = labels;
    out.next = next;
    out.canonical = canonicalize(out.presentation);
    return ParseError::None;
}

ParseError encode_name(std::vector<std::uint8_t>& out, std::string_view name) {
    std::string value(name);
    if (value == ".") {
        value.clear();
    } else if (!value.empty() && value.back() == '.') {
        value.pop_back();
    }
    if (value.empty()) {
        out.push_back(0);
        return ParseError::None;
    }

    std::size_t start = 0;
    std::size_t total = 0;
    std::size_t labels = 0;
    while (true) {
        const std::size_t dot = value.find('.', start);
        const std::string_view label =
            dot == std::string::npos ? std::string_view(value).substr(start)
                                     : std::string_view(value).substr(start, dot - start);
        if (label.empty() || label.size() > kMaxLabelBytes) {
            return ParseError::BadName;
        }
        total += label.size();
        ++labels;
        if (total + labels - 1 > kMaxNameBytes) {
            return ParseError::NameTooLong;
        }
        out.push_back(static_cast<std::uint8_t>(label.size()));
        out.insert(out.end(), label.begin(), label.end());
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }
    out.push_back(0);
    return ParseError::None;
}

ParseError parse_rr(const std::vector<std::uint8_t>& data, std::size_t offset,
                    Record& record, std::size_t& next) {
    DecodedName owner;
    const ParseError name_error = decode_name(data, offset, owner);
    if (name_error != ParseError::None) {
        return name_error;
    }
    if (owner.next + 10 > data.size()) {
        return ParseError::Truncated;
    }

    record.name = owner.presentation;
    record.type = read_u16(data, owner.next);
    record.rclass = read_u16(data, owner.next + 2);
    record.ttl = read_u32(data, owner.next + 4);
    const std::uint16_t rdlength = read_u16(data, owner.next + 8);
    const std::size_t rdata_start = owner.next + 10;
    const std::size_t rdata_end = rdata_start + rdlength;
    if (rdata_end > data.size()) {
        return ParseError::Truncated;
    }

    record.ipv4 = {};
    record.ipv6 = {};
    record.target.clear();
    record.srv_data = {};
    record.text.clear();
    record.raw.clear();

    switch (record.type) {
    case TypeA: {
        if (rdlength != 4) {
            return ParseError::BadRdata;
        }
        std::memcpy(record.ipv4.data(), data.data() + rdata_start, 4);
        break;
    }
    case TypeAAAA: {
        if (rdlength != 16) {
            return ParseError::BadRdata;
        }
        std::memcpy(record.ipv6.data(), data.data() + rdata_start, 16);
        break;
    }
    case TypeCNAME:
    case TypeNS:
    case TypePTR: {
        DecodedName target;
        const ParseError target_error = decode_name(data, rdata_start, target);
        if (target_error != ParseError::None) {
            return target_error;
        }
        if (target.next != rdata_end) {
            return ParseError::BadRdata;
        }
        record.target = target.canonical;
        break;
    }
    case TypeSRV: {
        if (rdlength < 7) {
            return ParseError::BadRdata;
        }
        record.srv_data.priority = read_u16(data, rdata_start);
        record.srv_data.weight = read_u16(data, rdata_start + 2);
        record.srv_data.port = read_u16(data, rdata_start + 4);
        DecodedName target;
        const ParseError target_error = decode_name(data, rdata_start + 6, target);
        if (target_error != ParseError::None) {
            return target_error;
        }
        if (target.next != rdata_end) {
            return ParseError::BadRdata;
        }
        record.srv_data.target = target.canonical;
        record.target = target.canonical;
        break;
    }
    case TypeTXT: {
        std::size_t pos = rdata_start;
        while (pos < rdata_end) {
            const std::uint8_t length = data[pos++];
            if (pos + length > rdata_end) {
                return ParseError::BadRdata;
            }
            record.text.append(
                reinterpret_cast<const char*>(data.data() + pos), length);
            pos += length;
        }
        break;
    }
    default: {
        record.raw.assign(data.begin() + static_cast<std::ptrdiff_t>(rdata_start),
                          data.begin() + static_cast<std::ptrdiff_t>(rdata_end));
        break;
    }
    }

    next = rdata_end;
    return ParseError::None;
}

MessageParseResult parse_message_internal(const std::vector<std::uint8_t>& packet) {
    MessageParseResult result;
    if (packet.size() < kHeaderSize) {
        result.error = ParseError::TooShort;
        return result;
    }

    ParsedMessage& message = result.message;
    message.header.id = read_u16(packet, 0);
    message.header.flags = read_u16(packet, 2);
    message.header.qdcount = read_u16(packet, 4);
    message.header.ancount = read_u16(packet, 6);
    message.header.nscount = read_u16(packet, 8);
    message.header.arcount = read_u16(packet, 10);

    std::size_t offset = kHeaderSize;
    for (std::uint16_t i = 0; i < message.header.qdcount; ++i) {
        DecodedName decoded;
        const ParseError error = decode_name(packet, offset, decoded);
        if (error != ParseError::None) {
            result.error = error;
            result.error_offset = offset;
            return result;
        }
        if (decoded.next + 4 > packet.size()) {
            result.error = ParseError::Truncated;
            result.error_offset = decoded.next;
            return result;
        }
        Question question;
        question.name = decoded.presentation;
        question.canonical = decoded.canonical;
        question.qtype = read_u16(packet, decoded.next);
        question.qclass = read_u16(packet, decoded.next + 2);
        message.questions.push_back(std::move(question));
        offset = decoded.next + 4;
    }

    auto parse_section = [&](std::uint16_t count, std::vector<Record>& out) {
        for (std::uint16_t i = 0; i < count; ++i) {
            Record record;
            std::size_t next = 0;
            const ParseError error = parse_rr(packet, offset, record, next);
            if (error != ParseError::None) {
                result.error = error;
                result.error_offset = offset;
                return false;
            }
            offset = next;
            out.push_back(std::move(record));
        }
        return true;
    };

    if (!parse_section(message.header.ancount, message.answers) ||
        !parse_section(message.header.nscount, message.authorities) ||
        !parse_section(message.header.arcount, message.additionals)) {
        return result;
    }

    if (offset != packet.size()) {
        result.error = ParseError::TrailingData;
        result.error_offset = offset;
        return result;
    }

    result.ok = true;
    return result;
}

void append_record(std::vector<std::uint8_t>& out, const Record& record) {
    const ParseError name_error = encode_name(out, record.name);
    if (name_error != ParseError::None) {
        throw std::invalid_argument("invalid record owner name");
    }
    write_u16(out, record.type);
    write_u16(out, record.rclass);
    write_u32(out, record.ttl);
    const std::size_t length_offset = out.size();
    write_u16(out, 0);

    const std::size_t rdata_start = out.size();
    switch (record.type) {
    case TypeA:
        out.insert(out.end(), record.ipv4.begin(), record.ipv4.end());
        break;
    case TypeAAAA:
        out.insert(out.end(), record.ipv6.begin(), record.ipv6.end());
        break;
    case TypeCNAME:
    case TypeNS:
    case TypePTR: {
        if (record.target.empty()) {
            throw std::invalid_argument("empty target for name-bearing record");
        }
        if (encode_name(out, record.target) != ParseError::None) {
            throw std::invalid_argument("invalid record target name");
        }
        break;
    }
    case TypeSRV: {
        write_u16(out, record.srv_data.priority);
        write_u16(out, record.srv_data.weight);
        write_u16(out, record.srv_data.port);
        if (encode_name(out, record.srv_data.target) != ParseError::None) {
            throw std::invalid_argument("invalid SRV target name");
        }
        break;
    }
    case TypeTXT: {
        if (record.text.empty()) {
            out.push_back(0);
        } else {
            std::size_t start = 0;
            while (start < record.text.size()) {
                const std::size_t chunk =
                    std::min<std::size_t>(255, record.text.size() - start);
                out.push_back(static_cast<std::uint8_t>(chunk));
                out.insert(out.end(), record.text.begin() + static_cast<std::ptrdiff_t>(start),
                           record.text.begin() + static_cast<std::ptrdiff_t>(start + chunk));
                start += chunk;
            }
        }
        break;
    }
    default:
        out.insert(out.end(), record.raw.begin(), record.raw.end());
        break;
    }

    if (out.size() - rdata_start > 65535) {
        throw std::invalid_argument("RDATA too large");
    }
    patch_u16(out, length_offset,
              static_cast<std::uint16_t>(out.size() - rdata_start));
}

} // namespace

const char* to_string(ParseError error) noexcept {
    switch (error) {
    case ParseError::None:
        return "none";
    case ParseError::TooShort:
        return "too-short";
    case ParseError::Truncated:
        return "truncated";
    case ParseError::NotQuery:
        return "not-a-query";
    case ParseError::BadOpcode:
        return "bad-opcode";
    case ParseError::BadQuestionCount:
        return "bad-question-count";
    case ParseError::BadSectionCount:
        return "bad-section-count";
    case ParseError::BadName:
        return "bad-name";
    case ParseError::LabelTooLong:
        return "label-too-long";
    case ParseError::NameTooLong:
        return "name-too-long";
    case ParseError::ReservedLabel:
        return "reserved-label";
    case ParseError::BadPointer:
        return "bad-pointer";
    case ParseError::PointerLoop:
        return "pointer-loop";
    case ParseError::BadRdata:
        return "bad-rdata";
    case ParseError::TrailingData:
        return "trailing-data";
    case ParseError::BadFlags:
        return "bad-flags";
    }
    return "unknown";
}

const char* to_string(Rcode rcode) noexcept {
    switch (rcode) {
    case Rcode::NoError:
        return "NOERROR";
    case Rcode::FormErr:
        return "FORMERR";
    case Rcode::ServFail:
        return "SERVFAIL";
    case Rcode::NxDomain:
        return "NXDOMAIN";
    case Rcode::NotImp:
        return "NOTIMP";
    case Rcode::Refused:
        return "REFUSED";
    }
    return "UNKNOWN";
}

std::string canonicalize(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        out.push_back(ascii_lower(c));
    }
    return out;
}

std::string normalize_name(std::string_view name) {
    std::string value(name);
    if (value == ".") {
        return {};
    }
    if (!value.empty() && value.back() == '.') {
        value.pop_back();
    }
    if (value.empty()) {
        return {};
    }

    std::size_t start = 0;
    std::size_t total = 0;
    std::size_t labels = 0;
    while (true) {
        const std::size_t dot = value.find('.', start);
        const std::size_t end = dot == std::string::npos ? value.size() : dot;
        const std::size_t length = end - start;
        if (length == 0) {
            throw std::invalid_argument("empty label");
        }
        if (length > kMaxLabelBytes) {
            throw std::invalid_argument("label exceeds 63 bytes");
        }
        total += length;
        ++labels;
        if (total + labels - 1 > kMaxNameBytes) {
            throw std::invalid_argument("name exceeds 253 bytes");
        }
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }
    return canonicalize(value);
}

bool valid_name(std::string_view name) noexcept {
    try {
        (void)normalize_name(name);
        return true;
    } catch (...) {
        return false;
    }
}

std::size_t dot_count(std::string_view name) noexcept {
    std::size_t dots = 0;
    for (char c : name) {
        if (c == '.') {
            ++dots;
        }
    }
    return dots;
}

bool has_suffix(std::string_view name, std::string_view suffix) noexcept {
    if (suffix.empty() || name.size() <= suffix.size()) {
        return false;
    }
    const std::size_t offset = name.size() - suffix.size();
    return name[offset - 1] == '.' && name.compare(offset, suffix.size(), suffix) == 0;
}

std::string join_name(std::string_view prefix, std::string_view suffix) {
    if (suffix.empty() || suffix == ".") {
        return std::string(prefix);
    }
    if (prefix.empty() || prefix == ".") {
        return std::string(suffix);
    }
    std::string out(prefix);
    out.push_back('.');
    out.append(suffix);
    return out;
}

Record Record::a(std::string name, std::string ipv4_text, std::uint32_t ttl) {
    const auto ip = IpAddress::parse(ipv4_text);
    if (!ip || ip->is_v6) {
        throw std::invalid_argument("invalid IPv4 address");
    }
    Record record;
    record.name = normalize_name(name);
    record.type = TypeA;
    record.ttl = ttl;
    for (std::size_t i = 0; i < 4; ++i) {
        record.ipv4[i] = ip->bytes[i];
    }
    return record;
}

Record Record::aaaa(std::string name, std::string ipv6_text, std::uint32_t ttl) {
    const auto ip = IpAddress::parse(ipv6_text);
    if (!ip || !ip->is_v6) {
        throw std::invalid_argument("invalid IPv6 address");
    }
    Record record;
    record.name = normalize_name(name);
    record.type = TypeAAAA;
    record.ttl = ttl;
    record.ipv6 = ip->bytes;
    return record;
}

Record Record::cname(std::string name, std::string target, std::uint32_t ttl) {
    Record record;
    record.name = normalize_name(name);
    record.target = normalize_name(target);
    if (record.target.empty()) {
        throw std::invalid_argument("CNAME target must not be empty");
    }
    record.type = TypeCNAME;
    record.ttl = ttl;
    return record;
}

Record Record::srv(std::string name, std::uint16_t priority, std::uint16_t weight,
                  std::uint16_t port, std::string target, std::uint32_t ttl) {
    Record record;
    record.name = normalize_name(name);
    record.srv_data.priority = priority;
    record.srv_data.weight = weight;
    record.srv_data.port = port;
    record.srv_data.target = target == "." ? std::string() : normalize_name(target);
    record.target = record.srv_data.target;
    record.type = TypeSRV;
    record.ttl = ttl;
    return record;
}

Record Record::txt(std::string name, std::string text, std::uint32_t ttl) {
    Record record;
    record.name = normalize_name(name);
    record.type = TypeTXT;
    record.ttl = ttl;
    record.text = std::move(text);
    return record;
}

QueryParseResult parse_query(const std::vector<std::uint8_t>& packet) {
    QueryParseResult result;
    MessageParseResult parsed = parse_message_internal(packet);
    if (!parsed.ok) {
        result.error = parsed.error;
        result.error_offset = parsed.error_offset;
        return result;
    }

    const Header& header = parsed.message.header;
    if ((header.flags & FlagQR) != 0) {
        result.error = ParseError::NotQuery;
        return result;
    }
    if ((header.flags & FlagOpcodeMask) != 0) {
        result.error = ParseError::BadOpcode;
        return result;
    }
    if ((header.flags & 0x0040U) != 0) {
        result.error = ParseError::BadFlags;
        return result;
    }
    if (header.qdcount != 1) {
        result.error = ParseError::BadQuestionCount;
        return result;
    }
    if (header.ancount != 0 || header.nscount != 0) {
        result.error = ParseError::BadSectionCount;
        return result;
    }

    result.query.header = header;
    result.query.question = parsed.message.questions.front();
    result.ok = true;
    return result;
}

MessageParseResult parse_message(const std::vector<std::uint8_t>& packet) {
    return parse_message_internal(packet);
}

std::vector<std::uint8_t> encode_query(std::uint16_t id, std::string_view qname,
                                       std::uint16_t qtype, std::uint16_t qclass,
                                       std::uint16_t flags) {
    std::vector<std::uint8_t> out;
    write_u16(out, id);
    write_u16(out, static_cast<std::uint16_t>(
                       flags & (FlagQR | FlagOpcodeMask | FlagRD | FlagCD | FlagAD)));
    write_u16(out, 1);
    write_u16(out, 0);
    write_u16(out, 0);
    write_u16(out, 0);
    if (encode_name(out, qname) != ParseError::None) {
        throw std::invalid_argument("invalid query name");
    }
    write_u16(out, qtype);
    write_u16(out, qclass);
    return out;
}

std::vector<std::uint8_t> encode_response(const Query& query, Rcode rcode,
                                          const std::vector<Record>& answers,
                                          bool authoritative,
                                          bool recursion_available) {
    std::vector<std::uint8_t> out;
    write_u16(out, query.header.id);
    std::uint16_t flags = static_cast<std::uint16_t>(
        query.header.flags & (FlagOpcodeMask | FlagRD | FlagCD));
    flags |= FlagQR;
    if (authoritative) {
        flags |= FlagAA;
    }
    if (recursion_available) {
        flags |= FlagRA;
    }
    flags |= static_cast<std::uint16_t>(rcode);
    write_u16(out, flags);
    write_u16(out, 1);
    if (answers.size() > 65535) {
        throw std::invalid_argument("too many answers");
    }
    write_u16(out, static_cast<std::uint16_t>(answers.size()));
    write_u16(out, 0);
    write_u16(out, 0);

    if (encode_name(out, query.question.name) != ParseError::None) {
        throw std::invalid_argument("invalid question name");
    }
    write_u16(out, query.question.qtype);
    write_u16(out, query.question.qclass);

    for (const Record& record : answers) {
        append_record(out, record);
    }
    return out;
}

} // namespace dns
} // namespace autopath
