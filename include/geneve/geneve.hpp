#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

namespace geneve {

inline constexpr std::size_t kFixedHeaderSize = 8;
inline constexpr std::size_t kOptionHeaderSize = 4;
inline constexpr std::size_t kOptionDataUnitBytes = 4;
inline constexpr std::size_t kMaxOptionLengthWords = 63;
inline constexpr std::size_t kMaxOptionBytes =
    kMaxOptionLengthWords * kOptionDataUnitBytes;
inline constexpr std::size_t kMaxTlvLengthUnits = 31;
inline constexpr std::size_t kMaxOptionDataBytes =
    kMaxTlvLengthUnits * kOptionDataUnitBytes;
inline constexpr std::size_t kMetadataSlotSize = 64;
inline constexpr std::uint8_t kCriticalBit = 0x80;
inline constexpr std::uint8_t kTypeCodeMask = 0x7F;
inline constexpr std::uint8_t kLengthFieldMask = 0x1F;
inline constexpr std::uint32_t kVniMask = 0x00FFFFFFu;

enum GeneveStatus : int {
    GENEVE_OK = 0,
    ERR_INVALID_ARGUMENT = 1,
    ERR_TRUNCATED_PACKET = 2,
    ERR_BAD_VERSION = 3,
    ERR_OPT_LENGTH_OUT_OF_BOUNDS = 4,
    ERR_OPTION_TRUNCATED = 5,
    ERR_TLV_LENGTH_OUT_OF_BOUNDS = 6,
    ERR_CRITICAL_FLAG_MISMATCH = 7,
    ERR_UNKNOWN_CRITICAL_OPT = 8,
    ERR_INVALID_OPTION_LENGTH = 9,
    ERR_NO_MATCH = 10,
    ERR_RULE_INVALID = 11,
    ERR_REWRITE_TARGET_NOT_FOUND = 12,
    ERR_ENCODE_OVERFLOW = 13,
};

const char* geneveErrorString(GeneveStatus status) noexcept;

using MetadataSlot = std::array<std::uint8_t, kMetadataSlotSize>;
static_assert(sizeof(MetadataSlot) == kMetadataSlotSize,
              "Geneve metadata slot must be exactly 64 bytes");
using SlotId = std::size_t;
inline constexpr SlotId kInvalidSlot = static_cast<SlotId>(-1);
using RuleId = std::size_t;
inline constexpr RuleId kInvalidRule = static_cast<RuleId>(-1);

struct GeneveHeader {
    std::uint8_t version = 0;
    std::uint8_t option_length_words = 0;
    bool oam = false;
    bool critical = false;
    std::uint16_t protocol_type = 0;
    std::uint32_t vni = 0;
};

struct GeneveOption {
    std::uint16_t option_class = 0;
    std::uint8_t type_code = 0;
    bool critical = false;
    std::vector<std::uint8_t> data;
    SlotId slot_id = kInvalidSlot;

    std::uint8_t lengthUnits() const noexcept {
        return static_cast<std::uint8_t>(data.size() / kOptionDataUnitBytes);
    }

    std::uint8_t wireType() const noexcept {
        return static_cast<std::uint8_t>(
            (critical ? kCriticalBit : 0) | (type_code & kTypeCodeMask));
    }
};

struct GenevePacket {
    GeneveHeader header;
    std::vector<GeneveOption> options;
    std::vector<std::uint8_t> payload;
};

struct ParseResult {
    GeneveStatus status = GENEVE_OK;
    GenevePacket packet;

    explicit operator bool() const noexcept {
        return status == GENEVE_OK;
    }
};

class OptionRegistry;

ParseResult parseGeneve(const std::uint8_t* packet, std::size_t length,
                        const OptionRegistry* registry = nullptr);

ParseResult parseGeneve(const std::vector<std::uint8_t>& packet,
                        const OptionRegistry* registry = nullptr);

struct EncodeResult {
    GeneveStatus status = GENEVE_OK;
    std::vector<std::uint8_t> bytes;
};

EncodeResult encodeGeneve(const GenevePacket& packet);

GeneveStatus encodeGeneve(const GenevePacket& packet,
                          std::vector<std::uint8_t>& output);

struct OptionKey {
    std::uint16_t option_class = 0;
    std::uint8_t type_code = 0;
    std::uint8_t expected_length_units = 0;
    bool critical = false;

    std::uint32_t expectedDataLength() const noexcept {
        return static_cast<std::uint32_t>(expected_length_units) *
               kOptionDataUnitBytes;
    }
};

struct OptionBinding {
    OptionKey key;
    SlotId slot_id = kInvalidSlot;
    MetadataSlot metadata{};
};

class OptionRegistry {
public:
    SlotId registerOption(std::uint16_t option_class, std::uint8_t type_code,
                          std::uint8_t expected_length_units,
                          bool critical = false);

    SlotId registerOptionDataLength(std::uint16_t option_class,
                                    std::uint8_t type_code,
                                    std::uint8_t expected_data_bytes,
                                    bool critical = false);

    const OptionBinding* find(std::uint16_t option_class,
                             std::uint8_t type_code) const;
    const OptionBinding* find(const GeneveOption& option) const;

    OptionBinding* mutableBinding(SlotId slot_id);
    const OptionBinding* binding(SlotId slot_id) const;

    std::size_t size() const noexcept;
    void clear();

private:
    std::vector<OptionBinding> bindings_;
    std::unordered_map<std::uint64_t, SlotId> index_;
};

struct TlvMaskMatch {
    std::uint16_t option_class = 0;
    std::uint16_t class_mask = 0xFFFFu;
    std::uint8_t type = 0;
    std::uint8_t type_mask = 0xFFu;
    std::uint8_t length_units = 0;
    std::uint8_t length_mask = 0;
    std::vector<std::uint8_t> data;
    std::vector<std::uint8_t> data_mask;
};

struct FlowMatch {
    std::uint32_t vni = 0;
    std::uint32_t vni_mask = 0;
    bool match_vni = false;
    bool oam = false;
    bool match_oam = false;
    std::vector<TlvMaskMatch> tlvs;

    FlowMatch& setVni(std::uint32_t value,
                      std::uint32_t mask = kVniMask) noexcept {
        vni = value & kVniMask;
        vni_mask = mask & kVniMask;
        match_vni = true;
        return *this;
    }

    FlowMatch& setOam(bool value) noexcept {
        oam = value;
        match_oam = true;
        return *this;
    }

    FlowMatch& addTlv(const TlvMaskMatch& match) {
        tlvs.push_back(match);
        return *this;
    }

    FlowMatch& addTlv(TlvMaskMatch&& match) {
        tlvs.push_back(std::move(match));
        return *this;
    }
};

struct OptionRewriteAction {
    enum class Operation : std::uint8_t {
        ReplaceData,
        Remove,
        Add,
        SetCritical,
    };

    Operation operation = Operation::ReplaceData;
    std::uint16_t option_class = 0;
    std::uint8_t type_code = 0;
    bool critical = false;
    bool all_matches = false;
    std::vector<std::uint8_t> data;

    static OptionRewriteAction replaceData(
        std::uint16_t option_class, std::uint8_t type_code,
        std::vector<std::uint8_t> data, bool all_matches = false);
    static OptionRewriteAction removeOption(
        std::uint16_t option_class, std::uint8_t type_code,
        bool all_matches = false);
    static OptionRewriteAction addOption(
        std::uint16_t option_class, std::uint8_t type_code, bool critical,
        std::vector<std::uint8_t> data);
    static OptionRewriteAction setCritical(std::uint16_t option_class,
                                            std::uint8_t type_code,
                                            bool critical,
                                            bool all_matches = false);
};

struct RewritePlan {
    std::vector<OptionRewriteAction> options;
    std::optional<std::uint16_t> protocol_type;
    std::optional<std::uint32_t> vni;
    std::optional<bool> oam;
};

GeneveStatus applyGeneveRewrite(GenevePacket& packet,
                                const RewritePlan& plan);

GeneveStatus validateFlowMatch(const FlowMatch& match);

struct FlowRule {
    RuleId id = kInvalidRule;
    std::uint32_t priority = 0;
    FlowMatch match;
    RewritePlan rewrite;
};

struct TlvHit {
    std::size_t condition_index = 0;
    std::size_t option_index = 0;
    SlotId slot_id = kInvalidSlot;
};

struct MatchResult {
    GeneveStatus status = ERR_NO_MATCH;
    RuleId rule_id = kInvalidRule;
    std::uint32_t priority = 0;
    std::vector<TlvHit> hits;
    const FlowRule* rule = nullptr;
};

struct AddRuleResult {
    GeneveStatus status = GENEVE_OK;
    RuleId rule_id = kInvalidRule;
};

class FlowMatcher {
public:
    RuleId addRule(FlowMatch criteria, RewritePlan rewrite = {},
                   std::uint32_t priority = 0);

    void clear() noexcept;
    std::size_t ruleCount() const noexcept;

    MatchResult match(const GenevePacket& packet,
                      const OptionRegistry* registry = nullptr) const;

    static bool tlvMatches(const GeneveOption& option,
                           const TlvMaskMatch& match);
    static bool criteriaMatches(const GenevePacket& packet,
                                const FlowMatch& criteria);

private:
    std::vector<FlowRule> rules_;
};

struct ProcessResult {
    GeneveStatus status = GENEVE_OK;
    std::vector<std::uint8_t> output;
    MatchResult match;
};

class OffloadEngine {
public:
    OptionRegistry& registry() noexcept { return registry_; }
    const OptionRegistry& registry() const noexcept { return registry_; }
    FlowMatcher& matcher() noexcept { return matcher_; }
    const FlowMatcher& matcher() const noexcept { return matcher_; }

    SlotId registerOption(std::uint16_t option_class,
                          std::uint8_t type_code,
                          std::uint8_t expected_length_units,
                          bool critical = false);

    AddRuleResult addRule(FlowMatch criteria, RewritePlan rewrite = {},
                          std::uint32_t priority = 0);

    ProcessResult process(const std::uint8_t* packet,
                          std::size_t length) const;
    ProcessResult process(const std::vector<std::uint8_t>& packet) const;

private:
    OptionRegistry registry_;
    FlowMatcher matcher_;
};

}  // namespace geneve
