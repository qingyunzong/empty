#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "autopath/ip.hpp"

namespace autopath {

// Per-Pod resolver configuration.  Search domains are stored in canonical
// internal form (lower-case, no trailing dot, root == "").
struct SearchConfig {
    std::vector<std::string> search_domains;
    unsigned ndots = 5;
};

// The client-equivalent resolv.conf search sequence for a base name.  ndots
// decides whether the base name is tried before or after the search suffixes;
// the root candidate (base name as-is) is always present, exactly once, at
// the end when the base is expanded.
std::vector<std::string> build_search_candidates(std::string_view base,
                                                 const SearchConfig& config);

class SearchPathRegistry {
public:
    // Returns false when the IP is not parseable.  Throws std::invalid_argument
    // for an invalid search configuration (bad name, label > 63, name > 253).
    bool set(std::string_view ip_text, SearchConfig config);
    void set(const IpAddress& ip, SearchConfig config);

    std::optional<SearchConfig> find(std::string_view ip_text) const;
    std::optional<SearchConfig> find(const IpAddress& ip) const;

    bool erase(std::string_view ip_text);
    bool erase(const IpAddress& ip);

    void clear() noexcept;
    std::size_t size() const noexcept { return configs_.size(); }

private:
    std::unordered_map<std::string, SearchConfig> configs_;
};

// Normalises search domains and removes duplicates while preserving order.
SearchConfig normalize_search_config(SearchConfig config);

} // namespace autopath
