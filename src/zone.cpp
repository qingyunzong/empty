#include "autopath/zone.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace autopath {
namespace {

constexpr unsigned kMaxZoneCnameHops = 64;

bool contains_wildcard(std::string_view name) {
    return name == "*" || (name.size() > 2 && name.compare(0, 2, "*.") == 0);
}

bool has_bad_wildcard(std::string_view name) {
    const std::size_t star = name.find('*');
    if (star == std::string_view::npos) {
        return false;
    }
    if (!contains_wildcard(name)) {
        return true;
    }
    // Only the left-most label may be a wildcard.
    return name.find('*', 1) != std::string_view::npos;
}

} // namespace

ZoneStore::ZoneStore(std::vector<std::string> apices) {
    for (const std::string& apex : apices) {
        add_zone(apex);
    }
}

void ZoneStore::add_zone(std::string apex) {
    const std::string normalized = dns::normalize_name(apex);
    mark_node(normalized);
    if (std::find(apices_.begin(), apices_.end(), normalized) == apices_.end()) {
        apices_.push_back(normalized);
    }
}

void ZoneStore::add_record(dns::Record record) {
    record.name = dns::normalize_name(record.name);
    if (has_bad_wildcard(record.name)) {
        throw std::invalid_argument("wildcard must be the left-most label");
    }
    if (record.rclass != dns::ClassIN) {
        throw std::invalid_argument("only IN records are supported");
    }

    switch (record.type) {
    case dns::TypeCNAME:
        record.target = dns::normalize_name(record.target);
        if (record.target.empty()) {
            throw std::invalid_argument("CNAME target must not be empty");
        }
        break;
    case dns::TypeNS:
    case dns::TypePTR:
        record.target = dns::normalize_name(record.target);
        if (record.target.empty()) {
            throw std::invalid_argument("name-bearing record target must not be empty");
        }
        break;
    case dns::TypeSRV:
        record.srv_data.target =
            record.srv_data.target == "." ? std::string()
                                          : dns::normalize_name(record.srv_data.target);
        record.target = record.srv_data.target;
        break;
    default:
        break;
    }

    mark_node(record.name);
    records_[record.name].push_back(std::move(record));
    ++record_count_;
}

bool ZoneStore::apex_matches(std::string_view name) const {
    for (const std::string& apex : apices_) {
        if (apex.empty()) {
            return true;
        }
        if (name == apex || dns::has_suffix(name, apex)) {
            return true;
        }
    }
    return false;
}

void ZoneStore::mark_node(std::string_view name) {
    std::string current(name);
    while (true) {
        nodes_.insert(current);
        if (current.empty()) {
            return;
        }
        const std::size_t dot = current.find('.');
        if (dot == std::string::npos) {
            current.clear();
        } else {
            current.erase(0, dot + 1);
        }
    }
}

bool ZoneStore::node_exists(std::string_view name) const {
    return nodes_.find(std::string(name)) != nodes_.end();
}

std::optional<std::string> ZoneStore::closest_encloser(std::string_view name) const {
    std::string current(name);
    while (true) {
        // Strip the left-most label: the parent of a.b.example.com is
        // b.example.com.
        const std::size_t dot = current.find('.');
        if (dot == std::string::npos) {
            current.clear();
        } else {
            current.erase(0, dot + 1);
        }
        if (node_exists(current)) {
            return current;
        }
        if (current.empty()) {
            return std::nullopt;
        }
    }
}

ZoneStore::Match ZoneStore::find_match(std::string_view name) const {
    Match match;
    const auto exact = records_.find(std::string(name));
    if (exact != records_.end()) {
        match.found = true;
        match.records = &exact->second;
        return match;
    }

    if (node_exists(name)) {
        // Existing node / empty non-terminal: NODATA, and wildcards are
        // suppressed by the exact existence of the name.
        match.found = true;
        return match;
    }

    const auto encloser = closest_encloser(name);
    if (encloser) {
        const std::string wildcard = encloser->empty() ? std::string("*") : "*." + *encloser;
        const auto found = records_.find(wildcard);
        if (found != records_.end()) {
            match.found = true;
            match.wildcard = true;
            match.records = &found->second;
        }
    }
    return match;
}

bool ZoneStore::is_authoritative_for(std::string_view name) const {
    std::string normalized;
    try {
        normalized = dns::normalize_name(name);
    } catch (const std::invalid_argument&) {
        return false;
    }
    if (apex_matches(normalized)) {
        return true;
    }
    return find_match(normalized).found;
}

ZoneLookupResult ZoneStore::lookup(std::string_view name, std::uint16_t qtype,
                                   std::uint16_t qclass) const {
    ZoneLookupResult result;
    std::string current;
    try {
        current = dns::normalize_name(name);
    } catch (const std::invalid_argument&) {
        result.rcode = dns::Rcode::FormErr;
        return result;
    }

    if (qclass != dns::ClassIN) {
        result.authoritative = apex_matches(current);
        result.rcode = dns::Rcode::NoError;
        return result;
    }
    if (!is_authoritative_for(current)) {
        result.rcode = dns::Rcode::NxDomain;
        return result;
    }

    result.authoritative = true;
    std::set<std::string> visited;
    unsigned depth = 0;

    while (true) {
        if (depth > kMaxZoneCnameHops || !visited.insert(current).second) {
            result.loop = true;
            result.rcode = dns::Rcode::ServFail;
            return result;
        }
        result.chain.push_back(current);

        const Match match = find_match(current);
        if (!match.found) {
            result.rcode = dns::Rcode::NxDomain;
            return result;
        }

        std::vector<dns::Record> records;
        if (match.records != nullptr) {
            records = *match.records;
        }
        if (match.wildcard) {
            for (dns::Record& record : records) {
                record.name = current;
            }
        }

        if (qtype == dns::TypeANY) {
            result.rcode = dns::Rcode::NoError;
            result.positive = !records.empty();
            for (dns::Record& record : records) {
                result.answers.push_back(std::move(record));
            }
            return result;
        }

        if (qtype == dns::TypeCNAME) {
            result.rcode = dns::Rcode::NoError;
            for (const dns::Record& record : records) {
                if (record.type == dns::TypeCNAME) {
                    result.answers.push_back(record);
                    result.positive = true;
                }
            }
            return result;
        }

        bool found_type = false;
        for (const dns::Record& record : records) {
            if (record.type == qtype) {
                result.answers.push_back(record);
                found_type = true;
            }
        }
        if (found_type) {
            result.rcode = dns::Rcode::NoError;
            result.positive = true;
            return result;
        }

        const dns::Record* cname = nullptr;
        for (const dns::Record& record : records) {
            if (record.type == dns::TypeCNAME) {
                cname = &record;
                break;
            }
        }
        if (cname == nullptr) {
            // Name exists but the requested RRset does not: NODATA.
            result.rcode = dns::Rcode::NoError;
            return result;
        }

        for (const dns::Record& record : records) {
            if (record.type == dns::TypeCNAME) {
                result.answers.push_back(record);
            }
        }

        std::string target;
        try {
            target = dns::normalize_name(cname->target);
        } catch (const std::invalid_argument&) {
            result.loop = true;
            result.rcode = dns::Rcode::ServFail;
            return result;
        }
        if (target.empty()) {
            result.loop = true;
            result.rcode = dns::Rcode::ServFail;
            return result;
        }

        if (!is_authoritative_for(target)) {
            result.external_target = target;
            result.rcode = dns::Rcode::NoError;
            return result;
        }
        if (visited.find(target) != visited.end()) {
            result.loop = true;
            result.rcode = dns::Rcode::ServFail;
            return result;
        }

        current = std::move(target);
        ++depth;
    }
}

std::size_t ZoneStore::record_count() const noexcept {
    return record_count_;
}

std::vector<std::string> ZoneStore::apices() const {
    return apices_;
}

} // namespace autopath
