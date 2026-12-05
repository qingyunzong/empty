#include "lto_archive/archive.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
#include <utility>

namespace lto_archive {

namespace {

Bytes bytesFromStringView(std::string_view data) {
    Bytes result;
    result.reserve(data.size());
    const auto* begin = reinterpret_cast<const std::uint8_t*>(data.data());
    result.insert(result.end(), begin, begin + data.size());
    return result;
}

std::uint64_t addChecked(std::uint64_t left, std::uint64_t right) {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) {
        throw FormatError("file extent range overflows uint64");
    }
    return left + right;
}

const FileEntry* findFile(const IndexRecord& record, const std::string& name) {
    for (const FileEntry& file : record.files) {
        if (file.name == name) {
            return &file;
        }
    }
    return nullptr;
}

Bytes readFileFromRecord(const TapePartition& data,
                         const IndexRecord& record,
                         const std::string& name) {
    const FileEntry* file = findFile(record, name);
    if (file == nullptr) {
        throw NotFoundError("file not found in requested generation: " + name);
    }

    Bytes result(static_cast<std::size_t>(file->size), 0);
    for (const Extent& extent : file->extents) {
        const Bytes payload =
            data.readContiguous(extent.start_block, extent.byte_offset, extent.byte_count);
        const std::uint64_t extentEnd = addChecked(extent.file_offset, extent.byte_count);
        const std::uint64_t copyStart = std::max<std::uint64_t>(extent.file_offset, 0);
        const std::uint64_t copyEnd = std::min(extentEnd, file->size);
        if (copyStart >= copyEnd) {
            continue;
        }
        const std::uint64_t sourceOffset = copyStart - extent.file_offset;
        const std::uint64_t copyLength = copyEnd - copyStart;
        std::memcpy(result.data() + static_cast<std::size_t>(copyStart),
                    payload.data() + static_cast<std::size_t>(sourceOffset),
                    static_cast<std::size_t>(copyLength));
    }
    return result;
}

struct LedgerExtent {
    std::uint64_t start_block;
    std::uint64_t file_id;
    std::string name;
    Extent extent;
};

struct SweepEvent {
    std::uint64_t position;
    int delta;
    std::size_t extent_index;
};

ReclaimReport computeReclaim(const std::vector<IndexRecord>& chainPrefix,
                             std::uint64_t generation) {
    ReclaimReport report;
    report.generation = generation;

    std::map<std::uint64_t, LedgerExtent> ledger;
    for (const IndexRecord& record : chainPrefix) {
        for (const FileEntry& file : record.files) {
            for (const Extent& extent : file.extents) {
                if (extent.byte_count == 0) {
                    continue;
                }
                ledger.emplace(extent.start_block,
                               LedgerExtent{extent.start_block, file.file_id,
                                            file.name, extent});
            }
        }
    }

    std::uint64_t totalBytes = 0;
    for (const auto& entry : ledger) {
        totalBytes = addChecked(totalBytes, entry.second.extent.byte_count);
    }
    report.total_data_bytes = totalBytes;
    report.extent_count = static_cast<std::uint64_t>(ledger.size());

    const IndexRecord& target = chainPrefix.back();
    std::set<std::uint64_t> activeStartBlocks;
    std::uint64_t deadBytes = 0;
    std::uint64_t deadExtentCount = 0;

    for (const FileEntry& file : target.files) {
        const std::size_t extentCount = file.extents.size();
        std::vector<std::uint64_t> liveBytes(extentCount, 0);
        std::vector<std::uint64_t> coordinates;
        std::vector<SweepEvent> events;
        coordinates.reserve(2 * extentCount + 2);
        events.reserve(2 * extentCount);
        coordinates.push_back(0);
        coordinates.push_back(file.size);

        for (std::size_t index = 0; index < extentCount; ++index) {
            const Extent& extent = file.extents[index];
            activeStartBlocks.insert(extent.start_block);

            const std::uint64_t extentEnd =
                addChecked(extent.file_offset, extent.byte_count);
            const std::uint64_t clippedStart =
                std::max(extent.file_offset, std::uint64_t{0});
            const std::uint64_t clippedEnd = std::min(extentEnd, file.size);
            if (clippedStart < clippedEnd) {
                coordinates.push_back(clippedStart);
                coordinates.push_back(clippedEnd);
                events.push_back(SweepEvent{clippedStart, +1, index});
                events.push_back(SweepEvent{clippedEnd, -1, index});
            }
        }

        std::sort(coordinates.begin(), coordinates.end());
        coordinates.erase(std::unique(coordinates.begin(), coordinates.end()),
                          coordinates.end());
        std::sort(events.begin(), events.end(),
                  [](const SweepEvent& left, const SweepEvent& right) {
                      return left.position < right.position;
                  });

        std::set<std::size_t> activeExtents;
        std::size_t eventIndex = 0;
        for (std::size_t coordinateIndex = 0;
             coordinateIndex < coordinates.size(); ++coordinateIndex) {
            const std::uint64_t coordinate = coordinates[coordinateIndex];
            while (eventIndex < events.size() && events[eventIndex].position <= coordinate) {
                const SweepEvent& event = events[eventIndex];
                if (event.delta > 0) {
                    activeExtents.insert(event.extent_index);
                } else {
                    activeExtents.erase(event.extent_index);
                }
                ++eventIndex;
            }

            if (coordinateIndex + 1 < coordinates.size()) {
                const std::uint64_t segmentLength =
                    coordinates[coordinateIndex + 1] - coordinate;
                if (!activeExtents.empty()) {
                    const std::size_t newest = *activeExtents.rbegin();
                    liveBytes[newest] = addChecked(liveBytes[newest], segmentLength);
                }
            }
        }

        for (std::size_t index = 0; index < extentCount; ++index) {
            const std::uint64_t count = file.extents[index].byte_count;
            const std::uint64_t live = std::min(liveBytes[index], count);
            const std::uint64_t dead = count - live;
            deadBytes = addChecked(deadBytes, dead);
            if (dead > 0) {
                ++deadExtentCount;
            }
        }
    }

    for (const auto& entry : ledger) {
        if (activeStartBlocks.find(entry.first) == activeStartBlocks.end()) {
            deadBytes = addChecked(deadBytes, entry.second.extent.byte_count);
            ++deadExtentCount;
        }
    }

    report.dead_data_bytes = std::min(deadBytes, totalBytes);
    report.live_data_bytes = totalBytes - report.dead_data_bytes;
    report.dead_extent_count = deadExtentCount;
    return report;
}

} // namespace

GenerationView::GenerationView(const TapePartition& data,
                               IndexRecord record,
                               std::vector<IndexRecord> chainPrefix)
    : data_(data),
      record_(std::move(record)),
      chain_prefix_(std::move(chainPrefix)) {}

std::uint64_t GenerationView::generation() const {
    return record_.generation;
}

const IndexRecord& GenerationView::index() const {
    return record_;
}

std::vector<std::string> GenerationView::listFiles() const {
    std::vector<std::string> names;
    names.reserve(record_.files.size());
    for (const FileEntry& file : record_.files) {
        names.push_back(file.name);
    }
    return names;
}

bool GenerationView::hasFile(const std::string& name) const {
    return findFile(record_, name) != nullptr;
}

FileInfo GenerationView::fileInfo(const std::string& name) const {
    const FileEntry* file = findFile(record_, name);
    if (file == nullptr) {
        throw NotFoundError("file not found in requested generation: " + name);
    }
    return FileInfo{file->file_id, file->name, file->size,
                    file->updated_generation,
                    static_cast<std::uint64_t>(file->extents.size())};
}

Bytes GenerationView::readFile(const std::string& name) const {
    return readFileFromRecord(data_, record_, name);
}

std::string GenerationView::readFileString(const std::string& name) const {
    const Bytes bytes = readFile(name);
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

ReclaimReport GenerationView::reclaimReport() const {
    return computeReclaim(chain_prefix_, record_.generation);
}

ArchiveEngine::ArchiveEngine(TapeMedia& media, ArchiveConfig config)
    : media_(media), config_(config) {
    mount();
}

ArchiveEngine::ArchiveEngine(std::unique_ptr<TapeMedia> media, ArchiveConfig config)
    : owned_media_(std::move(media)),
      media_(*owned_media_),
      config_(config) {
    mount();
}

std::unique_ptr<ArchiveEngine> ArchiveEngine::openOrCreate(
    const std::filesystem::path& directory, ArchiveConfig config) {
    auto media = TapeMedia::createFileMedia(directory, config.block_size);
    return std::make_unique<ArchiveEngine>(std::move(media), config);
}

const MountReport& ArchiveEngine::mountReport() const {
    return mount_report_;
}

std::uint64_t ArchiveEngine::currentGeneration() const {
    return current_index_.generation;
}

std::vector<std::uint64_t> ArchiveEngine::generationChain() const {
    std::vector<std::uint64_t> generations;
    generations.reserve(generation_chain_.size());
    for (const IndexRecord& record : generation_chain_) {
        generations.push_back(record.generation);
    }
    return generations;
}

TapeMedia& ArchiveEngine::media() const {
    return media_;
}

std::vector<std::string> ArchiveEngine::listFiles() const {
    std::vector<std::string> names;
    names.reserve(active_files_.size());
    for (const auto& entry : active_files_) {
        names.push_back(entry.first);
    }
    return names;
}

bool ArchiveEngine::hasFile(const std::string& name) const {
    return active_files_.find(name) != active_files_.end();
}

FileInfo ArchiveEngine::fileInfo(const std::string& name) const {
    const auto it = active_files_.find(name);
    if (it == active_files_.end()) {
        throw NotFoundError("file not found in current generation: " + name);
    }
    const FileEntry& file = it->second;
    return FileInfo{file.file_id, file.name, file.size,
                    file.updated_generation,
                    static_cast<std::uint64_t>(file.extents.size())};
}

Bytes ArchiveEngine::readFile(const std::string& name) const {
    return openGeneration(current_index_.generation)->readFile(name);
}

std::string ArchiveEngine::readFileString(const std::string& name) const {
    const Bytes bytes = readFile(name);
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void ArchiveEngine::writeFile(const std::string& name, const Bytes& data) {
    if (name.empty()) {
        throw TapeError("file name must not be empty");
    }

    FileEntry entry;
    const auto existing = active_files_.find(name);
    if (existing == active_files_.end()) {
        entry.file_id = next_file_id_++;
        entry.name = name;
        entry.created_generation = current_index_.generation + 1;
    } else {
        entry = existing->second;
    }

    entry.updated_generation = current_index_.generation + 1;
    if (!data.empty()) {
        entry.extents.push_back(appendDataExtent(0, data));
    }
    entry.size = static_cast<std::uint64_t>(data.size());
    active_files_[name] = std::move(entry);
    commitCurrent();
}

void ArchiveEngine::writeFile(const std::string& name, std::string_view data) {
    const Bytes bytes = bytesFromStringView(data);
    writeFile(name, bytes);
}

void ArchiveEngine::appendFile(const std::string& name, const Bytes& data) {
    std::uint64_t offset = 0;
    const auto existing = active_files_.find(name);
    if (existing != active_files_.end()) {
        offset = existing->second.size;
    }
    writeAt(name, offset, data);
}

void ArchiveEngine::appendFile(const std::string& name, std::string_view data) {
    const Bytes bytes = bytesFromStringView(data);
    appendFile(name, bytes);
}

void ArchiveEngine::writeAt(const std::string& name,
                            std::uint64_t offset,
                            const Bytes& data) {
    if (name.empty()) {
        throw TapeError("file name must not be empty");
    }
    if (!data.empty()) {
        addChecked(offset, static_cast<std::uint64_t>(data.size()));
    }

    FileEntry entry;
    const auto existing = active_files_.find(name);
    if (existing == active_files_.end()) {
        entry.file_id = next_file_id_++;
        entry.name = name;
        entry.created_generation = current_index_.generation + 1;
    } else {
        entry = existing->second;
    }

    entry.updated_generation = current_index_.generation + 1;
    if (!data.empty()) {
        entry.extents.push_back(appendDataExtent(offset, data));
    }
    if (!data.empty()) {
        entry.size = std::max(entry.size,
                             addChecked(offset, static_cast<std::uint64_t>(data.size())));
    }
    active_files_[name] = std::move(entry);
    commitCurrent();
}

void ArchiveEngine::writeAt(const std::string& name,
                            std::uint64_t offset,
                            std::string_view data) {
    const Bytes bytes = bytesFromStringView(data);
    writeAt(name, offset, bytes);
}

void ArchiveEngine::deleteFile(const std::string& name) {
    if (active_files_.erase(name) == 0) {
        throw NotFoundError("cannot delete missing file: " + name);
    }
    commitCurrent();
}

std::unique_ptr<GenerationView> ArchiveEngine::openGeneration(
    std::uint64_t generation) const {
    const auto target = records_by_generation_.find(generation);
    if (target == records_by_generation_.end()) {
        throw GenerationError("requested historical generation does not exist");
    }

    std::vector<IndexRecord> reversePrefix;
    std::set<std::uint64_t> visited;
    const IndexRecord* cursor = &target->second;
    while (cursor != nullptr) {
        if (!visited.insert(cursor->generation).second) {
            throw FormatError("backpointer chain contains a cycle");
        }
        reversePrefix.push_back(*cursor);
        if (cursor->backpointer == 0) {
            break;
        }
        const auto selfEntry = generation_by_self_.find(cursor->backpointer);
        if (selfEntry == generation_by_self_.end()) {
            throw FormatError("backpointer points to a missing index block");
        }
        const auto generationEntry = records_by_generation_.find(selfEntry->second);
        if (generationEntry == records_by_generation_.end()) {
            throw FormatError("backpointer generation is not indexed");
        }
        cursor = &generationEntry->second;
    }

    std::reverse(reversePrefix.begin(), reversePrefix.end());
    IndexRecord targetCopy = reversePrefix.back();
    return std::make_unique<GenerationView>(media_.data,
                                           std::move(targetCopy),
                                           std::move(reversePrefix));
}

ReclaimReport ArchiveEngine::reclaimReport() const {
    return openGeneration(current_index_.generation)->reclaimReport();
}

Extent ArchiveEngine::appendDataExtent(std::uint64_t fileOffset, const Bytes& data) {
    Extent extent;
    extent.file_offset = fileOffset;
    extent.start_block = media_.data.blockCount();
    extent.byte_offset = 0;
    extent.byte_count = static_cast<std::uint64_t>(data.size());
    media_.data.appendAlignedPayload(data);
    return extent;
}

void ArchiveEngine::writeCommitRecord(IndexRecord& record) {
    record.self_pointer = media_.data.blockCount();
    const Bytes wire = encodeIndex(record);
    media_.data.appendAlignedPayload(wire);
    media_.data.appendFilemark();
    media_.data.sync();
    media_.index.writeAlignedPayload(wire);
}

void ArchiveEngine::commitCurrent() {
    media_.data.appendFilemark();

    IndexRecord next;
    next.format_version = kWireFormatVersion;
    next.generation = current_index_.generation + 1;
    next.backpointer = current_index_.self_pointer;
    next.files.reserve(active_files_.size());
    for (const auto& entry : active_files_) {
        next.files.push_back(entry.second);
    }

    writeCommitRecord(next);

    current_index_ = std::move(next);
    generation_chain_.push_back(current_index_);
    records_by_generation_[current_index_.generation] = current_index_;
    generation_by_self_[current_index_.self_pointer] = current_index_.generation;
    mount_report_.latest_generation = current_index_.generation;
}

void ArchiveEngine::createGenesis() {
    media_.data.appendFilemark();

    IndexRecord genesis;
    genesis.format_version = kWireFormatVersion;
    genesis.generation = 1;
    genesis.self_pointer = 0;
    genesis.backpointer = 0;
    writeCommitRecord(genesis);

    current_index_ = std::move(genesis);
    generation_chain_.push_back(current_index_);
    records_by_generation_[1] = current_index_;
    generation_by_self_[current_index_.self_pointer] = current_index_.generation;
    mount_report_.latest_generation = 1;
    mount_report_.index_generation = 1;
    rebuildCatalog();
}

void ArchiveEngine::publishChain(std::vector<IndexRecord> chain) {
    generation_chain_ = std::move(chain);
    records_by_generation_.clear();
    generation_by_self_.clear();
    mount_report_.generations.clear();
    for (const IndexRecord& record : generation_chain_) {
        records_by_generation_[record.generation] = record;
        generation_by_self_[record.self_pointer] = record.generation;
        mount_report_.generations.push_back(record.generation);
    }
    current_index_ = generation_chain_.back();
    mount_report_.latest_generation = current_index_.generation;
    rebuildCatalog();
}

void ArchiveEngine::rebuildCatalog() {
    active_files_.clear();
    next_file_id_ = 1;
    for (const FileEntry& file : current_index_.files) {
        active_files_[file.name] = file;
        next_file_id_ = std::max(next_file_id_, file.file_id + 1);
    }
}

void ArchiveEngine::mount() {
    mount_report_ = MountReport{};
    std::vector<ScannedIndex> scanned = scanDataIndexes(media_.data);
    mount_report_.scanned_index_blocks = static_cast<std::uint64_t>(scanned.size());

    if (scanned.empty()) {
        const std::uint64_t beforeBlocks = media_.data.blockCount();
        media_.data.truncateToBlocks(0);
        mount_report_.truncated_blocks = beforeBlocks;
        mount_report_.orphan_truncated = beforeBlocks > 0;
        createGenesis();
        return;
    }

    const ScannedIndex* latest = &scanned.front();
    for (const ScannedIndex& candidate : scanned) {
        if (candidate.record.generation > latest->record.generation ||
            (candidate.record.generation == latest->record.generation &&
             candidate.record.self_pointer > latest->record.self_pointer)) {
            latest = &candidate;
        }
    }

    std::map<std::uint64_t, const ScannedIndex*> scanned_by_self;
    for (const ScannedIndex& candidate : scanned) {
        scanned_by_self[candidate.record.self_pointer] = &candidate;
    }

    std::vector<IndexRecord> reverseChain;
    std::set<std::uint64_t> visitedSelf;
    const ScannedIndex* cursor = latest;
    while (cursor != nullptr) {
        if (!visitedSelf.insert(cursor->record.self_pointer).second) {
            throw FormatError("data index backpointer chain contains a cycle");
        }
        reverseChain.push_back(cursor->record);
        if (cursor->record.backpointer == 0) {
            break;
        }
        const auto predecessor = scanned_by_self.find(cursor->record.backpointer);
        if (predecessor == scanned_by_self.end()) {
            throw FormatError("data index backpointer is missing");
        }
        cursor = predecessor->second;
    }
    std::reverse(reverseChain.begin(), reverseChain.end());
    for (std::size_t i = 1; i < reverseChain.size(); ++i) {
        if (reverseChain[i].generation <= reverseChain[i - 1].generation) {
            throw FormatError("index generations are not strictly increasing");
        }
        if (reverseChain[i].backpointer != reverseChain[i - 1].self_pointer) {
            throw FormatError("index backpointer chain is inconsistent");
        }
    }

    const std::uint64_t indexEnd =
        addChecked(latest->record.self_pointer, latest->block_span);
    std::uint64_t committedBoundary = indexEnd;
    if (media_.data.isFilemarkBlock(committedBoundary)) {
        committedBoundary += 1;
    }

    const std::uint64_t beforeRepair = media_.data.blockCount();
    if (committedBoundary > beforeRepair) {
        throw FormatError("latest data index extends beyond the data partition");
    }
    if (committedBoundary < beforeRepair) {
        media_.data.truncateToBlocks(committedBoundary);
        mount_report_.orphan_truncated = true;
        mount_report_.truncated_blocks = beforeRepair - committedBoundary;
    }

    std::optional<ScannedIndex> indexSnapshot = readIndexAt(media_.index.store(), 0);
    if (indexSnapshot.has_value()) {
        mount_report_.index_generation = indexSnapshot->record.generation;
    }

    const bool indexMatches =
        indexSnapshot.has_value() &&
        indexSnapshot->record.generation == latest->record.generation &&
        indexSnapshot->record.self_pointer == latest->record.self_pointer &&
        indexSnapshot->record.backpointer == latest->record.backpointer;

    if (!indexMatches) {
        if (!config_.repair_on_mount) {
            throw FormatError("index partition is behind or corrupt and repair is disabled");
        }
        media_.index.writeAlignedPayload(encodeIndex(latest->record));
        mount_report_.index_recovered = true;
    }

    publishChain(std::move(reverseChain));
}

} // namespace lto_archive
