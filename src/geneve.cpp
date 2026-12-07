#include "geneve/geneve.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace geneve {
namespace {

std::uint16_t readBe16(const std::uint8_t* pointer) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(pointer[0]) << 8) |
                                      pointer[1]);
}

std::uint32_t readBe24(const std::uint8_t* pointer) noexcept {
    return (static_cast<std::uint32_t>(pointer[0]) << 16) |
           (static_cast<std::uint32_t>(pointer[1]) << 8) |
           static_cast<std::uint32_t>(pointer[2]);
}

void writeBe16(std::uint8_t* pointer, std::uint16_t value) noexcept {
    pointer[0] = static_cast<std::uint8_t>(value >> 8);
    pointer[1] = static_cast<std::uint8_t>(value & 0xFFu);
}

void writeBe24(std::uint8_t* pointer, std::uint32_t value) noexcept {
    pointer[0] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
    pointer[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    pointer[2] = static_cast<std::uint8_t>(value & 0xFFu);
}

bool validOptionDataLength(std::size_t length) noexcept {
    return length <= kMaxOptionDataBytes &&
           (length % kOptionDataUnitBytes) == 0;
}

std::uint64_t registryKey(std::uint16_t option_class,
                         std::uint8_t type_code) noexcept {
    return (static_cast<std::uint64_t>(option_class) << 8) | type_code;
}

bool maskedEqual(std::uint32_t actual, std::uint32_t expected,
                 std::uint32_t mask) noexcept {
    return (actual & mask) == (expected & mask);
}

}  // namespace

const char* geneveErrorString(GeneveStatus status) noexcept {
    switch (status) {
        case GENEVE_OK:
            return "ok";
        case ERR_INVALID_ARGUMENT:
            return "invalid argument";
        case ERR_TRUNCATED_PACKET:
            return "truncated Geneve packet";
        case ERR_BAD_VERSION:
            return "unsupported Geneve version";
        case ERR_OPT_LENGTH_OUT_OF_BOUNDS:
            return "Geneve option length out of bounds";
        case ERR_OPTION_TRUNCATED:
            return "truncated Geneve TLV option";
        case ERR_TLV_LENGTH_OUT_OF_BOUNDS:
            return "Geneve TLV length exceeds option area";
        case ERR_CRITICAL_FLAG_MISMATCH:
            return "critical option does not match outer C flag";
        case ERR_UNKNOWN_CRITICAL_OPT:
            return "unknown critical Geneve option";
        case ERR_INVALID_OPTION_LENGTH:
            return "invalid Geneve option data length";
        case ERR_NO_MATCH:
            return "no offload flow match";
        case ERR_RULE_INVALID:
            return "invalid offload rule";
        case ERR_REWRITE_TARGET_NOT_FOUND:
            return "Geneve rewrite target not found";
        case ERR_ENCODE_OVERFLOW:
            return "encoded Geneve packet exceeds limits";
    }
    return "unknown Geneve error";
}

ParseResult parseGeneve(const std::uint8_t* packet, std::size_t length,
                        const OptionRegistry* registry) {
    ParseResult result;

    if (packet == nullptr && length != 0) {
        result.status = ERR_INVALID_ARGUMENT;
        return result;
    }
    if (length < kFixedHeaderSize) {
        result.status = ERR_TRUNCATED_PACKET;
        return result;
    }

    const std::uint8_t first = packet[0];
    const std::uint8_t second = packet[1];

    if ((first >> 6) != 0) {
        result.status = ERR_BAD_VERSION;
        return result;
    }

    GenevePacket decoded;
    decoded.header.version = 0;
    decoded.header.option_length_words =
        static_cast<std::uint8_t>(first & 0x3Fu);
    const std::size_t option_area_size =
        static_cast<std::size_t>(decoded.header.option_length_words) *
        kOptionDataUnitBytes;

    if (option_area_size > kMaxOptionBytes) {
        result.status = ERR_OPT_LENGTH_OUT_OF_BOUNDS;
        return result;
    }

    decoded.header.oam = (second & 0x80u) != 0;
    decoded.header.critical = (second & 0x40u) != 0;
    decoded.header.protocol_type = readBe16(packet + 2);
    decoded.header.vni = readBe24(packet + 4);

    const std::size_t declared_size = kFixedHeaderSize + option_area_size;
    if (length < declared_size) {
        result.status = ERR_TRUNCATED_PACKET;
        return result;
    }

    const std::uint8_t* option_area = packet + kFixedHeaderSize;
    std::size_t offset = 0;
    bool contains_critical_option = false;

    while (offset < option_area_size) {
        if (option_area_size - offset < kOptionHeaderSize) {
            result.status = ERR_OPTION_TRUNCATED;
            return result;
        }

        const std::uint8_t* option_header = option_area + offset;
        GeneveOption option;
        option.option_class = readBe16(option_header);
        const std::uint8_t type_byte = option_header[2];
        option.type_code = static_cast<std::uint8_t>(type_byte & kTypeCodeMask);
        option.critical = (type_byte & kCriticalBit) != 0;
        const std::uint8_t length_units =
            static_cast<std::uint8_t>(option_header[3] & kLengthFieldMask);
        const std::size_t data_size =
            static_cast<std::size_t>(length_units) * kOptionDataUnitBytes;
        const std::size_t option_size = kOptionHeaderSize + data_size;

        if (offset + option_size > option_area_size) {
            result.status = ERR_TLV_LENGTH_OUT_OF_BOUNDS;
            return result;
        }

        option.data.assign(option_header + kOptionHeaderSize,
                           option_header + kOptionHeaderSize + data_size);

        if (option.critical) {
            contains_critical_option = true;
            if (!decoded.header.critical) {
                result.status = ERR_CRITICAL_FLAG_MISMATCH;
                return result;
            }
        }

        const OptionBinding* binding =
            registry != nullptr
                ? registry->find(option.option_class, option.type_code)
                : nullptr;
        if (binding != nullptr) {
            option.slot_id = binding->slot_id;
        } else if (registry != nullptr && option.critical) {
            result.status = ERR_UNKNOWN_CRITICAL_OPT;
            return result;
        }

        decoded.options.push_back(std::move(option));
        offset += option_size;
    }

    if (decoded.header.critical && !contains_critical_option) {
        result.status = ERR_CRITICAL_FLAG_MISMATCH;
        return result;
    }

    decoded.payload.assign(packet + declared_size, packet + length);
    result.packet = std::move(decoded);
    result.status = GENEVE_OK;
    return result;
}

ParseResult parseGeneve(const std::vector<std::uint8_t>& packet,
                        const OptionRegistry* registry) {
    return parseGeneve(packet.data(), packet.size(), registry);
}

GeneveStatus encodeGeneve(const GenevePacket& packet,
                          std::vector<std::uint8_t>& output) {
    output.clear();

    if (packet.header.version != 0) {
        return ERR_BAD_VERSION;
    }
    if (packet.header.vni > kVniMask) {
        return ERR_INVALID_ARGUMENT;
    }

    std::size_t option_area_size = 0;
    bool contains_critical_option = false;

    for (const GeneveOption& option : packet.options) {
        if (option.type_code > kTypeCodeMask) {
            return ERR_INVALID_ARGUMENT;
        }
        if (!validOptionDataLength(option.data.size())) {
            return ERR_INVALID_OPTION_LENGTH;
        }

        const std::size_t option_size =
            kOptionHeaderSize + option.data.size();
        if (option_area_size > kMaxOptionBytes ||
            option_size > kMaxOptionBytes - option_area_size) {
            return ERR_ENCODE_OVERFLOW;
        }

        option_area_size += option_size;
        contains_critical_option = contains_critical_option || option.critical;
    }

    if (option_area_size > kMaxOptionBytes ||
        (option_area_size % kOptionDataUnitBytes) != 0) {
        return ERR_ENCODE_OVERFLOW;
    }

    const std::size_t option_length_words =
        option_area_size / kOptionDataUnitBytes;
    if (option_length_words > kMaxOptionLengthWords) {
        return ERR_ENCODE_OVERFLOW;
    }

    const std::size_t total_size =
        kFixedHeaderSize + option_area_size + packet.payload.size();
    output.resize(total_size);

    std::uint8_t* header = output.data();
    header[0] = static_cast<std::uint8_t>(option_length_words & 0x3Fu);
    header[1] = static_cast<std::uint8_t>(
        (packet.header.oam ? 0x80u : 0) |
        (contains_critical_option ? 0x40u : 0));
    writeBe16(header + 2, packet.header.protocol_type);
    writeBe24(header + 4, packet.header.vni & kVniMask);
    header[7] = 0;

    std::size_t offset = kFixedHeaderSize;
    for (const GeneveOption& option : packet.options) {
        std::uint8_t* option_header = output.data() + offset;
        writeBe16(option_header, option.option_class);
        option_header[2] = option.wireType();
        option_header[3] =
            static_cast<std::uint8_t>((option.data.size() /
                                       kOptionDataUnitBytes) &
                                      kLengthFieldMask);

        if (!option.data.empty()) {
            std::memcpy(option_header + kOptionHeaderSize, option.data.data(),
                        option.data.size());
        }
        offset += kOptionHeaderSize + option.data.size();
    }

    if (!packet.payload.empty()) {
        std::memcpy(output.data() + kFixedHeaderSize + option_area_size,
                    packet.payload.data(), packet.payload.size());
    }

    return GENEVE_OK;
}

EncodeResult encodeGeneve(const GenevePacket& packet) {
    EncodeResult result;
    result.status = encodeGeneve(packet, result.bytes);
    return result;
}

SlotId OptionRegistry::registerOption(std::uint16_t option_class,
                                      std::uint8_t type_code,
                                      std::uint8_t expected_length_units,
                                      bool critical) {
    if (type_code > kTypeCodeMask ||
        expected_length_units > kMaxTlvLengthUnits) {
        return kInvalidSlot;
    }

    const std::uint64_t key = registryKey(option_class, type_code);
    const auto existing = index_.find(key);
    if (existing != index_.end()) {
        OptionBinding& binding = bindings_[existing->second];
        binding.key = {option_class, type_code, expected_length_units,
                       critical};
        binding.metadata[2] =
            static_cast<std::uint8_t>(type_code |
                                      (critical ? kCriticalBit : 0));
        binding.metadata[3] = expected_length_units;
        return binding.slot_id;
    }

    OptionBinding binding;
    binding.key = {option_class, type_code, expected_length_units, critical};
    binding.slot_id = bindings_.size();
    binding.metadata.fill(0);
    binding.metadata[0] = static_cast<std::uint8_t>(option_class >> 8);
    binding.metadata[1] = static_cast<std::uint8_t>(option_class & 0xFFu);
    binding.metadata[2] =
        static_cast<std::uint8_t>(type_code | (critical ? kCriticalBit : 0));
    binding.metadata[3] = expected_length_units;

    const SlotId slot_id = binding.slot_id;
    bindings_.push_back(std::move(binding));
    index_.emplace(key, slot_id);
    return slot_id;
}

SlotId OptionRegistry::registerOptionDataLength(
    std::uint16_t option_class, std::uint8_t type_code,
    std::uint8_t expected_data_bytes, bool critical) {
    if (!validOptionDataLength(expected_data_bytes)) {
        return kInvalidSlot;
    }
    return registerOption(option_class, type_code,
                          static_cast<std::uint8_t>(
                              expected_data_bytes / kOptionDataUnitBytes),
                          critical);
}

const OptionBinding* OptionRegistry::find(std::uint16_t option_class,
                                           std::uint8_t type_code) const {
    const auto found = index_.find(registryKey(option_class, type_code));
    if (found == index_.end()) {
        return nullptr;
    }
    return &bindings_[found->second];
}

const OptionBinding* OptionRegistry::find(const GeneveOption& option) const {
    return find(option.option_class, option.type_code);
}

OptionBinding* OptionRegistry::mutableBinding(SlotId slot_id) {
    if (slot_id >= bindings_.size()) {
        return nullptr;
    }
    return &bindings_[slot_id];
}

const OptionBinding* OptionRegistry::binding(SlotId slot_id) const {
    if (slot_id >= bindings_.size()) {
        return nullptr;
    }
    return &bindings_[slot_id];
}

std::size_t OptionRegistry::size() const noexcept {
    return bindings_.size();
}

void OptionRegistry::clear() {
    bindings_.clear();
    index_.clear();
}

OptionRewriteAction OptionRewriteAction::replaceData(
    std::uint16_t option_class, std::uint8_t type_code,
    std::vector<std::uint8_t> data, bool all_matches) {
    OptionRewriteAction action;
    action.operation = Operation::ReplaceData;
    action.option_class = option_class;
    action.type_code = type_code;
    action.all_matches = all_matches;
    action.data = std::move(data);
    return action;
}

OptionRewriteAction OptionRewriteAction::removeOption(
    std::uint16_t option_class, std::uint8_t type_code, bool all_matches) {
    OptionRewriteAction action;
    action.operation = Operation::Remove;
    action.option_class = option_class;
    action.type_code = type_code;
    action.all_matches = all_matches;
    return action;
}

OptionRewriteAction OptionRewriteAction::addOption(
    std::uint16_t option_class, std::uint8_t type_code, bool critical,
    std::vector<std::uint8_t> data) {
    OptionRewriteAction action;
    action.operation = Operation::Add;
    action.option_class = option_class;
    action.type_code = type_code;
    action.critical = critical;
    action.data = std::move(data);
    return action;
}

OptionRewriteAction OptionRewriteAction::setCritical(
    std::uint16_t option_class, std::uint8_t type_code, bool critical,
    bool all_matches) {
    OptionRewriteAction action;
    action.operation = Operation::SetCritical;
    action.option_class = option_class;
    action.type_code = type_code;
    action.critical = critical;
    action.all_matches = all_matches;
    return action;
}

namespace {

std::vector<std::size_t> findRewriteTargets(const GenevePacket& packet,
                                            std::uint16_t option_class,
                                            std::uint8_t type_code) {
    std::vector<std::size_t> indices;
    for (std::size_t index = 0; index < packet.options.size(); ++index) {
        const GeneveOption& option = packet.options[index];
        if (option.option_class == option_class &&
            option.type_code == type_code) {
            indices.push_back(index);
        }
    }
    return indices;
}

}  // namespace

GeneveStatus applyGeneveRewrite(GenevePacket& packet,
                                const RewritePlan& plan) {
    for (const OptionRewriteAction& action : plan.options) {
        const std::vector<std::size_t> targets =
            findRewriteTargets(packet, action.option_class, action.type_code);

        switch (action.operation) {
            case OptionRewriteAction::Operation::ReplaceData: {
                if (!validOptionDataLength(action.data.size())) {
                    return ERR_INVALID_OPTION_LENGTH;
                }
                if (targets.empty()) {
                    return ERR_REWRITE_TARGET_NOT_FOUND;
                }
                const std::size_t count =
                    action.all_matches ? targets.size() : 1;
                for (std::size_t i = 0; i < count; ++i) {
                    packet.options[targets[i]].data = action.data;
                }
                break;
            }

            case OptionRewriteAction::Operation::Remove: {
                if (targets.empty()) {
                    return ERR_REWRITE_TARGET_NOT_FOUND;
                }
                if (action.all_matches) {
                    for (auto iterator = packet.options.begin();
                         iterator != packet.options.end();) {
                        if (iterator->option_class == action.option_class &&
                            iterator->type_code == action.type_code) {
                            iterator = packet.options.erase(iterator);
                        } else {
                            ++iterator;
                        }
                    }
                } else {
                    packet.options.erase(packet.options.begin() + targets.front());
                }
                break;
            }

            case OptionRewriteAction::Operation::Add: {
                if (action.type_code > kTypeCodeMask ||
                    !validOptionDataLength(action.data.size())) {
                    return ERR_INVALID_OPTION_LENGTH;
                }
                GeneveOption option;
                option.option_class = action.option_class;
                option.type_code = action.type_code;
                option.critical = action.critical;
                option.data = action.data;
                packet.options.push_back(std::move(option));
                break;
            }

            case OptionRewriteAction::Operation::SetCritical: {
                if (targets.empty()) {
                    return ERR_REWRITE_TARGET_NOT_FOUND;
                }
                const std::size_t count =
                    action.all_matches ? targets.size() : 1;
                for (std::size_t i = 0; i < count; ++i) {
                    packet.options[targets[i]].critical = action.critical;
                }
                break;
            }
        }
    }

    if (plan.protocol_type.has_value()) {
        packet.header.protocol_type = *plan.protocol_type;
    }
    if (plan.vni.has_value()) {
        if (*plan.vni > kVniMask) {
            return ERR_INVALID_ARGUMENT;
        }
        packet.header.vni = *plan.vni;
    }
    if (plan.oam.has_value()) {
        packet.header.oam = *plan.oam;
    }

    packet.header.critical = std::any_of(
        packet.options.begin(), packet.options.end(),
        [](const GeneveOption& option) { return option.critical; });

    return GENEVE_OK;
}

GeneveStatus validateFlowMatch(const FlowMatch& match) {
    if (match.match_vni && (match.vni_mask & ~kVniMask) != 0) {
        return ERR_RULE_INVALID;
    }
    for (const TlvMaskMatch& tlv : match.tlvs) {
        if (!tlv.data_mask.empty() &&
            tlv.data.size() != tlv.data_mask.size()) {
            return ERR_RULE_INVALID;
        }
        if (tlv.data.empty() && !tlv.data_mask.empty()) {
            return ERR_RULE_INVALID;
        }
    }
    return GENEVE_OK;
}

RuleId FlowMatcher::addRule(FlowMatch criteria, RewritePlan rewrite,
                            std::uint32_t priority) {
    const RuleId id = rules_.size();
    FlowRule rule;
    rule.id = id;
    rule.priority = priority;
    rule.match = std::move(criteria);
    rule.rewrite = std::move(rewrite);
    rules_.push_back(std::move(rule));
    return id;
}

void FlowMatcher::clear() noexcept {
    rules_.clear();
}

std::size_t FlowMatcher::ruleCount() const noexcept {
    return rules_.size();
}

bool FlowMatcher::tlvMatches(const GeneveOption& option,
                             const TlvMaskMatch& match) {
    if (!maskedEqual(option.option_class, match.option_class,
                     match.class_mask)) {
        return false;
    }

    const std::uint8_t wire_type = option.wireType();
    if (!maskedEqual(wire_type, match.type, match.type_mask)) {
        return false;
    }

    if (match.length_mask != 0 &&
        !maskedEqual(option.lengthUnits(), match.length_units,
                     match.length_mask)) {
        return false;
    }

    if (!match.data.empty()) {
        if (option.data.size() < match.data.size()) {
            return false;
        }
        for (std::size_t i = 0; i < match.data.size(); ++i) {
            const std::uint8_t mask =
                match.data_mask.empty() ? 0xFFu : match.data_mask[i];
            if ((option.data[i] & mask) != (match.data[i] & mask)) {
                return false;
            }
        }
    }

    return true;
}

bool FlowMatcher::criteriaMatches(const GenevePacket& packet,
                                  const FlowMatch& criteria) {
    if (criteria.match_vni &&
        !maskedEqual(packet.header.vni, criteria.vni, criteria.vni_mask)) {
        return false;
    }
    if (criteria.match_oam && packet.header.oam != criteria.oam) {
        return false;
    }

    for (const TlvMaskMatch& tlv : criteria.tlvs) {
        bool found = false;
        for (const GeneveOption& option : packet.options) {
            if (tlvMatches(option, tlv)) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

MatchResult FlowMatcher::match(const GenevePacket& packet,
                               const OptionRegistry* registry) const {
    MatchResult result;
    RuleId selected = kInvalidRule;
    std::uint32_t selected_priority = 0;

    for (const FlowRule& rule : rules_) {
        if (!criteriaMatches(packet, rule.match)) {
            continue;
        }
        if (selected == kInvalidRule || rule.priority > selected_priority) {
            selected = rule.id;
            selected_priority = rule.priority;
            result.rule = &rule;
        }
    }

    if (selected == kInvalidRule) {
        return result;
    }

    result.status = GENEVE_OK;
    result.rule_id = selected;
    result.priority = selected_priority;

    const FlowRule& rule = *result.rule;
    for (std::size_t condition_index = 0;
         condition_index < rule.match.tlvs.size(); ++condition_index) {
        const TlvMaskMatch& tlv = rule.match.tlvs[condition_index];
        for (std::size_t option_index = 0;
             option_index < packet.options.size(); ++option_index) {
            const GeneveOption& option = packet.options[option_index];
            if (!tlvMatches(option, tlv)) {
                continue;
            }

            TlvHit hit;
            hit.condition_index = condition_index;
            hit.option_index = option_index;
            if (registry != nullptr) {
                const OptionBinding* binding =
                    registry->find(option.option_class, option.type_code);
                if (binding != nullptr) {
                    hit.slot_id = binding->slot_id;
                }
            }
            result.hits.push_back(hit);
            break;
        }
    }

    return result;
}

SlotId OffloadEngine::registerOption(std::uint16_t option_class,
                                     std::uint8_t type_code,
                                     std::uint8_t expected_length_units,
                                     bool critical) {
    return registry_.registerOption(option_class, type_code,
                                    expected_length_units, critical);
}

AddRuleResult OffloadEngine::addRule(FlowMatch criteria, RewritePlan rewrite,
                                     std::uint32_t priority) {
    const GeneveStatus validation = validateFlowMatch(criteria);
    if (validation != GENEVE_OK) {
        return {validation, kInvalidRule};
    }
    const RuleId rule_id =
        matcher_.addRule(std::move(criteria), std::move(rewrite), priority);
    return {GENEVE_OK, rule_id};
}

ProcessResult OffloadEngine::process(const std::uint8_t* packet,
                                     std::size_t length) const {
    ProcessResult result;

    ParseResult parsed = parseGeneve(packet, length, &registry_);
    if (!parsed) {
        result.status = parsed.status;
        return result;
    }

    MatchResult matched = matcher_.match(parsed.packet, &registry_);
    result.match = matched;
    if (matched.status != GENEVE_OK) {
        result.status = matched.status;
        return result;
    }

    GenevePacket rewritten = std::move(parsed.packet);
    const GeneveStatus rewrite_status =
        applyGeneveRewrite(rewritten, matched.rule->rewrite);
    if (rewrite_status != GENEVE_OK) {
        result.status = rewrite_status;
        return result;
    }

    EncodeResult encoded = encodeGeneve(rewritten);
    if (encoded.status != GENEVE_OK) {
        result.status = encoded.status;
        return result;
    }

    result.status = GENEVE_OK;
    result.output = std::move(encoded.bytes);
    return result;
}

ProcessResult OffloadEngine::process(const std::vector<std::uint8_t>& packet) const {
    return process(packet.data(), packet.size());
}

}  // namespace geneve
