#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mldv2 {

inline constexpr uint8_t MLD_QUERY_TYPE = 130;
inline constexpr uint8_t MLD_REPORT_TYPE = 143;
inline constexpr uint8_t ICMPV6_NEXT_HEADER = 58;

class Ipv6Address {
public:
    constexpr Ipv6Address() noexcept = default;

    explicit Ipv6Address(const std::array<uint8_t, 16>& bytes) noexcept
        : bytes_(bytes) {}

    static Ipv6Address from_bytes(const uint8_t* data) noexcept;
    static std::optional<Ipv6Address> from_string(std::string_view text) noexcept;

    const std::array<uint8_t, 16>& bytes() const noexcept { return bytes_; }
    std::array<uint8_t, 16>& bytes() noexcept { return bytes_; }

    std::string to_string() const;
    bool is_unspecified() const noexcept;
    bool is_link_local() const noexcept;
    bool is_multicast() const noexcept;
    bool is_link_local_multicast() const noexcept;
    bool is_valid_unicast_source() const noexcept;

    bool operator==(const Ipv6Address& other) const noexcept {
        return bytes_ == other.bytes_;
    }
    bool operator!=(const Ipv6Address& other) const noexcept {
        return !(*this == other);
    }
    bool operator<(const Ipv6Address& other) const noexcept {
        return bytes_ < other.bytes_;
    }

private:
    std::array<uint8_t, 16> bytes_{};
};

uint32_t decode_max_response_code(uint16_t code) noexcept;
uint16_t encode_max_response_delay_ms(uint32_t delay_ms) noexcept;
uint32_t decode_query_interval_code(uint8_t code) noexcept;
uint8_t encode_query_interval_seconds(uint32_t seconds) noexcept;

uint16_t compute_icmpv6_checksum(const Ipv6Address& source,
                                const Ipv6Address& destination,
                                const uint8_t* message,
                                size_t length) noexcept;
void set_icmpv6_checksum(std::vector<uint8_t>& packet,
                        const Ipv6Address& source,
                        const Ipv6Address& destination) noexcept;
bool verify_icmpv6_checksum(const uint8_t* packet,
                           size_t length,
                           const Ipv6Address& source,
                           const Ipv6Address& destination) noexcept;

inline bool verify_icmpv6_checksum(const std::vector<uint8_t>& packet,
                                   const Ipv6Address& source,
                                   const Ipv6Address& destination) noexcept {
    return verify_icmpv6_checksum(packet.data(), packet.size(), source, destination);
}

struct QueryMessage {
    uint16_t maximum_response_code = 0;
    bool suppress_router_processing = false;
    uint8_t robustness_variable = 0;
    uint8_t query_interval_code = 0;
    Ipv6Address group;
    std::vector<Ipv6Address> sources;

    uint32_t max_response_delay_ms = 0;
    uint32_t query_interval_seconds = 0;
};

enum class ReportRecordType : uint8_t {
    IsInclude = 1,
    IsExclude = 2,
    ChangeToInclude = 3,
    ChangeToExclude = 4,
    AllowNewSources = 5,
    BlockOldSources = 6,
};

struct ReportRecord {
    ReportRecordType type = ReportRecordType::IsInclude;
    Ipv6Address group;
    std::vector<Ipv6Address> sources;
    std::vector<uint8_t> auxiliary_data;
};

struct ReportMessage {
    std::vector<ReportRecord> records;
};

bool decode_query(const uint8_t* data,
                 size_t length,
                 QueryMessage& output,
                 std::string* error = nullptr);
bool decode_query(const std::vector<uint8_t>& packet,
                 QueryMessage& output,
                 std::string* error = nullptr);

bool encode_query(const QueryMessage& query,
                 std::vector<uint8_t>& output,
                 uint16_t checksum = 0,
                 std::string* error = nullptr);
bool encode_query_icmpv6(const QueryMessage& query,
                         const Ipv6Address& source,
                         const Ipv6Address& destination,
                         std::vector<uint8_t>& output,
                         std::string* error = nullptr);

bool decode_report(const uint8_t* data,
                  size_t length,
                  ReportMessage& output,
                  std::string* error = nullptr);
bool decode_report(const std::vector<uint8_t>& packet,
                  ReportMessage& output,
                  std::string* error = nullptr);

bool encode_report(const ReportMessage& report,
                  std::vector<uint8_t>& output,
                  uint16_t checksum = 0,
                  std::string* error = nullptr);
bool encode_report_icmpv6(const ReportMessage& report,
                          const Ipv6Address& source,
                          const Ipv6Address& destination,
                          std::vector<uint8_t>& output,
                          std::string* error = nullptr);

enum class ReceptionProblem {
    None,
    InvalidSourceAddress,
    BadHopLimit,
    MissingRouterAlert,
    InvalidGroupAddress,
    InvalidSourceAddressInRecord,
    UnsupportedRecordType,
};

struct PacketContext {
    Ipv6Address source;
    uint8_t hop_limit = 1;
    bool router_alert_present = true;
    bool allow_unspecified_source = false;

    ReceptionProblem validate() const noexcept;
    bool valid() const noexcept { return validate() == ReceptionProblem::None; }
};

bool is_mld_link_local_source(const Ipv6Address& source) noexcept;

struct MldConfig {
    uint32_t robustness_variable = 2;
    uint32_t query_interval_seconds = 125;
    uint32_t query_response_interval_ms = 10000;
    uint32_t mali_ms = 0;
    uint32_t last_listener_query_interval_ms = 1000;
    uint32_t last_listener_query_count = 0;
    bool shorten_queried_timers = true;

    uint32_t effective_robustness_variable() const noexcept {
        return robustness_variable == 0 ? 2U : robustness_variable;
    }
    uint32_t effective_last_listener_query_count() const noexcept {
        return last_listener_query_count == 0
                   ? effective_robustness_variable()
                   : last_listener_query_count;
    }
    uint32_t mali_duration_ms() const noexcept {
        if (mali_ms != 0) {
            return mali_ms;
        }
        return effective_robustness_variable() * query_interval_seconds * 1000U +
               query_response_interval_ms;
    }
    uint32_t last_listener_query_time_ms() const noexcept {
        return last_listener_query_interval_ms *
               effective_last_listener_query_count();
    }
};

enum class FilterMode : uint8_t {
    Include,
    Exclude,
};

enum class GroupEventKind : uint8_t {
    ReportApplied,
    SourceTimerExpired,
    SourceBecameExcluded,
    ExcludeDowngradedToInclude,
    GroupDeleted,
};

struct SourceSnapshot {
    Ipv6Address source;
    uint64_t deadline_ms = 0;
    uint64_t remaining_ms = 0;
    bool timer_running = false;
};

struct GroupSnapshot {
    Ipv6Address group;
    FilterMode mode = FilterMode::Include;
    std::vector<Ipv6Address> include_sources;
    std::vector<SourceSnapshot> source_timers;
    std::vector<SourceSnapshot> requested_sources;
    std::vector<SourceSnapshot> excluded_sources;
    uint64_t filter_deadline_ms = 0;
    uint64_t filter_remaining_ms = 0;
};

struct GroupEvent {
    uint64_t at_ms = 0;
    Ipv6Address group;
    GroupEventKind kind = GroupEventKind::ReportApplied;
    FilterMode previous_mode = FilterMode::Include;
    FilterMode current_mode = FilterMode::Include;
    std::vector<Ipv6Address> sources;
};

struct OutgoingQuery {
    uint64_t id = 0;
    QueryMessage query;
    uint32_t attempt = 1;
    uint32_t total_attempts = 1;
    uint64_t due_at_ms = 0;
};

struct ReportResult {
    bool accepted = false;
    ReceptionProblem problem = ReceptionProblem::None;
    std::string error;
    std::vector<OutgoingQuery> queries;
    std::vector<GroupEvent> events;
};

struct TickResult {
    std::vector<OutgoingQuery> queries;
    std::vector<GroupEvent> events;
};

struct QueryReceptionResult {
    bool accepted = false;
    ReceptionProblem problem = ReceptionProblem::None;
    bool robustness_variable_updated = false;
    uint8_t robustness_variable = 0;
    bool query_interval_updated = false;
    uint32_t query_interval_seconds = 0;
    size_t timers_lowered = 0;
    bool timer_suppressed_by_s_flag = false;
};

class Mldv2Interface {
public:
    explicit Mldv2Interface(MldConfig config = MldConfig{});

    const MldConfig& config() const noexcept { return config_; }
    void reset();

    ReportResult handle_report(const ReportMessage& report, uint64_t now_ms);
    ReportResult handle_report(const ReportMessage& report,
                               uint64_t now_ms,
                               const PacketContext& context);

    QueryReceptionResult handle_query(const QueryMessage& query, uint64_t now_ms);
    QueryReceptionResult handle_query(const QueryMessage& query,
                                     uint64_t now_ms,
                                     const PacketContext& context);

    TickResult advance(uint64_t now_ms);

    std::optional<GroupSnapshot> snapshot(const Ipv6Address& group,
                                          uint64_t now_ms) const;
    std::vector<GroupSnapshot> snapshots(uint64_t now_ms) const;
    bool forwards(const Ipv6Address& group,
                  const Ipv6Address& source,
                  uint64_t now_ms) const;

    size_t pending_retry_count() const noexcept;
    std::vector<OutgoingQuery> pending_retries() const;

    uint8_t negotiated_robustness_variable() const noexcept {
        return negotiated_rv_;
    }
    uint32_t negotiated_query_interval_seconds() const noexcept {
        return negotiated_qi_;
    }

private:
    struct SourceState {
        Ipv6Address address;
        uint64_t deadline_ms = 0;
    };

    struct GroupState {
        Ipv6Address group;
        FilterMode mode = FilterMode::Include;
        std::map<Ipv6Address, SourceState> sources;
        uint64_t filter_deadline_ms = 0;
    };

    struct PendingRetry {
        QueryMessage query;
        uint32_t attempt = 1;
        uint32_t total_attempts = 1;
        uint64_t due_at_ms = 0;
    };

    using AddressSet = std::set<Ipv6Address>;

    ReportResult process_report(const ReportMessage& report, uint64_t now_ms);
    void process_record(const ReportRecord& record,
                        uint64_t now_ms,
                        ReportResult& result);
    QueryReceptionResult process_query(const QueryMessage& query, uint64_t now_ms);

    std::vector<GroupEvent> expire_timers(uint64_t now_ms);

    OutgoingQuery make_outgoing_query(const QueryMessage& query,
                                      bool suppress,
                                      uint32_t attempt,
                                      uint32_t total_attempts,
                                      uint64_t due_at_ms);
    void schedule_query(ReportResult& result,
                        uint64_t now_ms,
                        const Ipv6Address& group,
                        const std::vector<Ipv6Address>& sources);

    void set_source_mali(GroupState& group,
                         const Ipv6Address& source,
                         uint64_t now_ms);
    void set_source_zero(GroupState& group, const Ipv6Address& source);
    void lower_source_timer(GroupState& group,
                            const Ipv6Address& source,
                            uint64_t now_ms);
    void lower_filter_timer(GroupState& group, uint64_t now_ms);

    static GroupEvent make_event(uint64_t now_ms,
                                 const GroupState& group,
                                 GroupEventKind kind,
                                 FilterMode previous_mode,
                                 const std::vector<Ipv6Address>& sources);

    MldConfig config_;
    std::map<Ipv6Address, GroupState> groups_;
    std::vector<PendingRetry> retries_;
    uint64_t next_query_id_ = 1;
    uint8_t negotiated_rv_ = 0;
    uint32_t negotiated_qi_ = 125;
};

using Mldv2Router = Mldv2Interface;

} // namespace mldv2
