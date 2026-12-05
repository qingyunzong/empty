#include "fat32/lfn.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace fat32::lfn {

uint8_t shortNameChecksum(const uint8_t name11[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; ++i) {
        const uint8_t rotated = static_cast<uint8_t>(((sum & 1u) << 7) | (sum >> 1));
        sum = static_cast<uint8_t>(rotated + name11[i]);
    }
    return sum;
}

uint8_t shortNameChecksum(const std::array<uint8_t, 11>& name11) {
    return shortNameChecksum(name11.data());
}

std::u16string utf8ToUtf16(const std::string& utf8) {
    std::u16string out;
    size_t i = 0;
    while (i < utf8.size()) {
        const unsigned char lead = static_cast<unsigned char>(utf8[i]);
        uint32_t cp = 0;
        int extra = 0;
        if (lead < 0x80) {
            cp = lead;
            extra = 0;
        } else if ((lead & 0xE0) == 0xC0) {
            cp = lead & 0x1F;
            extra = 1;
        } else if ((lead & 0xF0) == 0xE0) {
            cp = lead & 0x0F;
            extra = 2;
        } else if ((lead & 0xF8) == 0xF0) {
            cp = lead & 0x07;
            extra = 3;
        } else {
            out.push_back(char16_t(0xFFFD));
            ++i;
            continue;
        }
        if (i + static_cast<size_t>(extra) >= utf8.size()) {
            out.push_back(char16_t(0xFFFD));
            break;
        }
        bool valid = true;
        for (int k = 1; k <= extra; ++k) {
            const unsigned char cont = static_cast<unsigned char>(utf8[i + static_cast<size_t>(k)]);
            if ((cont & 0xC0) != 0x80) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (cont & 0x3F);
        }
        if (!valid) {
            out.push_back(char16_t(0xFFFD));
            ++i;
            continue;
        }
        i += static_cast<size_t>(extra) + 1;
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800u + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00u + (cp & 0x3FFu)));
        }
    }
    return out;
}

std::string utf16ToUtf8(const std::u16string& utf16) {
    std::string out;
    for (size_t i = 0; i < utf16.size(); ++i) {
        uint32_t cp = static_cast<uint32_t>(utf16[i]);
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < utf16.size()) {
            const uint32_t low = static_cast<uint32_t>(utf16[i + 1]);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                ++i;
            } else {
                cp = 0xFFFD;
            }
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::array<uint8_t, 11> packShortField(const std::string& shortName) {
    std::array<uint8_t, 11> field{};
    field.fill(static_cast<uint8_t>(' '));
    size_t dot = shortName.find('.');
    std::string base = (dot == std::string::npos) ? shortName : shortName.substr(0, dot);
    std::string ext = (dot == std::string::npos) ? std::string{} : shortName.substr(dot + 1);
    for (size_t i = 0; i < base.size() && i < 8; ++i) {
        field[i] = static_cast<uint8_t>(base[i]);
    }
    for (size_t i = 0; i < ext.size() && i < 3; ++i) {
        field[8 + i] = static_cast<uint8_t>(ext[i]);
    }
    return field;
}

std::string formatShortField(const uint8_t field11[11]) {
    std::string base(reinterpret_cast<const char*>(field11), 8);
    std::string ext(reinterpret_cast<const char*>(field11 + 8), 3);
    while (!base.empty() && base.back() == ' ') base.pop_back();
    while (!ext.empty() && ext.back() == ' ') ext.pop_back();
    if (ext.empty()) return base;
    return base + "." + ext;
}

namespace {

bool isLegalShortChar(uint16_t c) {
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    if (c >= 'a' && c <= 'z') return true;
    switch (c) {
        case '!': case '#': case '$': case '%': case '&': case '\'':
        case '(': case ')': case '-': case '@': case '^': case '_':
        case '`': case '{': case '}': case '~':
            return true;
        default:
            return false;
    }
}

char uppercaseAscii(uint16_t c) {
    if (c >= 'a' && c <= 'z') return static_cast<char>(c - 'a' + 'A');
    return static_cast<char>(c);
}

bool shortNameExists(const std::string& candidate,
                     const std::vector<std::string>& existing) {
    for (const std::string& name : existing) {
        if (name.size() != candidate.size()) continue;
        bool equal = true;
        for (size_t i = 0; i < name.size(); ++i) {
            char a = name[i];
            char b = candidate[i];
            if (a >= 'a' && a <= 'z') a = static_cast<char>(a - 'a' + 'A');
            if (b >= 'a' && b <= 'z') b = static_cast<char>(b - 'a' + 'A');
            if (a != b) {
                equal = false;
                break;
            }
        }
        if (equal) return true;
    }
    return false;
}

}  // namespace

ShortNameResult generateShortName(const std::u16string& longName,
                                  const std::vector<std::string>& existingShortNames) {
    // Split base/extension at the last ASCII dot. A leading dot (dotfile)
    // is treated as part of the base name.
    size_t dotPos = std::u16string::npos;
    for (size_t i = 0; i < longName.size(); ++i) {
        if (longName[i] == 0x002E) dotPos = i;
    }
    std::u16string baseRaw;
    std::u16string extRaw;
    if (dotPos != std::u16string::npos && dotPos != 0) {
        baseRaw = longName.substr(0, dotPos);
        extRaw = longName.substr(dotPos + 1);
    } else if (dotPos == 0) {
        baseRaw = longName.substr(1);
    } else {
        baseRaw = longName;
    }

    std::string sanitizedBase;
    std::string sanitizedExt;
    bool droppedChar = false;
    for (char16_t ch : baseRaw) {
        const uint16_t c = static_cast<uint16_t>(ch);
        if (isLegalShortChar(c)) {
            sanitizedBase.push_back(uppercaseAscii(c));
        } else {
            droppedChar = true;
        }
    }
    for (char16_t ch : extRaw) {
        const uint16_t c = static_cast<uint16_t>(ch);
        if (isLegalShortChar(c)) {
            sanitizedExt.push_back(uppercaseAscii(c));
        } else {
            droppedChar = true;
        }
    }
    if (sanitizedExt.size() > 3) sanitizedExt.resize(3);

    auto compose = [](const std::string& base, const std::string& ext) {
        return ext.empty() ? base : base + "." + ext;
    };

    // Fast path: the name canonicalizes to a plain 8.3 alias without any
    // truncation or character loss (case differences still use LFN).
    const bool plainFits = !droppedChar && sanitizedBase.size() <= 8 &&
                           sanitizedExt.size() <= 3;
    if (plainFits) {
        const std::string candidate = compose(sanitizedBase, sanitizedExt);
        if (!shortNameExists(candidate, existingShortNames)) {
            return {candidate, packShortField(candidate)};
        }
    }

    // Tilde numeric tail: <prefix>~<n>, total base length <= 8.
    std::string prefix = sanitizedBase;
    if (prefix.empty()) prefix = "LFN";
    for (uint32_t n = 1; n < 1000000u; ++n) {
        const std::string number = std::to_string(n);
        const size_t maxPrefix = 8u - 1u - number.size();  // '~' + digits
        std::string truncatedPrefix = prefix.substr(0, std::min(prefix.size(), maxPrefix));
        const std::string candidateBase = truncatedPrefix + "~" + number;
        const std::string candidate = compose(candidateBase, sanitizedExt);
        if (!shortNameExists(candidate, existingShortNames)) {
            return {candidate, packShortField(candidate)};
        }
    }
    throw std::runtime_error("fat32::lfn: unable to allocate unique short name");
}

std::array<uint16_t, 13> extractSlotChars(const SlotBytes& slot) {
    std::array<uint16_t, 13> chars{};
    for (int i = 0; i < 13; ++i) {
        int offset;
        if (i < 5) {
            offset = 1 + i * 2;
        } else if (i < 11) {
            offset = 14 + (i - 5) * 2;
        } else {
            offset = 26 + (i - 11) * 2;
        }
        chars[static_cast<size_t>(i)] =
            static_cast<uint16_t>(slot[static_cast<size_t>(offset)] |
                                  (slot[static_cast<size_t>(offset + 1)] << 8));
    }
    return chars;
}

std::vector<SlotBytes> encodeLongName(const std::u16string& name, uint8_t checksum) {
    std::vector<uint16_t> units;
    units.reserve(name.size() + 1);
    for (char16_t ch : name) units.push_back(static_cast<uint16_t>(ch));
    units.push_back(0x0000);  // NUL terminator
    const size_t slotCount = (units.size() + 12u) / 13u;
    while (units.size() < slotCount * 13u) units.push_back(0xFFFF);  // padding

    std::vector<SlotBytes> physical;
    physical.reserve(slotCount);
    for (size_t physicalIndex = 0; physicalIndex < slotCount; ++physicalIndex) {
        const size_t logicalChunk = slotCount - 1 - physicalIndex;
        SlotBytes slot{};
        slot.fill(0);
        const uint8_t sequenceLow = static_cast<uint8_t>(logicalChunk + 1u);
        slot[0] = static_cast<uint8_t>(sequenceLow | (physicalIndex == 0 ? LFN_SEQ_LAST : 0));
        slot[11] = ATTR_LONG_NAME;
        slot[12] = 0x00;  // type
        slot[13] = checksum;
        const auto chars = [&](int charIndex) -> uint16_t {
            return units[logicalChunk * 13u + static_cast<size_t>(charIndex)];
        };
        for (int i = 0; i < 13; ++i) {
            int offset;
            if (i < 5) {
                offset = 1 + i * 2;
            } else if (i < 11) {
                offset = 14 + (i - 5) * 2;
            } else {
                offset = 26 + (i - 11) * 2;
            }
            const uint16_t value = chars(i);
            slot[static_cast<size_t>(offset)] = static_cast<uint8_t>(value & 0xFFu);
            slot[static_cast<size_t>(offset + 1)] = static_cast<uint8_t>((value >> 8) & 0xFFu);
        }
        physical.push_back(slot);
    }
    return physical;
}

bool decodePhysicalSlots(const std::vector<SlotBytes>& physicalSlots,
                         uint8_t expectedChecksum,
                         std::u16string& out,
                         bool* checksumOk) {
    out.clear();
    if (physicalSlots.empty()) return false;

    struct OrderedSlot {
        uint8_t sequence;
        const SlotBytes* slot;
    };
    std::vector<OrderedSlot> ordered;
    ordered.reserve(physicalSlots.size());
    uint8_t maxSequence = 0;
    bool lastMarkerOnMax = false;
    for (const SlotBytes& slot : physicalSlots) {
        const uint8_t sequence = slot[0];
        if (sequence == SLOT_DELETED) return false;
        if (slot[11] != ATTR_LONG_NAME) return false;
        const uint8_t low = static_cast<uint8_t>(sequence & 0x1Fu);
        if (low == 0) return false;
        ordered.push_back({sequence, &slot});
        if (low > maxSequence) maxSequence = low;
        if ((sequence & LFN_SEQ_LAST) != 0 && low == physicalSlots.size()) {
            lastMarkerOnMax = true;
        }
    }
    if (maxSequence != physicalSlots.size() || !lastMarkerOnMax) return false;

    std::sort(ordered.begin(), ordered.end(),
              [](const OrderedSlot& a, const OrderedSlot& b) {
                  return (a.sequence & 0x1Fu) < (b.sequence & 0x1Fu);
              });
    for (size_t i = 0; i < ordered.size(); ++i) {
        if (static_cast<uint8_t>(ordered[i].sequence & 0x1Fu) != static_cast<uint8_t>(i + 1)) {
            return false;
        }
    }

    const uint8_t storedChecksum = ordered.back().slot->at(13);
    if (checksumOk != nullptr) {
        *checksumOk = (storedChecksum == expectedChecksum);
    }
    // All slots carry the same checksum; mismatches are reported via checksumOk.
    (void)storedChecksum;

    std::u16string units;
    units.reserve(ordered.size() * 13u);
    for (const OrderedSlot& item : ordered) {
        const std::array<uint16_t, 13> chars = extractSlotChars(*item.slot);
        for (uint16_t c : chars) units.push_back(static_cast<char16_t>(c));
    }
    const size_t nul = units.find(static_cast<char16_t>(0x0000));
    if (nul != std::u16string::npos) {
        units.resize(nul);
    } else {
        while (!units.empty() && units.back() == char16_t(0xFFFF)) units.pop_back();
    }
    out = std::move(units);
    return true;
}

}  // namespace fat32::lfn
