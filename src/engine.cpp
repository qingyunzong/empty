#include "mldv2/mldv2.hpp"

#include <algorithm>
#include <utility>

namespace mldv2 {

namespace {

using AddressSet = std::set<Ipv6Address>;

AddressSet to_address_set(const std::vector<Ipv6Address>& addresses) {
    return AddressSet(addresses.begin(), addresses.end());
}

std::vector<Ipv6Address> to_address_vector(const AddressSet& addresses) {
    return std::vector<Ipv6Address>(addresses.begin(), addresses.end());
}

AddressSet set_intersection(const AddressSet& left, const AddressSet& right) {
    AddressSet result;
    for (const Ipv6Address& address : left) {
        if (right.count(address) != 0) {
            result.insert(address);
        }
    }
    return result;
}

AddressSet set_difference(const AddressSet& left, const AddressSet& right) {
    AddressSet result;
    for (const Ipv6Address& address : left) {
        if (right.count(address) == 0) {
            result.insert(address);
        }
    }
    return result;
}

} // namespace

Mldv2Interface::Mldv2Interface(MldConfig config) : config_(std::move(config)) {}

void Mldv2Interface::reset() {
    groups_.clear();
    retries_.clear();
    next_query_id_ = 1;
    negotiated_rv_ = 0;
    negotiated_qi_ = 125;
}

ReportResult Mldv2Interface::handle_report(const ReportMessage& report,
                                           uint64_t now_ms) {
    ReportResult result;
    for (const ReportRecord& record : report.records) {
        if (!record.group.is_multicast()) {
            result.accepted = false;
            result.problem = ReceptionProblem::InvalidGroupAddress;
            result.error = "report multicast address is not an IPv6 multicast address";
            return result;
        }
        for (const Ipv6Address& source : record.sources) {
            if (!source.is_valid_unicast_source()) {
                result.accepted = false;
                result.problem = ReceptionProblem::InvalidSourceAddressInRecord;
                result.error = "report source address is not a valid unicast address";
                return result;
            }
        }
        const uint8_t type_value = static_cast<uint8_t>(record.type);
        if (type_value < 1 || type_value > 6) {
            result.accepted = false;
            result.problem = ReceptionProblem::UnsupportedRecordType;
            result.error = "unsupported MLDv2 report record type";
            return result;
        }
    }

    result.accepted = true;
    std::vector<GroupEvent> expiration_events = expire_timers(now_ms);
    result.events.insert(result.events.end(),
                         expiration_events.begin(),
                         expiration_events.end());

    for (const ReportRecord& record : report.records) {
        process_record(record, now_ms, result);
    }
    return result;
}

ReportResult Mldv2Interface::handle_report(const ReportMessage& report,
                                           uint64_t now_ms,
                                           const PacketContext& context) {
    const ReceptionProblem problem = context.validate();
    if (problem != ReceptionProblem::None) {
        ReportResult rejected;
        rejected.accepted = false;
        rejected.problem = problem;
        rejected.error = "MLD packet reception context failed RFC 3810 validation";
        return rejected;
    }
    return handle_report(report, now_ms);
}

QueryReceptionResult Mldv2Interface::handle_query(const QueryMessage& query,
                                                 uint64_t now_ms) {
    return process_query(query, now_ms);
}

QueryReceptionResult Mldv2Interface::handle_query(const QueryMessage& query,
                                                 uint64_t now_ms,
                                                 const PacketContext& context) {
    const ReceptionProblem problem = context.validate();
    if (problem != ReceptionProblem::None) {
        QueryReceptionResult rejected;
        rejected.accepted = false;
        rejected.problem = problem;
        return rejected;
    }
    return process_query(query, now_ms);
}

TickResult Mldv2Interface::advance(uint64_t now_ms) {
    TickResult result;
    result.events = expire_timers(now_ms);

    for (auto iterator = retries_.begin(); iterator != retries_.end();) {
        if (iterator->due_at_ms <= now_ms) {
            OutgoingQuery outgoing;
            outgoing.id = next_query_id_++;
            outgoing.query = iterator->query;
            outgoing.attempt = iterator->attempt;
            outgoing.total_attempts = iterator->total_attempts;
            outgoing.due_at_ms = iterator->due_at_ms;
            result.queries.push_back(std::move(outgoing));
            iterator = retries_.erase(iterator);
        } else {
            ++iterator;
        }
    }
    return result;
}

std::optional<GroupSnapshot> Mldv2Interface::snapshot(
    const Ipv6Address& group, uint64_t now_ms) const {
    auto group_iterator = groups_.find(group);
    if (group_iterator == groups_.end()) {
        return std::nullopt;
    }

    const GroupState& state = group_iterator->second;
    GroupSnapshot snapshot;
    snapshot.group = group;
    snapshot.mode = state.mode;
    snapshot.filter_deadline_ms = state.filter_deadline_ms;
    snapshot.filter_remaining_ms =
        state.filter_deadline_ms > now_ms ? state.filter_deadline_ms - now_ms : 0;

    for (const auto& [address, source] : state.sources) {
        SourceSnapshot source_snapshot;
        source_snapshot.source = address;
        source_snapshot.deadline_ms = source.deadline_ms;
        source_snapshot.timer_running = source.deadline_ms > now_ms;
        source_snapshot.remaining_ms =
            source_snapshot.timer_running ? source.deadline_ms - now_ms : 0;

        snapshot.source_timers.push_back(source_snapshot);

        if (state.mode == FilterMode::Include) {
            snapshot.include_sources.push_back(address);
        } else if (source_snapshot.timer_running) {
            snapshot.requested_sources.push_back(source_snapshot);
        } else {
            snapshot.excluded_sources.push_back(source_snapshot);
        }
    }
    return snapshot;
}

std::vector<GroupSnapshot> Mldv2Interface::snapshots(uint64_t now_ms) const {
    std::vector<GroupSnapshot> result;
    result.reserve(groups_.size());
    for (const auto& [address, state] : groups_) {
        result.push_back(*snapshot(address, now_ms));
    }
    return result;
}

bool Mldv2Interface::forwards(const Ipv6Address& group,
                              const Ipv6Address& source,
                              uint64_t now_ms) const {
    auto group_iterator = groups_.find(group);
    if (group_iterator == groups_.end()) {
        return false;
    }

    const GroupState& state = group_iterator->second;
    auto source_iterator = state.sources.find(source);
    if (state.mode == FilterMode::Include) {
        return source_iterator != state.sources.end() &&
               source_iterator->second.deadline_ms > now_ms;
    }

    if (source_iterator == state.sources.end()) {
        return true;
    }
    return source_iterator->second.deadline_ms > now_ms;
}

size_t Mldv2Interface::pending_retry_count() const noexcept {
    return retries_.size();
}

std::vector<OutgoingQuery> Mldv2Interface::pending_retries() const {
    std::vector<OutgoingQuery> result;
    result.reserve(retries_.size());
    for (const PendingRetry& retry : retries_) {
        OutgoingQuery outgoing;
        outgoing.query = retry.query;
        outgoing.attempt = retry.attempt;
        outgoing.total_attempts = retry.total_attempts;
        outgoing.due_at_ms = retry.due_at_ms;
        result.push_back(std::move(outgoing));
    }
    return result;
}

OutgoingQuery Mldv2Interface::make_outgoing_query(const QueryMessage& query,
                                                bool suppress,
                                                uint32_t attempt,
                                                uint32_t total_attempts,
                                                uint64_t due_at_ms) {
    OutgoingQuery outgoing;
    outgoing.id = next_query_id_++;
    outgoing.query = query;
    outgoing.query.suppress_router_processing = suppress;
    outgoing.attempt = attempt;
    outgoing.total_attempts = total_attempts;
    outgoing.due_at_ms = due_at_ms;
    return outgoing;
}

void Mldv2Interface::schedule_query(ReportResult& result,
                                   uint64_t now_ms,
                                   const Ipv6Address& group,
                                   const std::vector<Ipv6Address>& sources) {
    const uint32_t total_attempts = config_.effective_last_listener_query_count();

    QueryMessage query;
    query.maximum_response_code =
        encode_max_response_delay_ms(config_.last_listener_query_interval_ms);
    query.suppress_router_processing = false;
    query.robustness_variable = static_cast<uint8_t>(
        std::min<uint32_t>(7U, config_.effective_robustness_variable()));
    query.query_interval_code =
        encode_query_interval_seconds(config_.query_interval_seconds);
    query.group = group;
    query.sources = sources;
    query.max_response_delay_ms = decode_max_response_code(query.maximum_response_code);
    query.query_interval_seconds = decode_query_interval_code(query.query_interval_code);

    result.queries.push_back(
        make_outgoing_query(query, false, 1, total_attempts, now_ms));

    for (uint32_t attempt = 2; attempt <= total_attempts; ++attempt) {
        PendingRetry retry;
        retry.query = query;
        retry.query.suppress_router_processing = true;
        retry.attempt = attempt;
        retry.total_attempts = total_attempts;
        retry.due_at_ms =
            now_ms + static_cast<uint64_t>(attempt - 1U) *
                         config_.last_listener_query_interval_ms;
        retries_.push_back(std::move(retry));
    }
}

void Mldv2Interface::set_source_mali(GroupState& group,
                                   const Ipv6Address& source,
                                   uint64_t now_ms) {
    group.sources[source] =
        SourceState{source, now_ms + config_.mali_duration_ms()};
}

void Mldv2Interface::set_source_zero(GroupState& group,
                                      const Ipv6Address& source) {
    group.sources[source] = SourceState{source, 0};
}

void Mldv2Interface::lower_source_timer(GroupState& group,
                                        const Ipv6Address& source,
                                        uint64_t now_ms) {
    if (!config_.shorten_queried_timers) {
        return;
    }
    auto iterator = group.sources.find(source);
    if (iterator == group.sources.end() || iterator->second.deadline_ms == 0) {
        return;
    }
    const uint64_t probe_deadline = now_ms + config_.last_listener_query_time_ms();
    if (iterator->second.deadline_ms > probe_deadline) {
        iterator->second.deadline_ms = probe_deadline;
    }
}

void Mldv2Interface::lower_filter_timer(GroupState& group, uint64_t now_ms) {
    if (!config_.shorten_queried_timers || group.filter_deadline_ms == 0) {
        return;
    }
    const uint64_t probe_deadline = now_ms + config_.last_listener_query_time_ms();
    if (group.filter_deadline_ms > probe_deadline) {
        group.filter_deadline_ms = probe_deadline;
    }
}

GroupEvent Mldv2Interface::make_event(uint64_t now_ms,
                                    const GroupState& group,
                                    GroupEventKind kind,
                                    FilterMode previous_mode,
                                    const std::vector<Ipv6Address>& sources) {
    GroupEvent event;
    event.at_ms = now_ms;
    event.group = group.group;
    event.kind = kind;
    event.previous_mode = previous_mode;
    event.current_mode = group.mode;
    event.sources = sources;
    return event;
}

std::vector<GroupEvent> Mldv2Interface::expire_timers(uint64_t now_ms) {
    std::vector<GroupEvent> events;

    for (auto group_iterator = groups_.begin(); group_iterator != groups_.end();) {
        GroupState& group = group_iterator->second;

        if (group.mode == FilterMode::Include) {
            std::vector<Ipv6Address> expired;
            for (auto source_iterator = group.sources.begin();
                 source_iterator != group.sources.end();) {
                if (source_iterator->second.deadline_ms != 0 &&
                    source_iterator->second.deadline_ms <= now_ms) {
                    expired.push_back(source_iterator->first);
                    source_iterator = group.sources.erase(source_iterator);
                } else {
                    ++source_iterator;
                }
            }

            if (!expired.empty()) {
                events.push_back(make_event(now_ms, group,
                                            GroupEventKind::SourceTimerExpired,
                                            FilterMode::Include, expired));
            }
            if (group.sources.empty()) {
                events.push_back(make_event(now_ms, group,
                                            GroupEventKind::GroupDeleted,
                                            FilterMode::Include, expired));
                group_iterator = groups_.erase(group_iterator);
                continue;
            }
            ++group_iterator;
            continue;
        }

        std::vector<Ipv6Address> became_excluded;
        for (auto& [address, source] : group.sources) {
            if (source.deadline_ms != 0 && source.deadline_ms <= now_ms) {
                source.deadline_ms = 0;
                became_excluded.push_back(address);
            }
        }
        if (!became_excluded.empty()) {
            events.push_back(make_event(now_ms, group,
                                        GroupEventKind::SourceBecameExcluded,
                                        FilterMode::Exclude, became_excluded));
        }

        if (group.filter_deadline_ms != 0 &&
            group.filter_deadline_ms <= now_ms) {
            std::vector<Ipv6Address> requested;
            for (const auto& [address, source] : group.sources) {
                if (source.deadline_ms > now_ms) {
                    requested.push_back(address);
                }
            }

            if (!requested.empty()) {
                GroupState downgraded;
                downgraded.group = group.group;
                downgraded.mode = FilterMode::Include;
                downgraded.filter_deadline_ms = 0;
                for (const Ipv6Address& address : requested) {
                    downgraded.sources[address] = group.sources.at(address);
                }
                const FilterMode previous_mode = group.mode;
                group = std::move(downgraded);
                events.push_back(make_event(now_ms, group,
                                            GroupEventKind::ExcludeDowngradedToInclude,
                                            previous_mode, requested));
            } else {
                events.push_back(make_event(now_ms, group,
                                            GroupEventKind::GroupDeleted,
                                            FilterMode::Exclude, became_excluded));
                group_iterator = groups_.erase(group_iterator);
                continue;
            }
        }
        ++group_iterator;
    }
    return events;
}

QueryReceptionResult Mldv2Interface::process_query(const QueryMessage& query,
                                                 uint64_t now_ms) {
    QueryReceptionResult result;
    result.accepted = true;
    result.robustness_variable = query.robustness_variable;
    const uint32_t decoded_query_interval =
        decode_query_interval_code(query.query_interval_code);
    result.query_interval_seconds = decoded_query_interval;

    if (query.robustness_variable != 0) {
        negotiated_rv_ = query.robustness_variable;
        result.robustness_variable_updated = true;
    }
    if (query.query_interval_code != 0) {
        negotiated_qi_ = decoded_query_interval;
        result.query_interval_updated = true;
    }

    if (query.suppress_router_processing) {
        result.timer_suppressed_by_s_flag = true;
        return result;
    }

    if (!query.group.is_multicast()) {
        return result;
    }

    auto group_iterator = groups_.find(query.group);
    if (group_iterator == groups_.end()) {
        return result;
    }

    GroupState& group = group_iterator->second;
    if (query.sources.empty()) {
        lower_filter_timer(group, now_ms);
        result.timers_lowered = 1;
        return result;
    }

    for (const Ipv6Address& source : query.sources) {
        if (group.sources.count(source) != 0) {
            lower_source_timer(group, source, now_ms);
            ++result.timers_lowered;
        }
    }
    return result;
}

void Mldv2Interface::process_record(const ReportRecord& record,
                                   uint64_t now_ms,
                                   ReportResult& result) {
    const AddressSet B = to_address_set(record.sources);
    GroupState& group = groups_[record.group];
    const FilterMode previous_mode = group.mode;

    AddressSet A;
    AddressSet X;
    AddressSet Y;
    if (previous_mode == FilterMode::Include) {
        for (const auto& [address, source] : group.sources) {
            A.insert(address);
        }
    } else {
        for (const auto& [address, source] : group.sources) {
            if (source.deadline_ms > now_ms) {
                X.insert(address);
            } else {
                Y.insert(address);
            }
        }
    }

    std::vector<Ipv6Address> query_sources;

    switch (record.type) {
        case ReportRecordType::IsInclude:
        case ReportRecordType::AllowNewSources: {
            if (previous_mode == FilterMode::Include) {
                group.mode = FilterMode::Include;
                group.filter_deadline_ms = 0;
            } else {
                group.mode = FilterMode::Exclude;
            }
            for (const Ipv6Address& source : B) {
                set_source_mali(group, source, now_ms);
            }
            break;
        }

        case ReportRecordType::IsExclude: {
            if (previous_mode == FilterMode::Include) {
                const AddressSet requested = set_intersection(A, B);
                const AddressSet excluded = set_difference(B, A);
                std::map<Ipv6Address, SourceState> next_sources;
                for (const Ipv6Address& source : requested) {
                    next_sources[source] = group.sources.at(source);
                }
                for (const Ipv6Address& source : excluded) {
                    next_sources[source] = SourceState{source, 0};
                }
                group.sources.swap(next_sources);
                group.mode = FilterMode::Exclude;
                group.filter_deadline_ms = now_ms + config_.mali_duration_ms();
            } else {
                const AddressSet requested = set_difference(B, Y);
                const AddressSet excluded = set_intersection(Y, B);
                std::map<Ipv6Address, SourceState> next_sources;
                for (const Ipv6Address& source : requested) {
                    auto old_source = group.sources.find(source);
                    if (old_source != group.sources.end() &&
                        old_source->second.deadline_ms > now_ms) {
                        next_sources[source] = old_source->second;
                    } else {
                        next_sources[source] =
                            SourceState{source, now_ms + config_.mali_duration_ms()};
                    }
                }
                for (const Ipv6Address& source : excluded) {
                    next_sources[source] = SourceState{source, 0};
                }
                group.sources.swap(next_sources);
                group.mode = FilterMode::Exclude;
                group.filter_deadline_ms = now_ms + config_.mali_duration_ms();
            }
            break;
        }

        case ReportRecordType::ChangeToInclude: {
            if (previous_mode == FilterMode::Include) {
                group.mode = FilterMode::Include;
                group.filter_deadline_ms = 0;
                for (const Ipv6Address& source : B) {
                    set_source_mali(group, source, now_ms);
                }
                query_sources = to_address_vector(set_difference(A, B));
                if (!query_sources.empty()) {
                    schedule_query(result, now_ms, record.group, query_sources);
                    for (const Ipv6Address& source : query_sources) {
                        lower_source_timer(group, source, now_ms);
                    }
                }
            } else {
                group.mode = FilterMode::Exclude;
                for (const Ipv6Address& source : B) {
                    set_source_mali(group, source, now_ms);
                }
                query_sources = to_address_vector(set_difference(X, B));
                if (!query_sources.empty()) {
                    schedule_query(result, now_ms, record.group, query_sources);
                    for (const Ipv6Address& source : query_sources) {
                        lower_source_timer(group, source, now_ms);
                    }
                }
                schedule_query(result, now_ms, record.group, {});
                lower_filter_timer(group, now_ms);
            }
            break;
        }

        case ReportRecordType::ChangeToExclude: {
            if (previous_mode == FilterMode::Include) {
                const AddressSet requested = set_intersection(A, B);
                const AddressSet excluded = set_difference(B, A);
                std::map<Ipv6Address, SourceState> next_sources;
                for (const Ipv6Address& source : requested) {
                    next_sources[source] = group.sources.at(source);
                }
                for (const Ipv6Address& source : excluded) {
                    next_sources[source] = SourceState{source, 0};
                }
                group.sources.swap(next_sources);
                group.mode = FilterMode::Exclude;
                group.filter_deadline_ms = now_ms + config_.mali_duration_ms();
                query_sources = to_address_vector(requested);
            } else {
                const uint64_t inherited_filter_deadline = group.filter_deadline_ms;
                const AddressSet requested = set_difference(B, Y);
                const AddressSet excluded = set_intersection(Y, B);
                std::map<Ipv6Address, SourceState> next_sources;
                for (const Ipv6Address& source : requested) {
                    auto old_source = group.sources.find(source);
                    if (old_source != group.sources.end() &&
                        old_source->second.deadline_ms > now_ms) {
                        next_sources[source] = old_source->second;
                    } else {
                        uint64_t inherited = inherited_filter_deadline;
                        if (inherited == 0 || inherited <= now_ms) {
                            inherited = now_ms + config_.mali_duration_ms();
                        }
                        next_sources[source] = SourceState{source, inherited};
                    }
                }
                for (const Ipv6Address& source : excluded) {
                    next_sources[source] = SourceState{source, 0};
                }
                group.sources.swap(next_sources);
                group.mode = FilterMode::Exclude;
                group.filter_deadline_ms = now_ms + config_.mali_duration_ms();
                query_sources = to_address_vector(requested);
            }

            if (!query_sources.empty()) {
                schedule_query(result, now_ms, record.group, query_sources);
                for (const Ipv6Address& source : query_sources) {
                    lower_source_timer(group, source, now_ms);
                }
            }
            break;
        }

        case ReportRecordType::BlockOldSources: {
            if (previous_mode == FilterMode::Include) {
                query_sources = to_address_vector(set_intersection(A, B));
                if (!query_sources.empty()) {
                    schedule_query(result, now_ms, record.group, query_sources);
                    for (const Ipv6Address& source : query_sources) {
                        lower_source_timer(group, source, now_ms);
                    }
                }
            } else {
                const AddressSet added_requested = set_difference(B, Y);
                for (const Ipv6Address& source : added_requested) {
                    if (group.sources.find(source) == group.sources.end()) {
                        uint64_t inherited = group.filter_deadline_ms;
                        if (inherited == 0 || inherited <= now_ms) {
                            inherited = now_ms + config_.mali_duration_ms();
                        }
                        group.sources[source] = SourceState{source, inherited};
                    }
                }
                query_sources = to_address_vector(added_requested);
                if (!query_sources.empty()) {
                    schedule_query(result, now_ms, record.group, query_sources);
                    for (const Ipv6Address& source : query_sources) {
                        lower_source_timer(group, source, now_ms);
                    }
                }
            }
            break;
        }
    }

    std::vector<Ipv6Address> resulting_sources;
    resulting_sources.reserve(group.sources.size());
    for (const auto& [address, source] : group.sources) {
        resulting_sources.push_back(address);
    }
    result.events.push_back(make_event(now_ms, group,
                                      GroupEventKind::ReportApplied,
                                      previous_mode, resulting_sources));

    if (group.mode == FilterMode::Include && group.sources.empty()) {
        groups_.erase(record.group);
    }
}

} // namespace mldv2
