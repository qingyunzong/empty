#pragma once

#include "coda/cml_codec.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace coda {

using CmlFormatError = codec::CmlFormatError;

class CmlJournal {
public:
    explicit CmlJournal(std::filesystem::path path) : path_(std::move(path)) {
        const bool existed = std::filesystem::exists(path_);
        std::vector<CmlRecord> existing;
        if (existed) {
            existing = recover(path_);
            next_sequence_ = existing.size() + 1U;
        } else {
            std::filesystem::create_directories(path_.parent_path());
            std::ofstream creator(path_, std::ios::binary | std::ios::out | std::ios::trunc);
            if (!creator) {
                throw CmlFormatError("unable to create CML journal: " + path_.string());
            }
            creator.write(codec::kMagic.data(), static_cast<std::streamsize>(codec::kMagic.size()));
            creator.flush();
            if (!creator.good()) {
                throw CmlFormatError("unable to write CML magic: " + path_.string());
            }
            creator.close();
        }

        output_.open(path_, std::ios::binary | std::ios::app);
        if (!output_) {
            throw CmlFormatError("unable to open CML journal for append: " + path_.string());
        }
        record_count_ = existing.size();
    }

    ~CmlJournal() {
        close();
    }

    CmlJournal(const CmlJournal&) = delete;
    CmlJournal& operator=(const CmlJournal&) = delete;

    std::uint64_t append(CmlRecord record) {
        if (!output_.is_open()) {
            throw CmlFormatError("CML journal is closed");
        }
        record.sequence = next_sequence_;
        const std::vector<std::uint8_t> frame = codec::encodeFrame(record);
        output_.write(reinterpret_cast<const char*>(frame.data()),
                      static_cast<std::streamsize>(frame.size()));
        if (!output_.good()) {
            throw CmlFormatError("failed to append CML record: " + path_.string());
        }
        output_.flush();
        if (!output_.good()) {
            throw CmlFormatError("failed to flush CML record: " + path_.string());
        }
        ++next_sequence_;
        ++record_count_;
        return record.sequence;
    }

    void flush() {
        if (output_.is_open()) {
            output_.flush();
            if (!output_.good()) {
                throw CmlFormatError("failed to flush CML journal: " + path_.string());
            }
        }
    }

    void close() {
        if (output_.is_open()) {
            output_.flush();
            output_.close();
        }
    }

    const std::filesystem::path& path() const {
        return path_;
    }

    std::uint64_t recordCount() const {
        return record_count_;
    }

    static std::vector<CmlRecord> recover(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            throw CmlFormatError("unable to open CML journal for recovery: " + path.string());
        }

        char magicBuffer[16] = {};
        input.read(magicBuffer, static_cast<std::streamsize>(codec::kMagic.size()));
        if (input.gcount() != static_cast<std::streamsize>(codec::kMagic.size()) ||
            std::string_view(magicBuffer, static_cast<std::size_t>(input.gcount())) != codec::kMagic) {
            throw CmlFormatError("invalid CML journal magic: " + path.string());
        }

        std::vector<CmlRecord> records;
        while (true) {
            codec::FrameReadResult frame = codec::readFrame(input);
            if (frame.status == codec::FrameReadStatus::EndOfFile) {
                break;
            }
            if (frame.status != codec::FrameReadStatus::Ok) {
                break;
            }
            try {
                records.push_back(codec::decodeRecord(frame.payload));
            } catch (const CmlFormatError&) {
                break;
            }
        }
        return records;
    }

private:
    std::filesystem::path path_;
    std::ofstream output_;
    std::uint64_t next_sequence_ = 1U;
    std::uint64_t record_count_ = 0;
};

} // namespace coda
