#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "autopath/dns.hpp"
#include "autopath/ip.hpp"
#include "autopath/registry.hpp"
#include "autopath/zone.hpp"

namespace autopath {

struct UpstreamAnswer {
    dns::Rcode rcode = dns::Rcode::NxDomain;
    std::vector<dns::Record> answers;
};

// Pluggable recursive upstream.  It is called with canonical qname, qtype and
// qclass.  Exceptions are converted into SERVFAIL by the engine.
using UpstreamResolver =
    std::function<UpstreamAnswer(const std::string& qname, std::uint16_t qtype, std::uint16_t qclass)>;

struct EngineOptions {
    bool enabled = true;
    std::uint32_t synthesized_cname_ttl = 30;
    unsigned max_cname_hops = 16;
};

enum class HandleStatus {
    Responded,
    Malformed, // packet rejected; no response is emitted
};

struct HandleResult {
    HandleStatus status = HandleStatus::Responded;
    dns::ParseError parse_error = dns::ParseError::None;
    bool dropped = false;
    std::vector<std::uint8_t> response;
    dns::Rcode rcode = dns::Rcode::NoError;

    std::size_t backend_queries = 0; // zone lookups + upstream callbacks
    std::size_t candidates_tried = 0;
    std::vector<std::string> attempted_names;

    bool autopath_applied = false;
    bool synthesized_cname = false;
    std::string base_name;
    std::string resolved_name;

    bool responded() const noexcept {
        return status == HandleStatus::Responded && !response.empty();
    }
};

class AutopathEngine {
public:
    AutopathEngine(const SearchPathRegistry& registry, const ZoneStore& zones,
                   UpstreamResolver upstream = {}, EngineOptions options = {});

    void set_upstream(UpstreamResolver upstream);
    void set_options(EngineOptions options) noexcept { options_ = options; }
    const EngineOptions& options() const noexcept { return options_; }

    HandleResult handle(const std::vector<std::uint8_t>& packet,
                        std::string_view source_ip) const;
    HandleResult handle(const std::vector<std::uint8_t>& packet,
                        const IpAddress& source_ip) const;

private:
    struct Resolved;

    struct SearchContext {
        std::string base;
        std::vector<std::string> sequence;
        std::size_t position = 0;
    };

    std::optional<SearchContext> suffix_context(std::string_view qname,
                                                const SearchConfig& config) const;

    Resolved resolve_name(std::string_view name, std::uint16_t qtype,
                          std::uint16_t qclass, unsigned depth,
                          std::vector<std::string>& visited,
                          HandleResult& result) const;

    static bool validate_answers(std::string_view start,
                                 const std::vector<dns::Record>& answers,
                                 unsigned max_hops);

    HandleResult finish(const dns::Query& query, const Resolved& resolved,
                        HandleResult result) const;

    HandleResult finish_error(const dns::Query& query, dns::Rcode rcode,
                              std::vector<dns::Record> answers,
                              bool authoritative, HandleResult result) const;

    HandleResult handle_impl(const std::vector<std::uint8_t>& packet,
                             const SearchConfig* config) const;

    const SearchPathRegistry& registry_;
    const ZoneStore& zones_;
    UpstreamResolver upstream_;
    EngineOptions options_;
};

} // namespace autopath
