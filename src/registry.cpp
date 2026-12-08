#include "autopath/registry.hpp"

#include <stdexcept>
#include <unordered_set>

#include "autopath/dns.hpp"

namespace autopath {

SearchConfig normalize_search_config(SearchConfig config) {
    SearchConfig out;
    out.ndots = config.ndots;
    std::unordered_set<std::string> seen;
    for (const std::string& domain : config.search_domains) {
        const std::string normalized = dns::normalize_name(domain);
        if (seen.insert(normalized).second) {
            out.search_domains.push_back(normalized);
        }
    }
    return out;
}

std::vector<std::string> build_search_candidates(std::string_view base,
                                                 const SearchConfig& config) {
    std::vector<std::string> candidates;
    std::unordered_set<std::string> seen;

    std::string normalized_base;
    try {
        normalized_base = dns::normalize_name(base);
    } catch (const std::invalid_argument&) {
        return candidates;
    }
    if (normalized_base.empty()) {
        return candidates;
    }

    auto add = [&](const std::string& candidate) {
        try {
            const std::string normalized = dns::normalize_name(candidate);
            if (normalized.empty() || !seen.insert(normalized).second) {
                return;
            }
            candidates.push_back(normalized);
        } catch (const std::invalid_argument&) {
            // A suffix expansion may exceed the 253-byte wire limit.  Such a
            // candidate cannot be represented and is simply not tried.
        }
    };

    const std::size_t dots = dns::dot_count(normalized_base);
    if (dots >= config.ndots) {
        add(normalized_base);
    }
    for (const std::string& domain : config.search_domains) {
        if (domain.empty()) {
            add(normalized_base);
        } else {
            add(dns::join_name(normalized_base, domain));
        }
    }
    if (dots < config.ndots) {
        add(normalized_base);
    }

    return candidates;
}

bool SearchPathRegistry::set(std::string_view ip_text, SearchConfig config) {
    const auto ip = IpAddress::parse(ip_text);
    if (!ip) {
        return false;
    }
    set(*ip, std::move(config));
    return true;
}

void SearchPathRegistry::set(const IpAddress& ip, SearchConfig config) {
    configs_[ip.to_string()] = normalize_search_config(std::move(config));
}

std::optional<SearchConfig> SearchPathRegistry::find(std::string_view ip_text) const {
    const auto ip = IpAddress::parse(ip_text);
    if (!ip) {
        return std::nullopt;
    }
    return find(*ip);
}

std::optional<SearchConfig> SearchPathRegistry::find(const IpAddress& ip) const {
    const auto it = configs_.find(ip.to_string());
    if (it == configs_.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool SearchPathRegistry::erase(std::string_view ip_text) {
    const auto ip = IpAddress::parse(ip_text);
    if (!ip) {
        return false;
    }
    return erase(*ip);
}

bool SearchPathRegistry::erase(const IpAddress& ip) {
    return configs_.erase(ip.to_string()) != 0;
}

void SearchPathRegistry::clear() noexcept {
    configs_.clear();
}

} // namespace autopath
