#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "autopath/dns.hpp"

namespace autopath {

struct ZoneLookupResult {
    dns::Rcode rcode = dns::Rcode::NxDomain;
    bool authoritative = false;
    bool positive = false; // terminal RRset for qtype was found
    bool loop = false;
    std::vector<dns::Record> answers; // CNAME chain and terminal records
    std::vector<std::string> chain; // canonical names traversed in-zone
    std::optional<std::string> external_target; // CNAME target outside authority
};

// Pluggable authoritative cluster zone store.  Supports exact records,
// wildcard owners (*.example), CNAME chain following, and empty non-terminals.
class ZoneStore {
public:
    ZoneStore() = default;
    explicit ZoneStore(std::vector<std::string> apices);

    void add_zone(std::string apex);
    void add_record(dns::Record record);

    bool is_authoritative_for(std::string_view name) const;
    ZoneLookupResult lookup(std::string_view name, std::uint16_t qtype,
                            std::uint16_t qclass = dns::ClassIN) const;

    bool empty() const noexcept { return records_.empty() && apices_.empty(); }
    std::size_t record_count() const noexcept;
    std::vector<std::string> apices() const;

private:
    struct Match {
        bool found = false;
        bool wildcard = false;
        const std::vector<dns::Record>* records = nullptr;
    };

    Match find_match(std::string_view name) const;
    bool node_exists(std::string_view name) const;
    bool apex_matches(std::string_view name) const;
    std::optional<std::string> closest_encloser(std::string_view name) const;
    void mark_node(std::string_view name);

    std::unordered_map<std::string, std::vector<dns::Record>> records_;
    std::unordered_set<std::string> nodes_;
    std::vector<std::string> apices_;
    std::size_t record_count_ = 0;
};

} // namespace autopath
