#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace autopath {
namespace dns {

enum class Rcode : std::uint8_t {
    NoError = 0,
    FormErr = 1,
    ServFail = 2,
    NxDomain = 3,
    NotImp = 4,
    Refused = 5,
};

enum : std::uint16_t {
    TypeA = 1,
    TypeNS = 2,
    TypeCNAME = 5,
    TypeSOA = 6,
    TypePTR = 12,
    TypeMX = 15,
    TypeTXT = 16,
    TypeAAAA = 28,
    TypeSRV = 33,
    TypeOPT = 41,
    TypeANY = 255,

    ClassIN = 1,
    ClassANY = 255,
};

enum : std::uint16_t {
    FlagQR = 0x8000,
    FlagAA = 0x0400,
    FlagTC = 0x0200,
    FlagRD = 0x0100,
    FlagRA = 0x0080,
    FlagAD = 0x0020,
    FlagCD = 0x0010,
    FlagOpcodeMask = 0x7800,
    FlagRcodeMask = 0x000F,
};

enum class ParseError {
    None,
    TooShort,
    Truncated,
    NotQuery,
    BadOpcode,
    BadQuestionCount,
    BadSectionCount,
    BadName,
    LabelTooLong,
    NameTooLong,
    ReservedLabel,
    BadPointer,
    PointerLoop,
    BadRdata,
    TrailingData,
    BadFlags,
};

const char* to_string(ParseError error) noexcept;
const char* to_string(Rcode rcode) noexcept;

// Canonical internal name form: lower-case, no trailing dot, root is "".
std::string canonicalize(std::string_view name);

// Strips an optional trailing dot, lower-cases ASCII, and validates the
// presentation form (labels <= 63 bytes, whole name <= 253 bytes).
// Throws std::invalid_argument for malformed names.
std::string normalize_name(std::string_view name);

bool valid_name(std::string_view name) noexcept;

std::size_t dot_count(std::string_view name) noexcept;

// Label-boundary suffix test.  Empty suffixes never match.
bool has_suffix(std::string_view name, std::string_view suffix) noexcept;

// Join two canonical names.  A root/empty suffix returns prefix unchanged.
std::string join_name(std::string_view prefix, std::string_view suffix);

struct SrvRData {
    std::uint16_t priority = 0;
    std::uint16_t weight = 0;
    std::uint16_t port = 0;
    std::string target;
};

struct Record {
    std::string name; // owner name
    std::uint16_t type = 0;
    std::uint16_t rclass = ClassIN;
    std::uint32_t ttl = 0;

    std::array<std::uint8_t, 4> ipv4{};
    std::array<std::uint8_t, 16> ipv6{};
    std::string target; // CNAME / NS / PTR / SRV
    SrvRData srv_data{};
    std::string text; // TXT
    std::vector<std::uint8_t> raw; // unknown RDATA

    static Record a(std::string name, std::string ipv4_text, std::uint32_t ttl = 30);
    static Record aaaa(std::string name, std::string ipv6_text, std::uint32_t ttl = 30);
    static Record cname(std::string name, std::string target, std::uint32_t ttl = 30);
    static Record srv(std::string name, std::uint16_t priority, std::uint16_t weight,
                      std::uint16_t port, std::string target, std::uint32_t ttl = 30);
    static Record txt(std::string name, std::string text, std::uint32_t ttl = 30);
};

struct Header {
    std::uint16_t id = 0;
    std::uint16_t flags = 0;
    std::uint16_t qdcount = 0;
    std::uint16_t ancount = 0;
    std::uint16_t nscount = 0;
    std::uint16_t arcount = 0;
};

struct Question {
    std::string name; // original presentation form
    std::string canonical; // lower-case lookup form
    std::uint16_t qtype = 0;
    std::uint16_t qclass = ClassIN;
};

struct Query {
    Header header;
    Question question;
};

struct ParsedMessage {
    Header header;
    std::vector<Question> questions;
    std::vector<Record> answers;
    std::vector<Record> authorities;
    std::vector<Record> additionals;
};

struct QueryParseResult {
    bool ok = false;
    ParseError error = ParseError::None;
    std::size_t error_offset = 0;
    Query query;
};

struct MessageParseResult {
    bool ok = false;
    ParseError error = ParseError::None;
    std::size_t error_offset = 0;
    ParsedMessage message;
};

QueryParseResult parse_query(const std::vector<std::uint8_t>& packet);
MessageParseResult parse_message(const std::vector<std::uint8_t>& packet);

// Builds a standard recursive query.  Throws std::invalid_argument when the
// name is not a valid presentation name.
std::vector<std::uint8_t> encode_query(std::uint16_t id, std::string_view qname,
                                       std::uint16_t qtype,
                                       std::uint16_t qclass = ClassIN,
                                       std::uint16_t flags = FlagRD);

// Builds a response.  The question is echoed byte-for-byte in presentation
// form, the request ID is preserved, and opcode/RD/CD are copied.  Owner names
// in answers are emitted without compression.
std::vector<std::uint8_t> encode_response(const Query& query, Rcode rcode,
                                          const std::vector<Record>& answers,
                                          bool authoritative,
                                          bool recursion_available = true);

} // namespace dns
} // namespace autopath
