#include "autopath/engine.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

namespace autopath {
namespace {

bool is_autopath_type(std::uint16_t qtype) {
    return qtype == dns::TypeA || qtype == dns::TypeAAAA ||
           qtype == dns::TypeSRV || qtype == dns::TypeCNAME;
}

bool visited_contains(const std::vector<std::string>& visited, const std::string& name) {
    return std::find(visited.begin(), visited.end(), name) != visited.end();
}

bool matches_any_nonroot_suffix(std::string_view name, const SearchConfig& config) {
    for (const std::string& domain : config.search_domains) {
        if (!domain.empty() && (name == domain || dns::has_suffix(name, domain))) {
            return true;
        }
    }
    return false;
}

bool record_shape_valid(const dns::Record& record) {
    if (!dns::valid_name(record.name)) {
        return false;
    }
    switch (record.type) {
    case dns::TypeCNAME:
    case dns::TypeNS:
    case dns::TypePTR:
        return !record.target.empty() && dns::valid_name(record.target);
    case dns::TypeSRV:
        return record.srv_data.target.empty() || dns::valid_name(record.srv_data.target);
    default:
        return true;
    }
}

} // namespace

struct AutopathEngine::Resolved {
    dns::Rcode rcode = dns::Rcode::NxDomain;
    std::vector<dns::Record> answers;
    bool positive = false;
    bool authoritative = false;
    bool loop = false;
};

AutopathEngine::AutopathEngine(const SearchPathRegistry& registry,
                               const ZoneStore& zones,
                               UpstreamResolver upstream,
                               EngineOptions options)
    : registry_(registry),
      zones_(zones),
      upstream_(std::move(upstream)),
      options_(options) {}

void AutopathEngine::set_upstream(UpstreamResolver upstream) {
    upstream_ = std::move(upstream);
}

bool AutopathEngine::validate_answers(std::string_view start,
                                      const std::vector<dns::Record>& answers,
                                      unsigned max_hops) {
    std::string canonical_start;
    try {
        canonical_start = dns::normalize_name(start);
    } catch (const std::invalid_argument&) {
        return false;
    }
    if (canonical_start.empty()) {
        return false;
    }

    std::map<std::string, std::string> cnames;
    for (const dns::Record& record : answers) {
        if (!record_shape_valid(record)) {
            return false;
        }
        if (record.type != dns::TypeCNAME) {
            continue;
        }
        const std::string owner = dns::normalize_name(record.name);
        const std::string target = dns::normalize_name(record.target);
        const auto existing = cnames.find(owner);
        if (existing != cnames.end() && existing->second != target) {
            return false;
        }
        cnames[owner] = target;
    }

    std::set<std::string> seen;
    seen.insert(canonical_start);
    std::string current = canonical_start;
    for (unsigned hop = 0; hop <= max_hops; ++hop) {
        const auto it = cnames.find(current);
        if (it == cnames.end()) {
            return true;
        }
        const std::string& target = it->second;
        if (!seen.insert(target).second) {
            return false;
        }
        current = target;
    }
    return false;
}

HandleResult AutopathEngine::finish_error(const dns::Query& query, dns::Rcode rcode,
                                          std::vector<dns::Record> answers,
                                          bool authoritative,
                                          HandleResult result) const {
    result.status = HandleStatus::Responded;
    result.dropped = false;
    result.rcode = rcode;
    try {
        result.response = dns::encode_response(query, rcode, answers, authoritative, true);
    } catch (...) {
        result.rcode = dns::Rcode::ServFail;
        result.response.clear();
        try {
            result.response = dns::encode_response(query, dns::Rcode::ServFail,
                                                   {}, false, true);
        } catch (...) {
            result.status = HandleStatus::Malformed;
            result.dropped = true;
        }
    }
    return result;
}

HandleResult AutopathEngine::finish(const dns::Query& query, const Resolved& resolved,
                                    HandleResult result) const {
    if (resolved.loop) {
        result.synthesized_cname = false;
        result.resolved_name.clear();
        return finish_error(query, dns::Rcode::ServFail, {}, false, std::move(result));
    }
    if (!validate_answers(query.question.canonical, resolved.answers,
                          options_.max_cname_hops)) {
        result.synthesized_cname = false;
        result.resolved_name.clear();
        return finish_error(query, dns::Rcode::ServFail, {}, false, std::move(result));
    }
    return finish_error(query, resolved.rcode, resolved.answers,
                        resolved.authoritative, std::move(result));
}

AutopathEngine::Resolved AutopathEngine::resolve_name(
    std::string_view name, std::uint16_t qtype, std::uint16_t qclass, unsigned depth,
    std::vector<std::string>& visited, HandleResult& result) const {
    Resolved out;
    std::string canonical;
    try {
        canonical = dns::normalize_name(name);
    } catch (const std::invalid_argument&) {
        out.rcode = dns::Rcode::FormErr;
        return out;
    }
    if (canonical.empty()) {
        out.rcode = dns::Rcode::FormErr;
        return out;
    }

    ++result.backend_queries;
    result.attempted_names.push_back(canonical);

    if (depth > options_.max_cname_hops) {
        out.loop = true;
        out.rcode = dns::Rcode::ServFail;
        return out;
    }
    if (visited_contains(visited, canonical)) {
        out.loop = true;
        out.rcode = dns::Rcode::ServFail;
        return out;
    }
    visited.push_back(canonical);

    if (qclass == dns::ClassIN && zones_.is_authoritative_for(canonical)) {
        ZoneLookupResult zone = zones_.lookup(canonical, qtype, qclass);
        out.answers = std::move(zone.answers);
        out.rcode = zone.rcode;
        out.positive = zone.positive;
        out.authoritative = zone.authoritative;
        out.loop = zone.loop;
        if (out.loop) {
            return out;
        }

        for (std::size_t i = 0; i < zone.chain.size(); ++i) {
            const std::string& chain_name = zone.chain[i];
            if (i == 0 && chain_name == canonical) {
                continue;
            }
            if (visited_contains(visited, chain_name)) {
                out.loop = true;
                out.rcode = dns::Rcode::ServFail;
                return out;
            }
            visited.push_back(chain_name);
        }

        if (zone.external_target) {
            const std::string& target = *zone.external_target;
            if (visited_contains(visited, target)) {
                out.loop = true;
                out.rcode = dns::Rcode::ServFail;
                return out;
            }
            Resolved tail = resolve_name(target, qtype, qclass, depth + 1, visited, result);
            out.answers.insert(out.answers.end(), tail.answers.begin(), tail.answers.end());
            out.rcode = tail.rcode;
            out.positive = tail.positive;
            out.authoritative = out.authoritative && tail.authoritative;
            out.loop = tail.loop;
        }
        return out;
    }

    if (!upstream_) {
        out.rcode = dns::Rcode::NxDomain;
        return out;
    }

    UpstreamAnswer upstream;
    try {
        upstream = upstream_(canonical, qtype, qclass);
    } catch (...) {
        out.rcode = dns::Rcode::ServFail;
        return out;
    }

    for (const dns::Record& record : upstream.answers) {
        if (!record_shape_valid(record)) {
            out.rcode = dns::Rcode::ServFail;
            return out;
        }
    }

    std::map<std::string, std::string> cnames;
    for (const dns::Record& record : upstream.answers) {
        if (record.type != dns::TypeCNAME) {
            continue;
        }
        const std::string owner = dns::normalize_name(record.name);
        const std::string target = dns::normalize_name(record.target);
        const auto existing = cnames.find(owner);
        if (existing != cnames.end() && existing->second != target) {
            out.rcode = dns::Rcode::ServFail;
            return out;
        }
        cnames[owner] = target;
    }

    std::set<std::string> chain_seen(visited.begin(), visited.end());
    std::string current = canonical;
    bool has_cname = false;
    bool positive = false;
    for (unsigned hop = 0; hop <= options_.max_cname_hops; ++hop) {
        if (qtype == dns::TypeANY) {
            positive = !upstream.answers.empty();
            if (positive) {
                break;
            }
        } else {
            for (const dns::Record& record : upstream.answers) {
                if (record.type != qtype) {
                    continue;
                }
                if (dns::normalize_name(record.name) == current) {
                    positive = true;
                    break;
                }
            }
            if (positive) {
                break;
            }
        }

        const auto link = cnames.find(current);
        if (link == cnames.end()) {
            break;
        }
        has_cname = true;
        current = link->second;
        if (!chain_seen.insert(current).second) {
            out.loop = true;
            out.rcode = dns::Rcode::ServFail;
            return out;
        }
    }

    out.answers = std::move(upstream.answers);
    out.rcode = upstream.rcode;
    out.positive = positive;
    out.authoritative = false;
    if (upstream.rcode == dns::Rcode::NoError && !positive && has_cname &&
        current != canonical) {
        // A partial upstream CNAME chain: continue at the terminal alias so
        // the returned chain carries the terminal RRset whenever it exists.
        if (visited_contains(visited, current)) {
            out.loop = true;
            out.rcode = dns::Rcode::ServFail;
            return out;
        }
        const Resolved tail =
            resolve_name(current, qtype, qclass, depth + 1, visited, result);
        out.answers.insert(out.answers.end(), tail.answers.begin(), tail.answers.end());
        out.rcode = tail.rcode;
        out.positive = tail.positive;
        out.loop = tail.loop;
    }
    return out;
}

std::optional<AutopathEngine::SearchContext> AutopathEngine::suffix_context(
    std::string_view qname, const SearchConfig& config) const {
    // A client can reach autopath on any search step, not only the first one.
    // Try the earliest matching suffix first; this is the step represented by
    // the query and leaves the largest remaining chain to short-circuit.
    for (const std::string& suffix : config.search_domains) {
        if (suffix.empty() || !dns::has_suffix(qname, suffix)) {
            continue;
        }
        std::string base(qname.substr(0, qname.size() - suffix.size() - 1));
        try {
            base = dns::normalize_name(base);
        } catch (const std::invalid_argument&) {
            continue;
        }
        if (base.empty()) {
            continue;
        }

        SearchContext context;
        context.base = base;
        context.sequence = build_search_candidates(base, config);
        const auto it = std::find(context.sequence.begin(), context.sequence.end(),
                                  std::string(qname));
        if (it == context.sequence.end()) {
            continue;
        }
        context.position =
            static_cast<std::size_t>(std::distance(context.sequence.begin(), it));
        return context;
    }
    return std::nullopt;
}

HandleResult AutopathEngine::handle_impl(const std::vector<std::uint8_t>& packet,
                                         const SearchConfig* config) const {
    HandleResult result;
    const dns::QueryParseResult parsed = dns::parse_query(packet);
    if (!parsed.ok) {
        result.status = HandleStatus::Malformed;
        result.parse_error = parsed.error;
        result.rcode = dns::Rcode::FormErr;
        result.dropped = true;
        return result;
    }
    const dns::Query& query = parsed.query;
    const std::string qname = query.question.canonical;

    if (config == nullptr || !options_.enabled ||
        query.question.qclass != dns::ClassIN ||
        !is_autopath_type(query.question.qtype)) {
        std::vector<std::string> visited;
        const Resolved resolved =
            resolve_name(qname, query.question.qtype, query.question.qclass, 0,
                         visited, result);
        return finish(query, resolved, std::move(result));
    }

    const SearchConfig& cfg = *config;
    const bool internal = zones_.is_authoritative_for(qname);

    const auto context = suffix_context(qname, cfg);
    if (context) {
        result.autopath_applied = true;
        result.base_name = context->base;

        std::vector<std::string> visited;
        const Resolved first =
            resolve_name(qname, query.question.qtype, query.question.qclass, 0,
                         visited, result);
        ++result.candidates_tried;
        if (first.loop || first.rcode == dns::Rcode::ServFail) {
            return finish_error(query, dns::Rcode::ServFail, {}, false,
                                std::move(result));
        }
        if (first.rcode != dns::Rcode::NxDomain) {
            return finish(query, first, std::move(result));
        }

        for (std::size_t i = context->position + 1; i < context->sequence.size(); ++i) {
            const std::string& candidate = context->sequence[i];
            if (candidate == qname) {
                continue;
            }
            std::vector<std::string> candidate_visited;
            const Resolved resolved =
                resolve_name(candidate, query.question.qtype, query.question.qclass, 0,
                             candidate_visited, result);
            ++result.candidates_tried;
            if (resolved.loop || resolved.rcode == dns::Rcode::ServFail) {
                return finish_error(query, dns::Rcode::ServFail, {}, false,
                                    std::move(result));
            }
            if (resolved.rcode == dns::Rcode::NxDomain) {
                continue;
            }
            if (resolved.rcode != dns::Rcode::NoError) {
                return finish_error(query, resolved.rcode, {}, false,
                                    std::move(result));
            }

            dns::Record cname;
            cname.name = query.question.name;
            cname.type = dns::TypeCNAME;
            cname.rclass = dns::ClassIN;
            cname.ttl = options_.synthesized_cname_ttl;
            cname.target = candidate;

            Resolved synthesized;
            synthesized.rcode = dns::Rcode::NoError;
            synthesized.positive = resolved.positive;
            synthesized.authoritative = resolved.authoritative;
            synthesized.answers.push_back(std::move(cname));
            synthesized.answers.insert(synthesized.answers.end(),
                                       resolved.answers.begin(),
                                       resolved.answers.end());
            result.synthesized_cname = true;
            result.resolved_name = candidate;
            return finish(query, synthesized, std::move(result));
        }

        return finish_error(query, dns::Rcode::NxDomain, {}, internal,
                            std::move(result));
    }

    // A name that contains a later search suffix was expanded by the client at
    // a step where the server has no reliable way to recover the original base
    // name.  Serve it directly instead of guessing and rewriting incorrectly.
    if (matches_any_nonroot_suffix(qname, cfg)) {
        std::vector<std::string> visited;
        const Resolved resolved =
            resolve_name(qname, query.question.qtype, query.question.qclass, 0,
                         visited, result);
        return finish(query, resolved, std::move(result));
    }

    if (internal) {
        std::vector<std::string> visited;
        const Resolved resolved =
            resolve_name(qname, query.question.qtype, query.question.qclass, 0,
                         visited, result);
        return finish(query, resolved, std::move(result));
    }

    if (dns::dot_count(qname) < cfg.ndots) {
        result.autopath_applied = true;
        result.base_name = qname;
        const std::vector<std::string> sequence = build_search_candidates(qname, cfg);
        for (const std::string& candidate : sequence) {
            std::vector<std::string> candidate_visited;
            const Resolved resolved =
                resolve_name(candidate, query.question.qtype, query.question.qclass, 0,
                             candidate_visited, result);
            ++result.candidates_tried;
            if (resolved.loop || resolved.rcode == dns::Rcode::ServFail) {
                return finish_error(query, dns::Rcode::ServFail, {}, false,
                                    std::move(result));
            }
            if (resolved.rcode == dns::Rcode::NxDomain) {
                continue;
            }
            if (resolved.rcode != dns::Rcode::NoError) {
                return finish_error(query, resolved.rcode, {}, false,
                                    std::move(result));
            }
            if (candidate == qname) {
                return finish(query, resolved, std::move(result));
            }

            dns::Record cname;
            cname.name = query.question.name;
            cname.type = dns::TypeCNAME;
            cname.rclass = dns::ClassIN;
            cname.ttl = options_.synthesized_cname_ttl;
            cname.target = candidate;

            Resolved synthesized;
            synthesized.rcode = dns::Rcode::NoError;
            synthesized.positive = resolved.positive;
            synthesized.authoritative = resolved.authoritative;
            synthesized.answers.push_back(std::move(cname));
            synthesized.answers.insert(synthesized.answers.end(),
                                       resolved.answers.begin(),
                                       resolved.answers.end());
            result.synthesized_cname = true;
            result.resolved_name = candidate;
            return finish(query, synthesized, std::move(result));
        }
        return finish_error(query, dns::Rcode::NxDomain, {}, false,
                            std::move(result));
    }

    std::vector<std::string> visited;
    const Resolved first =
        resolve_name(qname, query.question.qtype, query.question.qclass, 0,
                     visited, result);
    ++result.candidates_tried;
    if (first.loop || first.rcode == dns::Rcode::ServFail) {
        return finish_error(query, dns::Rcode::ServFail, {}, false,
                            std::move(result));
    }
    if (first.rcode != dns::Rcode::NxDomain) {
        return finish(query, first, std::move(result));
    }

    result.autopath_applied = true;
    result.base_name = qname;
    const std::vector<std::string> sequence = build_search_candidates(qname, cfg);
    for (const std::string& candidate : sequence) {
        if (candidate == qname) {
            continue;
        }
        std::vector<std::string> candidate_visited;
        const Resolved resolved =
            resolve_name(candidate, query.question.qtype, query.question.qclass, 0,
                         candidate_visited, result);
        ++result.candidates_tried;
        if (resolved.loop || resolved.rcode == dns::Rcode::ServFail) {
            return finish_error(query, dns::Rcode::ServFail, {}, false,
                                std::move(result));
        }
        if (resolved.rcode == dns::Rcode::NxDomain) {
            continue;
        }
        if (resolved.rcode != dns::Rcode::NoError) {
            return finish_error(query, resolved.rcode, {}, false,
                                std::move(result));
        }

        dns::Record cname;
        cname.name = query.question.name;
        cname.type = dns::TypeCNAME;
        cname.rclass = dns::ClassIN;
        cname.ttl = options_.synthesized_cname_ttl;
        cname.target = candidate;

        Resolved synthesized;
        synthesized.rcode = dns::Rcode::NoError;
        synthesized.positive = resolved.positive;
        synthesized.authoritative = resolved.authoritative;
        synthesized.answers.push_back(std::move(cname));
        synthesized.answers.insert(synthesized.answers.end(),
                                   resolved.answers.begin(),
                                   resolved.answers.end());
        result.synthesized_cname = true;
        result.resolved_name = candidate;
        return finish(query, synthesized, std::move(result));
    }

    return finish_error(query, dns::Rcode::NxDomain, {}, false,
                        std::move(result));
}

HandleResult AutopathEngine::handle(const std::vector<std::uint8_t>& packet,
                                    std::string_view source_ip) const {
    const auto ip = IpAddress::parse(source_ip);
    if (!ip) {
        return handle_impl(packet, nullptr);
    }
    return handle(packet, *ip);
}

HandleResult AutopathEngine::handle(const std::vector<std::uint8_t>& packet,
                                    const IpAddress& source_ip) const {
    const auto config = registry_.find(source_ip);
    return handle_impl(packet, config ? &*config : nullptr);
}

} // namespace autopath
