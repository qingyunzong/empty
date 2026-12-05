#include "dm_integrity/integrity_device.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include "dm_integrity/util.hpp"

namespace dm_integrity {

std::string CorruptionEvent::diff_hex() const {
    std::string result;
    for (uint32_t index : differing_tag_bytes) {
        if (!result.empty()) {
            result.push_back(' ');
        }
        result += std::to_string(index);
        result.push_back(':');
        result += hex_encode(stored_tag.data() + index, 1);
        result += "->";
        result += hex_encode(computed_tag.data() + index, 1);
    }
    return result;
}

IntegrityDevice::IntegrityDevice(std::shared_ptr<IBlockDevice> device, LayoutGeometry geometry,
                                 std::unique_ptr<ITagCalculator> tags)
    : device_(std::move(device)), geometry_(std::move(geometry)), tags_(std::move(tags)) {
    journal_ = std::make_unique<JournalRing>(device_, geometry_, tags_->tag_size(),
                                             geometry_.config.initial_commit_id);
}

std::unique_ptr<IntegrityDevice> IntegrityDevice::format(
        std::shared_ptr<IBlockDevice> device, const LayoutConfig& config,
        std::unique_ptr<ITagCalculator> tags, std::string& error) {
    if (!device) {
        error = "null block device";
        return nullptr;
    }
    if (!tags) {
        error = "null tag calculator";
        return nullptr;
    }
    if (tags->tag_size() != config.tag_size) {
        error = "tag calculator size does not match LayoutConfig.tag_size";
        return nullptr;
    }

    LayoutGeometry geometry;
    if (!build_layout_geometry(config, device->sector_count(), geometry, error)) {
        return nullptr;
    }

    auto instance = std::unique_ptr<IntegrityDevice>(
        new IntegrityDevice(device, geometry, std::move(tags)));

    if (!write_superblock(*device, geometry, error)) {
        return nullptr;
    }

    // Initialise every journal slot to a known all-zero (Empty) image.
    const std::vector<uint8_t> zero_slot(static_cast<size_t>(geometry.journal_slot_bytes()), 0);
    for (uint32_t slot = 0; slot < geometry.journal_slot_count(); ++slot) {
        if (!write_byte_range(*device, geometry.journal_slot_byte_offset(slot),
                              zero_slot.data(), zero_slot.size())) {
            error = "journal region initialisation failed";
            return nullptr;
        }
    }

    // Zero the packed tag tables of all interleave sections so stale metadata
    // from a previous format cannot be mistaken for valid tags.
    const std::vector<uint8_t> zero_metadata(
        static_cast<size_t>(geometry.metadata_sectors) * geometry.config.sector_size, 0);
    for (uint64_t section = 0; section < geometry.interleave_count; ++section) {
        const uint64_t metadata_byte_base =
            geometry.section_metadata_base_sector(section) *
            static_cast<uint64_t>(geometry.config.sector_size);
        if (!write_byte_range(*device, metadata_byte_base, zero_metadata.data(),
                              zero_metadata.size())) {
            error = "tag metadata initialisation failed";
            return nullptr;
        }
    }

    device->flush();
    return instance;
}

std::unique_ptr<IntegrityDevice> IntegrityDevice::open(
        std::shared_ptr<IBlockDevice> device, std::unique_ptr<ITagCalculator> tags,
        RecoveryReport& recovery, std::string& error) {
    if (!device) {
        error = "null block device";
        return nullptr;
    }
    if (!tags) {
        error = "null tag calculator";
        return nullptr;
    }

    LayoutConfig config;
    LayoutGeometry geometry;
    if (!read_superblock(*device, config, geometry, error)) {
        return nullptr;
    }
    if (tags->tag_size() != config.tag_size) {
        error = "tag calculator size does not match formatted tag size";
        return nullptr;
    }

    auto instance = std::unique_ptr<IntegrityDevice>(
        new IntegrityDevice(device, geometry, std::move(tags)));

    recovery = instance->journal_->recover(
        [&instance, &error](const JournalEntry& entry) {
            return instance->apply_entry(entry, error);
        },
        /*only_uncheckpointed=*/true);
    if (!recovery.ok) {
        error = recovery.error;
        return nullptr;
    }
    device->flush();
    return instance;
}

bool IntegrityDevice::apply_entry(const JournalEntry& entry, std::string& error) {
    if (entry.data.size() != static_cast<size_t>(sector_size())) {
        error = "replayed entry data size mismatch";
        return false;
    }
    if (entry.tag.size() != static_cast<size_t>(tag_size())) {
        error = "replayed entry tag size mismatch";
        return false;
    }
    if (!geometry_.logical_range_valid(entry.logical_sector, 1)) {
        error = "replayed logical sector out of range";
        return false;
    }

    const uint64_t data_sector = geometry_.data_physical_sector(entry.logical_sector);
    if (!device_->write_sector(data_sector, entry.data.data())) {
        error = "data sector checkpoint write failed";
        return false;
    }

    const uint64_t tag_offset = geometry_.tag_byte_offset(entry.logical_sector);
    if (!write_byte_range(*device_, tag_offset, entry.tag.data(), entry.tag.size())) {
        error = "tag checkpoint write failed";
        return false;
    }
    return true;
}

WriteReport IntegrityDevice::write_sectors(uint64_t lba, const uint8_t* data,
                                            size_t byte_count) {
    WriteReport report;
    const uint32_t sector_size = this->sector_size();

    if (data == nullptr || byte_count == 0 || (byte_count % sector_size) != 0) {
        report.error = "byte_count must be a positive multiple of the sector size";
        return report;
    }
    const size_t count_size = byte_count / static_cast<size_t>(sector_size);
    if (count_size > geometry_.config.max_batch_sectors || count_size > UINT32_MAX) {
        report.error = "write batch exceeds max_batch_sectors";
        return report;
    }
    const uint32_t count = static_cast<uint32_t>(count_size);
    if (!geometry_.logical_range_valid(lba, count)) {
        report.error = "write range outside the logical address space";
        return report;
    }

    std::vector<JournalEntry> entries;
    entries.reserve(count);
    for (uint32_t index = 0; index < count; ++index) {
        const uint8_t* sector_data =
            data + static_cast<size_t>(index) * static_cast<size_t>(sector_size);
        JournalEntry entry;
        entry.logical_sector = lba + static_cast<uint64_t>(index);
        entry.tag = tags_->compute_vector(sector_data, sector_size);
        entry.data.assign(sector_data, sector_data + sector_size);
        entries.push_back(std::move(entry));
    }

    // Phase 1: write data+tags into the journal segment and commit it with a
    // checksummed commit header (the commit point).
    CommitOutcome commit = journal_->commit(entries);
    if (!commit.ok) {
        report.error = "journal commit failed: " + commit.error;
        return report;
    }

    // Phase 2: atomic checkpoint of the committed segment into the interleaved
    // data and tag areas.
    for (const JournalEntry& entry : entries) {
        std::string apply_error;
        if (!apply_entry(entry, apply_error)) {
            report.commit_id = commit.commit_id;
            report.error = "checkpoint failed: " + apply_error +
                           " (commit " + to_string_u64(commit.commit_id) +
                           " remains journaled and will replay)";
            return report;
        }
    }
    if (!device_->flush()) {
        report.commit_id = commit.commit_id;
        report.error = "backing device flush failed after checkpoint";
        return report;
    }

    // Phase 3: mark the slot checkpointed so later recovery skips it. A
    // failure here is safe: replay of the segment is idempotent.
    std::string mark_error;
    if (!journal_->mark_checkpointed(commit.slot, commit.commit_id, mark_error)) {
        report.commit_id = commit.commit_id;
        report.error = "checkpoint marker update failed: " + mark_error;
        return report;
    }

    report.ok = true;
    report.commit_id = commit.commit_id;
    report.sectors_written = count;
    return report;
}

bool IntegrityDevice::read_stored_tag(uint64_t lba, std::vector<uint8_t>& tag) const {
    if (!geometry_.logical_range_valid(lba, 1)) {
        return false;
    }
    tag.assign(static_cast<size_t>(tag_size()), 0);
    return read_byte_range(*device_, geometry_.tag_byte_offset(lba), tag.data(), tag.size());
}

std::vector<uint8_t> IntegrityDevice::compute_tag(const uint8_t* sector_data) const {
    return tags_->compute_vector(sector_data, sector_size());
}

void IntegrityDevice::collect_event(uint64_t lba, const std::vector<uint8_t>& stored_tag,
                                    const std::vector<uint8_t>& computed_tag,
                                    ReadReport& report) const {
    CorruptionEvent event;
    event.logical_sector = lba;
    event.stored_tag = stored_tag;
    event.computed_tag = computed_tag;
    for (uint32_t index = 0; index < tag_size(); ++index) {
        if (stored_tag[static_cast<size_t>(index)] != computed_tag[static_cast<size_t>(index)]) {
            event.differing_tag_bytes.push_back(index);
        }
    }
    report.corruptions.push_back(std::move(event));
}

ReadReport IntegrityDevice::verify_range(uint64_t lba, uint32_t count,
                                         std::vector<uint8_t>* data_out) const {
    ReadReport report;
    const uint32_t sector_size = this->sector_size();
    const uint32_t tag_size_value = tag_size();

    if (count == 0 || !geometry_.logical_range_valid(lba, count)) {
        report.status = ReadStatus::InvalidArgument;
        report.error = "read range outside the logical address space";
        return report;
    }

    if (data_out != nullptr) {
        data_out->assign(static_cast<size_t>(count) * static_cast<size_t>(sector_size), 0);
    }

    std::vector<uint8_t> sector_buffer(static_cast<size_t>(sector_size));
    std::vector<uint8_t> stored_tag(static_cast<size_t>(tag_size_value));

    for (uint32_t index = 0; index < count; ++index) {
        const uint64_t logical_sector = lba + static_cast<uint64_t>(index);
        const uint64_t physical_sector = geometry_.data_physical_sector(logical_sector);

        if (!device_->read_sector(physical_sector, sector_buffer.data())) {
            report.status = ReadStatus::IoError;
            report.error = "physical data sector read failed at logical " +
                           to_string_u64(logical_sector);
            return report;
        }
        if (data_out != nullptr) {
            std::memcpy(data_out->data() +
                            static_cast<size_t>(index) * static_cast<size_t>(sector_size),
                        sector_buffer.data(), sector_size);
        }

        const uint64_t tag_offset = geometry_.tag_byte_offset(logical_sector);
        if (!read_byte_range(*device_, tag_offset, stored_tag.data(), stored_tag.size())) {
            report.status = ReadStatus::IoError;
            report.error = "tag read failed at logical " + to_string_u64(logical_sector);
            return report;
        }

        std::vector<uint8_t> computed_tag = tags_->compute_vector(sector_buffer.data(), sector_size);
        ++report.sectors_checked;

        if (stored_tag != computed_tag) {
            collect_event(logical_sector, stored_tag, computed_tag, report);
        }
    }

    if (!report.corruptions.empty()) {
        report.status = ReadStatus::Corruption;
    }
    return report;
}

ReadReport IntegrityDevice::read_sectors(uint64_t lba, uint32_t count,
                                         std::vector<uint8_t>& data_out) const {
    return verify_range(lba, count, &data_out);
}

ReadReport IntegrityDevice::verify_all(std::vector<CorruptionEvent>& events) const {
    events.clear();
    ReadReport aggregate;
    aggregate.status = ReadStatus::Ok;

    constexpr uint32_t kChunkSectors = 256;
    uint64_t position = 0;
    while (position < geometry_.logical_sector_count) {
        const uint64_t remaining = geometry_.logical_sector_count - position;
        const uint32_t count =
            static_cast<uint32_t>(std::min<uint64_t>(kChunkSectors, remaining));
        ReadReport chunk = verify_range(position, count, nullptr);
        aggregate.sectors_checked += chunk.sectors_checked;
        for (CorruptionEvent& event : chunk.corruptions) {
            aggregate.corruptions.push_back(std::move(event));
        }
        if (chunk.status == ReadStatus::IoError ||
            chunk.status == ReadStatus::InvalidArgument) {
            aggregate.status = chunk.status;
            aggregate.error = chunk.error;
            return aggregate;
        }
        position += static_cast<uint64_t>(count);
    }

    events = aggregate.corruptions;
    if (!aggregate.corruptions.empty()) {
        aggregate.status = ReadStatus::Corruption;
    }
    return aggregate;
}

}  // namespace dm_integrity
