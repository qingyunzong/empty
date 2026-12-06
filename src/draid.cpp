#include "draid/draid.hpp"

#include <algorithm>
#include <cstring>
#include <exception>
#include <map>
#include <utility>

namespace draid {

namespace {

std::uint64_t splitmix64(std::uint64_t& state) noexcept {
    state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t value = state;
    value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31U);
}

std::uint32_t modulo_subtract(std::uint32_t value, std::uint32_t subtract,
                              std::uint32_t modulus) noexcept {
    return static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(value) + modulus - subtract) % modulus);
}

Role role_for_slot(const Config& config, std::uint32_t slot) noexcept {
    if (slot < config.data_columns) {
        return Role::Data;
    }
    if (slot < config.data_columns + config.parity_columns) {
        return Role::Parity;
    }
    return Role::Spare;
}

} // namespace

Config normalize_config(Config config) {
    if (config.data_columns == 0U) {
        throw DraidError("dRAID data_columns must be positive");
    }
    if (config.parity_columns < 1U || config.parity_columns > 3U) {
        throw DraidError("RAIDZ-P supports parity_columns in [1, 3]");
    }
    if (config.chunk_bytes == 0U) {
        throw DraidError("chunk_bytes must be positive");
    }
    if (config.data_columns > 255U) {
        throw DraidError("GF(2^8) Vandermonde layout supports at most 255 data columns");
    }
    const std::uint32_t width =
        config.data_columns + config.parity_columns + config.spare_columns;
    if (width > config.disk_count) {
        throw DraidError("D + P + S must not exceed C");
    }
    if (config.stripe_count == 0U) {
        config.stripe_count = static_cast<row_t>(config.disk_count) * 32U;
    }
    return config;
}

PermutationMap::PermutationMap(Config config) : config_(normalize_config(std::move(config))) {
    const std::uint32_t disk_count = config_.disk_count;
    const std::uint32_t width = this->width();

    base_ring_.resize(disk_count);
    for (disk_id_t disk = 0; disk < disk_count; ++disk) {
        base_ring_[disk] = disk;
    }

    std::uint64_t random_state = config_.seed;
    random_state ^= static_cast<std::uint64_t>(config_.data_columns) << 32U;
    random_state ^= static_cast<std::uint64_t>(config_.parity_columns) << 24U;
    random_state ^= static_cast<std::uint64_t>(config_.spare_columns) << 16U;
    random_state ^= static_cast<std::uint64_t>(disk_count) << 8U;
    if (random_state == 0U) {
        random_state = 0x6472616964323032ULL;
    }

    for (std::uint32_t index = disk_count - 1U; index > 0U; --index) {
        const std::uint64_t random_value = splitmix64(random_state);
        const std::uint32_t swap_index = static_cast<std::uint32_t>(
            random_value % static_cast<std::uint64_t>(index + 1U));
        std::swap(base_ring_[index], base_ring_[swap_index]);
    }

    base_position_.resize(disk_count);
    for (std::uint32_t position = 0; position < disk_count; ++position) {
        base_position_[base_ring_[position]] = position;
    }

    residue_order_.resize(disk_count);
    for (disk_id_t disk = 0; disk < disk_count; ++disk) {
        const std::uint32_t position = base_position_[disk];
        std::vector<std::uint32_t> residues;
        residues.reserve(width);
        for (std::uint32_t slot = 0; slot < width; ++slot) {
            residues.push_back(modulo_subtract(position, slot, disk_count));
        }
        std::sort(residues.begin(), residues.end());
        residues.erase(std::unique(residues.begin(), residues.end()), residues.end());
        residue_order_[disk] = std::move(residues);
    }
}

const Config& PermutationMap::config() const noexcept {
    return config_;
}

std::uint32_t PermutationMap::data_columns() const noexcept {
    return config_.data_columns;
}

std::uint32_t PermutationMap::parity_columns() const noexcept {
    return config_.parity_columns;
}

std::uint32_t PermutationMap::spare_columns() const noexcept {
    return config_.spare_columns;
}

std::uint32_t PermutationMap::disk_count() const noexcept {
    return config_.disk_count;
}

std::uint32_t PermutationMap::active_width() const noexcept {
    return config_.data_columns + config_.parity_columns;
}

std::uint32_t PermutationMap::width() const noexcept {
    return active_width() + config_.spare_columns;
}

std::uint64_t PermutationMap::chunk_bytes() const noexcept {
    return config_.chunk_bytes;
}

row_t PermutationMap::stripe_count() const noexcept {
    return config_.stripe_count;
}

offset_t PermutationMap::logical_capacity() const noexcept {
    return config_.stripe_count * static_cast<row_t>(config_.data_columns) *
           config_.chunk_bytes;
}

disk_id_t PermutationMap::disk_at(row_t row, std::uint32_t slot) const {
    if (slot >= width()) {
        throw DraidError("dRAID slot is outside the stripe width");
    }
    const std::uint32_t row_residue =
        static_cast<std::uint32_t>(row % static_cast<row_t>(config_.disk_count));
    const std::uint32_t ring_position =
        (row_residue + slot) % config_.disk_count;
    return base_ring_[ring_position];
}

std::vector<disk_id_t> PermutationMap::stripe_disks(row_t row) const {
    std::vector<disk_id_t> disks;
    disks.reserve(width());
    for (std::uint32_t slot = 0; slot < width(); ++slot) {
        disks.push_back(disk_at(row, slot));
    }
    return disks;
}

std::vector<std::vector<disk_id_t>> PermutationMap::ring_table() const {
    std::vector<std::vector<disk_id_t>> table(
        config_.disk_count, std::vector<disk_id_t>(width(), 0));
    for (row_t row = 0; row < static_cast<row_t>(config_.disk_count); ++row) {
        for (std::uint32_t slot = 0; slot < width(); ++slot) {
            table[static_cast<std::size_t>(row)][slot] = disk_at(row, slot);
        }
    }
    return table;
}

std::vector<disk_id_t> PermutationMap::base_ring() const {
    return base_ring_;
}

std::uint32_t PermutationMap::base_position(disk_id_t disk) const {
    if (disk >= config_.disk_count) {
        throw DraidError("physical disk id is out of range");
    }
    return base_position_[disk];
}

std::uint64_t PermutationMap::slice_index(disk_id_t disk, row_t row,
                                          std::uint32_t slot) const {
    if (disk >= config_.disk_count || slot >= width()) {
        throw DraidError("physical disk or stripe slot is out of range");
    }
    if (disk_at(row, slot) != disk) {
        throw DraidError("requested disk is not assigned to this stripe slot");
    }

    const std::uint32_t modulus = config_.disk_count;
    const row_t complete_periods = row / static_cast<row_t>(modulus);
    const std::uint32_t row_residue =
        static_cast<std::uint32_t>(row % static_cast<row_t>(modulus));
    std::uint64_t index = complete_periods * static_cast<std::uint64_t>(width());

    for (std::uint32_t residue : residue_order_[disk]) {
        if (residue < row_residue) {
            ++index;
        }
    }
    return index;
}

std::uint64_t PermutationMap::disk_slice_count(disk_id_t disk) const {
    if (disk >= config_.disk_count) {
        throw DraidError("physical disk id is out of range");
    }
    const std::uint32_t modulus = config_.disk_count;
    const row_t complete_periods = config_.stripe_count / static_cast<row_t>(modulus);
    const std::uint32_t remainder =
        static_cast<std::uint32_t>(config_.stripe_count % static_cast<row_t>(modulus));
    std::uint64_t count = complete_periods * static_cast<std::uint64_t>(width());
    for (std::uint32_t residue : residue_order_[disk]) {
        if (residue < remainder) {
            ++count;
        }
    }
    return count;
}

SliceLocation PermutationMap::locate_slot(row_t row, std::uint32_t slot) const {
    if (row >= config_.stripe_count) {
        throw DraidError("stripe row is outside configured dRAID volume");
    }
    if (slot >= width()) {
        throw DraidError("stripe slot is outside the dRAID width");
    }

    SliceLocation location;
    location.row = row;
    location.slot = slot;
    location.role = role_for_slot(config_, slot);
    location.disk = disk_at(row, slot);
    location.slice_index = slice_index(location.disk, row, slot);
    location.slice_start = location.slice_index * config_.chunk_bytes;
    location.within_slice = 0;

    if (location.role == Role::Data) {
        location.column = slot;
        location.logical_offset =
            (row * static_cast<row_t>(config_.data_columns) + slot) *
            config_.chunk_bytes;
    } else if (location.role == Role::Parity) {
        location.column = slot - config_.data_columns;
    } else {
        location.column = slot - active_width();
    }
    return location;
}

SliceLocation PermutationMap::locate_data_chunk(row_t row,
                                                 std::uint32_t data_column) const {
    if (data_column >= config_.data_columns) {
        throw DraidError("data column is out of range");
    }
    return locate_slot(row, data_column);
}

std::optional<SliceLocation> PermutationMap::locate_physical_slice(
    disk_id_t disk, std::uint64_t slice_index) const {
    if (disk >= config_.disk_count || slice_index >= disk_slice_count(disk)) {
        return std::nullopt;
    }

    const std::uint32_t width_value = width();
    const row_t period = slice_index / static_cast<std::uint64_t>(width_value);
    const std::uint32_t within_period =
        static_cast<std::uint32_t>(slice_index % static_cast<std::uint64_t>(width_value));
    const std::uint32_t row_residue = residue_order_[disk][within_period];
    const row_t row = period * static_cast<row_t>(config_.disk_count) + row_residue;
    const std::uint32_t position = base_position_[disk];
    const std::uint32_t slot =
        modulo_subtract(position, row_residue, config_.disk_count);

    if (slot >= width_value) {
        return std::nullopt;
    }
    return locate_slot(row, slot);
}

std::optional<SliceLocation> PermutationMap::locate_physical_byte(
    disk_id_t disk, offset_t byte_offset) const {
    if (disk >= config_.disk_count) {
        return std::nullopt;
    }
    const std::uint64_t slice_index = byte_offset / config_.chunk_bytes;
    auto location = locate_physical_slice(disk, slice_index);
    if (!location.has_value()) {
        return std::nullopt;
    }
    location->within_slice = byte_offset % config_.chunk_bytes;
    return location;
}

std::vector<MappedExtent> PermutationMap::map_logical_range(
    offset_t logical_offset, offset_t length) const {
    const offset_t capacity = logical_capacity();
    if (logical_offset > capacity || length > capacity - logical_offset) {
        throw DraidError("logical range is outside the dRAID volume");
    }
    if (length == 0U) {
        return {};
    }

    const std::uint64_t chunk_bytes = config_.chunk_bytes;
    const offset_t end_offset = logical_offset + length;
    const offset_t first_chunk = logical_offset / chunk_bytes;
    const offset_t last_chunk = (end_offset - 1U) / chunk_bytes;

    std::vector<MappedExtent> extents;
    extents.reserve(static_cast<std::size_t>(last_chunk - first_chunk + 1U));

    for (offset_t logical_chunk = first_chunk; logical_chunk <= last_chunk;
         ++logical_chunk) {
        const row_t row = logical_chunk / static_cast<offset_t>(config_.data_columns);
        const std::uint32_t data_column = static_cast<std::uint32_t>(
            logical_chunk % static_cast<offset_t>(config_.data_columns));
        const offset_t chunk_start = logical_chunk * chunk_bytes;
        const offset_t segment_start = std::max(logical_offset, chunk_start);
        const offset_t chunk_end = chunk_start + chunk_bytes;
        const offset_t segment_end = std::min(end_offset, chunk_end);
        const offset_t segment_length = segment_end - segment_start;

        const SliceLocation location = locate_data_chunk(row, data_column);
        MappedExtent extent;
        extent.row = row;
        extent.slot = location.slot;
        extent.logical_column = data_column;
        extent.role = Role::Data;
        extent.disk = location.disk;
        extent.slice_index = location.slice_index;
        extent.slice_start = location.slice_start;
        extent.chunk_offset = segment_start - chunk_start;
        extent.disk_offset = location.slice_start + extent.chunk_offset;
        extent.length = segment_length;
        extent.logical_offset = segment_start;
        extents.push_back(extent);
    }
    return extents;
}

RoleLoad PermutationMap::role_counts(row_t rows) const {
    RoleLoad load;
    load.data.assign(config_.disk_count, 0);
    load.parity.assign(config_.disk_count, 0);
    load.spare.assign(config_.disk_count, 0);
    for (row_t row = 0; row < rows; ++row) {
        for (std::uint32_t slot = 0; slot < width(); ++slot) {
            const disk_id_t disk = disk_at(row, slot);
            switch (role_for_slot(config_, slot)) {
            case Role::Data:
                ++load.data[disk];
                break;
            case Role::Parity:
                ++load.parity[disk];
                break;
            case Role::Spare:
                ++load.spare[disk];
                break;
            }
        }
    }
    return load;
}

MemoryDiskArray::MemoryDiskArray(
    std::uint32_t disk_count, std::uint64_t chunk_bytes,
    const std::vector<std::uint64_t>& slice_counts)
    : chunk_bytes_(chunk_bytes) {
    if (slice_counts.size() != static_cast<std::size_t>(disk_count)) {
        throw DraidError("slice count vector does not match disk count");
    }
    disks_.reserve(disk_count);
    for (disk_id_t disk = 0; disk < disk_count; ++disk) {
        auto physical_disk = std::make_unique<Disk>();
        const std::uint64_t disk_bytes = slice_counts[disk] * chunk_bytes_;
        physical_disk->bytes.resize(static_cast<std::size_t>(disk_bytes));
        disks_.push_back(std::move(physical_disk));
    }
}

std::unique_ptr<MemoryDiskArray> MemoryDiskArray::create_for_layout(
    const PermutationMap& layout) {
    std::vector<std::uint64_t> slice_counts(layout.disk_count(), 0);
    for (disk_id_t disk = 0; disk < layout.disk_count(); ++disk) {
        slice_counts[disk] = layout.disk_slice_count(disk);
    }
    return std::make_unique<MemoryDiskArray>(
        layout.disk_count(), layout.chunk_bytes(), slice_counts);
}

bool MemoryDiskArray::read(disk_id_t disk, offset_t byte_offset,
                          void* destination, std::size_t length) const {
    if (disk >= disks_.size() || destination == nullptr) {
        return false;
    }
    const Disk& physical_disk = *disks_[disk];
    if (physical_disk.failed.load(std::memory_order_acquire)) {
        return false;
    }
    const auto start = static_cast<std::size_t>(byte_offset);
    std::lock_guard<std::mutex> lock(physical_disk.mutex);
    if (start > physical_disk.bytes.size() ||
        length > physical_disk.bytes.size() - start) {
        return false;
    }
    std::memcpy(destination, physical_disk.bytes.data() + start, length);
    return true;
}

bool MemoryDiskArray::write(disk_id_t disk, offset_t byte_offset,
                           const void* source, std::size_t length) {
    if (disk >= disks_.size() || source == nullptr) {
        return false;
    }
    Disk& physical_disk = *disks_[disk];
    if (physical_disk.failed.load(std::memory_order_acquire)) {
        return false;
    }
    const auto start = static_cast<std::size_t>(byte_offset);
    std::lock_guard<std::mutex> lock(physical_disk.mutex);
    if (start > physical_disk.bytes.size() ||
        length > physical_disk.bytes.size() - start) {
        return false;
    }
    std::memcpy(physical_disk.bytes.data() + start, source, length);
    return true;
}

bool MemoryDiskArray::is_failed(disk_id_t disk) const {
    if (disk >= disks_.size()) {
        return true;
    }
    return disks_[disk]->failed.load(std::memory_order_acquire);
}

void MemoryDiskArray::fail_disk(disk_id_t disk) {
    if (disk < disks_.size()) {
        disks_[disk]->failed.store(true, std::memory_order_release);
    }
}

void MemoryDiskArray::clear_failure(disk_id_t disk) {
    if (disk < disks_.size()) {
        disks_[disk]->failed.store(false, std::memory_order_release);
    }
}

std::uint64_t MemoryDiskArray::disk_bytes(disk_id_t disk) const {
    if (disk >= disks_.size()) {
        return 0;
    }
    return static_cast<std::uint64_t>(disks_[disk]->bytes.size());
}

RaidZCodec::RaidZCodec(std::uint32_t data_columns, std::uint32_t parity_columns,
                       std::uint64_t chunk_bytes)
    : data_columns_(data_columns),
      parity_columns_(parity_columns),
      chunk_bytes_(chunk_bytes),
      coefficient_(data_columns, std::vector<byte_t>(parity_columns, 0)) {
    if (data_columns == 0U || data_columns > 255U) {
        throw DraidError("RAIDZ data column count is invalid for GF(2^8)");
    }
    if (parity_columns < 1U || parity_columns > 3U) {
        throw DraidError("RAIDZ-P supports P=1, P=2, or P=3");
    }
    if (chunk_bytes == 0U) {
        throw DraidError("chunk_bytes must be positive");
    }
    for (std::uint32_t data_column = 0; data_column < data_columns; ++data_column) {
        for (std::uint32_t parity = 0; parity < parity_columns; ++parity) {
            coefficient_[data_column][parity] =
                gf256::alpha_power(data_column * parity);
        }
    }
}

std::uint32_t RaidZCodec::data_columns() const noexcept {
    return data_columns_;
}

std::uint32_t RaidZCodec::parity_columns() const noexcept {
    return parity_columns_;
}

std::uint64_t RaidZCodec::chunk_bytes() const noexcept {
    return chunk_bytes_;
}

void RaidZCodec::encode_parity(
    const std::vector<std::vector<byte_t>>& data_chunks,
    std::vector<std::vector<byte_t>>& parity_chunks) const {
    if (data_chunks.size() != static_cast<std::size_t>(data_columns_)) {
        throw DraidError("encode_parity received the wrong number of data chunks");
    }
    const auto chunk_length = static_cast<std::size_t>(chunk_bytes_);
    for (const auto& chunk : data_chunks) {
        if (chunk.size() != chunk_length) {
            throw DraidError("each data chunk must have the configured chunk size");
        }
    }

    parity_chunks.assign(parity_columns_, std::vector<byte_t>(chunk_length, 0));
    for (std::uint32_t parity = 0; parity < parity_columns_; ++parity) {
        for (std::size_t byte_index = 0; byte_index < chunk_length; ++byte_index) {
            byte_t accumulator = 0;
            for (std::uint32_t data_column = 0; data_column < data_columns_;
                 ++data_column) {
                const byte_t coefficient = coefficient_[data_column][parity];
                accumulator ^= gf256::multiply(
                    coefficient, data_chunks[data_column][byte_index]);
            }
            parity_chunks[parity][byte_index] = accumulator;
        }
    }
}

bool RaidZCodec::decode_stripe(std::vector<std::vector<byte_t>>& stripe_slots,
                               std::uint32_t data_columns) const {
    if (data_columns != data_columns_ ||
        stripe_slots.size() !=
            static_cast<std::size_t>(data_columns_ + parity_columns_)) {
        throw DraidError("decode_stripe stripe geometry does not match codec");
    }
    const auto chunk_length = static_cast<std::size_t>(chunk_bytes_);

    std::vector<std::uint32_t> erased;
    std::vector<bool> is_erased(stripe_slots.size(), false);
    for (std::uint32_t slot = 0;
         slot < static_cast<std::uint32_t>(stripe_slots.size()); ++slot) {
        if (stripe_slots[slot].empty()) {
            erased.push_back(slot);
            is_erased[slot] = true;
        } else if (stripe_slots[slot].size() != chunk_length) {
            throw DraidError("known stripe chunk has an invalid length");
        }
    }

    const std::uint32_t erased_count = static_cast<std::uint32_t>(erased.size());
    if (erased_count == 0U) {
        return true;
    }
    if (erased_count > parity_columns_) {
        return false;
    }

    for (std::uint32_t slot : erased) {
        stripe_slots[slot].assign(chunk_length, 0);
    }

    const std::uint32_t active_width = data_columns_ + parity_columns_;
    std::vector<std::vector<byte_t>> check_matrix(
        parity_columns_, std::vector<byte_t>(active_width, 0));
    for (std::uint32_t parity = 0; parity < parity_columns_; ++parity) {
        for (std::uint32_t data_column = 0; data_column < data_columns_;
             ++data_column) {
            check_matrix[parity][data_column] = coefficient_[data_column][parity];
        }
        check_matrix[parity][data_columns_ + parity] = 1;
    }

    for (std::size_t byte_index = 0; byte_index < chunk_length; ++byte_index) {
        std::vector<byte_t> rhs(parity_columns_, 0);
        for (std::uint32_t parity = 0; parity < parity_columns_; ++parity) {
            byte_t known_sum = 0;
            for (std::uint32_t slot = 0; slot < active_width; ++slot) {
                if (!is_erased[slot]) {
                    known_sum ^= gf256::multiply(
                        check_matrix[parity][slot], stripe_slots[slot][byte_index]);
                }
            }
            rhs[parity] = known_sum;
        }

        std::vector<std::vector<byte_t>> matrix(
            parity_columns_,
            std::vector<byte_t>(erased_count + 1U, 0));
        for (std::uint32_t equation = 0; equation < parity_columns_; ++equation) {
            for (std::uint32_t unknown = 0; unknown < erased_count; ++unknown) {
                matrix[equation][unknown] =
                    check_matrix[equation][erased[unknown]];
            }
            matrix[equation][erased_count] = rhs[equation];
        }

        std::vector<std::uint32_t> pivot_row(erased_count, 0);
        std::uint32_t row = 0;
        for (std::uint32_t column = 0; column < erased_count; ++column) {
            std::uint32_t pivot = row;
            while (pivot < parity_columns_ && matrix[pivot][column] == 0) {
                ++pivot;
            }
            if (pivot >= parity_columns_) {
                return false;
            }
            std::swap(matrix[row], matrix[pivot]);

            const byte_t pivot_inverse = gf256::inverse(matrix[row][column]);
            for (std::uint32_t column_index = column;
                 column_index <= erased_count; ++column_index) {
                matrix[row][column_index] = gf256::multiply(
                    matrix[row][column_index], pivot_inverse);
            }

            for (std::uint32_t other_row = 0; other_row < parity_columns_;
                 ++other_row) {
                if (other_row == row || matrix[other_row][column] == 0) {
                    continue;
                }
                const byte_t factor = matrix[other_row][column];
                for (std::uint32_t column_index = column;
                     column_index <= erased_count; ++column_index) {
                    matrix[other_row][column_index] ^= gf256::multiply(
                        factor, matrix[row][column_index]);
                }
            }

            pivot_row[column] = row;
            ++row;
        }

        for (std::uint32_t unknown = 0; unknown < erased_count; ++unknown) {
            stripe_slots[erased[unknown]][byte_index] =
                matrix[pivot_row[unknown]][erased_count];
        }
    }
    return true;
}

bool RaidZCodec::verify_stripe(
    const std::vector<std::vector<byte_t>>& stripe_slots,
    std::uint32_t data_columns) const {
    if (data_columns != data_columns_) {
        return false;
    }
    if (stripe_slots.size() !=
        static_cast<std::size_t>(data_columns_ + parity_columns_)) {
        return false;
    }
    std::vector<std::vector<byte_t>> parity;
    std::vector<std::vector<byte_t>> data(
        stripe_slots.begin(), stripe_slots.begin() + data_columns_);
    encode_parity(data, parity);
    for (std::uint32_t parity_index = 0; parity_index < parity_columns_;
         ++parity_index) {
        if (stripe_slots[data_columns_ + parity_index] != parity[parity_index]) {
            return false;
        }
    }
    return true;
}

TakeoverMap::TakeoverMap(row_t stripe_count, std::uint32_t active_slots)
    : replacement_(static_cast<std::size_t>(stripe_count),
                    std::vector<std::uint32_t>(active_slots, kInvalidSlot)) {}

std::uint32_t TakeoverMap::replacement_slot(row_t row,
                                            std::uint32_t active_slot) const {
    if (row >= replacement_.size() || active_slot >= replacement_[row].size()) {
        throw DraidError("takeover map coordinate is out of range");
    }
    return replacement_[static_cast<std::size_t>(row)][active_slot];
}

void TakeoverMap::assign(row_t row, std::uint32_t active_slot,
                         std::uint32_t replacement) {
    if (row >= replacement_.size() || active_slot >= replacement_[row].size()) {
        throw DraidError("takeover map coordinate is out of range");
    }
    replacement_[static_cast<std::size_t>(row)][active_slot] = replacement;
}

void TakeoverMap::clear_row(row_t row) {
    if (row < replacement_.size()) {
        std::fill(replacement_[static_cast<std::size_t>(row)].begin(),
                  replacement_[static_cast<std::size_t>(row)].end(),
                  kInvalidSlot);
    }
}

RebuildEngine::RebuildEngine(const PermutationMap& layout, RaidZCodec& codec,
                             ISliceBackend& backend, TakeoverMap& takeover)
    : layout_(layout), codec_(codec), backend_(backend), takeover_(takeover) {}

void RebuildEngine::fail_disk(disk_id_t disk) {
    if (disk >= layout_.disk_count()) {
        throw DraidError("cannot fail an unknown physical disk");
    }
    {
        std::lock_guard<std::mutex> lock(failure_mutex_);
        if (!failed_disks_.insert(disk).second) {
            return;
        }
        failure_generation_.fetch_add(1, std::memory_order_acq_rel);
    }
    backend_.fail_disk(disk);
}

std::vector<disk_id_t> RebuildEngine::failed_disks() const {
    std::lock_guard<std::mutex> lock(failure_mutex_);
    return std::vector<disk_id_t>(failed_disks_.begin(), failed_disks_.end());
}

bool RebuildEngine::is_failed(disk_id_t disk) const {
    std::lock_guard<std::mutex> lock(failure_mutex_);
    return failed_disks_.find(disk) != failed_disks_.end();
}

std::uint64_t RebuildEngine::completed_row_count() const noexcept {
    return completed_rows_.load(std::memory_order_acquire);
}

std::uint64_t RebuildEngine::bytes_written() const noexcept {
    return bytes_written_.load(std::memory_order_acquire);
}

std::set<disk_id_t> RebuildEngine::snapshot_failures() const {
    std::lock_guard<std::mutex> lock(failure_mutex_);
    return failed_disks_;
}

std::vector<row_t> RebuildEngine::scan_damaged_rows(
    const std::set<disk_id_t>& failed) const {
    std::vector<row_t> scan_order;
    std::set<row_t> seen;

    for (disk_id_t disk = 0; disk < layout_.disk_count(); ++disk) {
        if (failed.find(disk) == failed.end()) {
            continue;
        }
        const std::uint64_t slice_count = layout_.disk_slice_count(disk);
        for (std::uint64_t slice_index = 0; slice_index < slice_count;
             ++slice_index) {
            const auto location = layout_.locate_physical_slice(disk, slice_index);
            if (!location.has_value()) {
                throw DraidError("physical slice inverse mapping failed during rebuild scan");
            }
            if (location->slot < layout_.active_width() &&
                seen.insert(location->row).second) {
                scan_order.push_back(location->row);
            }
        }
    }
    return scan_order;
}

std::vector<row_t> RebuildEngine::damaged_rows() const {
    return scan_damaged_rows(snapshot_failures());
}

RowRepairOutcome RebuildEngine::repair_row(row_t row) {
    const Config& config = layout_.config();
    const std::uint32_t active_width = layout_.active_width();
    const std::uint32_t spare_count = config.spare_columns;
    const auto chunk_length = static_cast<std::size_t>(config.chunk_bytes);

    for (int attempt = 0; attempt < 8; ++attempt) {
        RowRepairOutcome outcome;
        const auto failed = snapshot_failures();

        std::vector<std::uint32_t> missing_slots;
        for (std::uint32_t slot = 0; slot < active_width; ++slot) {
            const disk_id_t disk = layout_.disk_at(row, slot);
            if (failed.find(disk) != failed.end()) {
                missing_slots.push_back(slot);
            }
        }
        if (missing_slots.empty()) {
            return outcome;
        }

        std::vector<std::uint32_t> replacement_for_slot(active_width, kInvalidSlot);
        std::vector<bool> spare_used(spare_count, false);
        for (std::uint32_t missing_slot : missing_slots) {
            bool assigned = false;
            for (std::uint32_t spare_index = 0; spare_index < spare_count;
                 ++spare_index) {
                if (spare_used[spare_index]) {
                    continue;
                }
                const std::uint32_t spare_slot = active_width + spare_index;
                const disk_id_t spare_disk = layout_.disk_at(row, spare_slot);
                if (failed.find(spare_disk) != failed.end()) {
                    continue;
                }
                spare_used[spare_index] = true;
                replacement_for_slot[missing_slot] = spare_slot;
                assigned = true;
                break;
            }
            if (!assigned) {
                throw DraidError(
                    "distributed spare slots cannot cover all failed active slices");
            }
        }

        for (std::uint32_t missing_slot : missing_slots) {
            takeover_.assign(row, missing_slot, replacement_for_slot[missing_slot]);
        }

        std::vector<std::vector<byte_t>> stripe_slots(active_width);
        bool concurrent_failure = false;
        for (std::uint32_t slot = 0; slot < active_width; ++slot) {
            const disk_id_t disk = layout_.disk_at(row, slot);
            if (failed.find(disk) != failed.end()) {
                continue;
            }
            const SliceLocation location = layout_.locate_slot(row, slot);
            std::vector<byte_t> chunk(chunk_length, 0);
            if (!backend_.read(location.disk, location.slice_start, chunk.data(),
                               chunk_length)) {
                if (backend_.is_failed(location.disk)) {
                    concurrent_failure = true;
                    break;
                }
                throw DraidError("failed to read a surviving RAIDZ stripe slice");
            }
            stripe_slots[slot] = std::move(chunk);
        }
        if (concurrent_failure) {
            continue;
        }

        if (!codec_.decode_stripe(stripe_slots, config.data_columns)) {
            throw DraidError(
                "RAIDZ parity cannot recover the number of missing slices");
        }

        for (std::uint32_t missing_slot : missing_slots) {
            const std::uint32_t replacement_slot = replacement_for_slot[missing_slot];
            const SliceLocation target = layout_.locate_slot(row, replacement_slot);
            if (!backend_.write(target.disk, target.slice_start,
                                stripe_slots[missing_slot].data(), chunk_length)) {
                if (backend_.is_failed(target.disk)) {
                    concurrent_failure = true;
                    break;
                }
                throw DraidError(
                    "failed to write reconstructed slice to distributed spare");
            }
            outcome.reconstructed_slots += 1;
            outcome.bytes_written += config.chunk_bytes;
        }
        if (concurrent_failure) {
            continue;
        }

        outcome.repaired = true;
        bytes_written_.fetch_add(outcome.bytes_written, std::memory_order_acq_rel);
        completed_rows_.fetch_add(1, std::memory_order_acq_rel);
        return outcome;
    }

    throw DraidError("repeated concurrent disk failure prevented row repair");
}

RebuildReport RebuildEngine::rebuild(const RebuildOptions& options) {
    RebuildReport report;
    report.worker_count = options.workers == 0U ? 1U : options.workers;
    std::uint64_t generation_before = failure_generation_.load(std::memory_order_acquire);

    while (true) {
        const auto failed = snapshot_failures();
        const std::vector<row_t> rows = scan_damaged_rows(failed);

        report.physical_disks_scanned += layout_.disk_count();
        report.rows_scanned += static_cast<std::uint64_t>(rows.size());

        std::atomic<std::size_t> next_index{0};
        std::atomic<std::uint64_t> repaired_rows{0};
        std::atomic<std::uint64_t> reconstructed_slots{0};
        std::exception_ptr worker_error;
        std::mutex error_mutex;

        auto process_rows = [&]() {
            try {
                while (true) {
                    const std::size_t index =
                        next_index.fetch_add(1, std::memory_order_relaxed);
                    if (index >= rows.size()) {
                        break;
                    }
                    const row_t row = rows[index];
                    const RowRepairOutcome result = repair_row(row);
                    if (result.repaired) {
                        repaired_rows.fetch_add(1, std::memory_order_relaxed);
                        reconstructed_slots.fetch_add(
                            result.reconstructed_slots, std::memory_order_relaxed);
                    }
                    if (options.on_row_completed) {
                        options.on_row_completed(
                            row, completed_rows_.load(std::memory_order_acquire),
                            layout_.stripe_count());
                    }
                }
            } catch (...) {
                std::lock_guard<std::mutex> lock(error_mutex);
                if (!worker_error) {
                    worker_error = std::current_exception();
                }
            }
        };

        const std::uint32_t thread_count = std::min(
            report.worker_count,
            static_cast<std::uint32_t>(rows.size() == 0U ? 1U : rows.size()));
        if (thread_count <= 1U) {
            process_rows();
        } else {
            std::vector<std::thread> workers;
            workers.reserve(thread_count - 1U);
            for (std::uint32_t worker = 1; worker < thread_count; ++worker) {
                workers.emplace_back(process_rows);
            }
            process_rows();
            for (std::thread& worker : workers) {
                worker.join();
            }
        }

        if (worker_error) {
            std::rethrow_exception(worker_error);
        }

        report.rows_repaired += repaired_rows.load(std::memory_order_acquire);
        report.slots_reconstructed +=
            reconstructed_slots.load(std::memory_order_acquire);
        report.passes += 1;

        const std::uint64_t generation_after =
            failure_generation_.load(std::memory_order_acquire);
        if (generation_after == generation_before) {
            break;
        }
        generation_before = generation_after;
    }

    report.failed_disks = failed_disks();
    report.bytes_written = bytes_written_.load(std::memory_order_acquire);
    report.ok = true;
    return report;
}

std::unique_ptr<ISliceBackend> DraidVolume::default_backend(
    const PermutationMap& layout, std::unique_ptr<ISliceBackend> backend) {
    if (backend) {
        return backend;
    }
    return MemoryDiskArray::create_for_layout(layout);
}

DraidVolume::DraidVolume(Config config, std::unique_ptr<ISliceBackend> backend)
    : config_(normalize_config(std::move(config))),
      layout_(config_),
      backend_(default_backend(layout_, std::move(backend))),
      codec_(config_.data_columns, config_.parity_columns, config_.chunk_bytes),
      takeover_(config_.stripe_count,
                config_.data_columns + config_.parity_columns),
      engine_(layout_, codec_, *backend_, takeover_) {}

const Config& DraidVolume::config() const noexcept {
    return config_;
}

const PermutationMap& DraidVolume::layout() const noexcept {
    return layout_;
}

RaidZCodec& DraidVolume::codec() noexcept {
    return codec_;
}

const RaidZCodec& DraidVolume::codec() const noexcept {
    return codec_;
}

ISliceBackend& DraidVolume::backend() noexcept {
    return *backend_;
}

TakeoverMap& DraidVolume::takeover() noexcept {
    return takeover_;
}

RebuildEngine& DraidVolume::rebuild_engine() noexcept {
    return engine_;
}

offset_t DraidVolume::logical_capacity() const noexcept {
    return layout_.logical_capacity();
}

SliceLocation DraidVolume::resolve_slot(row_t row, std::uint32_t slot) const {
    const std::uint32_t replacement = takeover_.replacement_slot(row, slot);
    if (replacement != kInvalidSlot) {
        return layout_.locate_slot(row, replacement);
    }
    return layout_.locate_slot(row, slot);
}

bool DraidVolume::read_slot(row_t row, std::uint32_t slot, Chunk& chunk) const {
    const auto length = static_cast<std::size_t>(config_.chunk_bytes);
    chunk.assign(length, 0);
    const SliceLocation location = resolve_slot(row, slot);
    return backend_->read(location.disk, location.slice_start, chunk.data(), length);
}

bool DraidVolume::write_slot(row_t row, std::uint32_t slot, const Chunk& chunk) {
    if (chunk.size() != static_cast<std::size_t>(config_.chunk_bytes)) {
        return false;
    }
    const SliceLocation location = resolve_slot(row, slot);
    return backend_->write(location.disk, location.slice_start, chunk.data(),
                           chunk.size());
}

bool DraidVolume::read_data_chunk(row_t row, std::uint32_t data_column,
                                  Chunk& chunk) const {
    return read_slot(row, data_column, chunk);
}

bool DraidVolume::recover_data_chunk(row_t row, std::uint32_t data_column,
                                     Chunk& chunk) const {
    const std::uint32_t active_width = config_.data_columns + config_.parity_columns;
    const auto length = static_cast<std::size_t>(config_.chunk_bytes);
    std::vector<Chunk> slots(active_width);

    for (std::uint32_t slot = 0; slot < active_width; ++slot) {
        const SliceLocation base_location = layout_.locate_slot(row, slot);
        if (backend_->is_failed(base_location.disk)) {
            const std::uint32_t replacement = takeover_.replacement_slot(row, slot);
            if (replacement != kInvalidSlot) {
                const SliceLocation replacement_location =
                    layout_.locate_slot(row, replacement);
                if (!backend_->is_failed(replacement_location.disk)) {
                    Chunk candidate(length, 0);
                    if (backend_->read(replacement_location.disk,
                                       replacement_location.slice_start,
                                       candidate.data(), length)) {
                        slots[slot] = std::move(candidate);
                        continue;
                    }
                }
            }
            continue;
        }

        Chunk candidate(length, 0);
        if (backend_->read(base_location.disk, base_location.slice_start,
                           candidate.data(), length)) {
            slots[slot] = std::move(candidate);
        }
    }

    if (!codec_.decode_stripe(slots, config_.data_columns)) {
        return false;
    }
    chunk = std::move(slots[data_column]);
    return chunk.size() == length;
}

bool DraidVolume::write_logical(offset_t logical_offset, const byte_t* data,
                                std::size_t length) {
    if (length == 0U) {
        return true;
    }
    if (data == nullptr) {
        return false;
    }
    const offset_t capacity = logical_capacity();
    if (logical_offset > capacity || length > capacity - logical_offset) {
        return false;
    }

    const std::vector<MappedExtent> extents =
        layout_.map_logical_range(logical_offset, static_cast<offset_t>(length));
    std::map<row_t, std::vector<const MappedExtent*>> groups;
    for (const MappedExtent& extent : extents) {
        groups[extent.row].push_back(&extent);
    }

    const auto chunk_length = static_cast<std::size_t>(config_.chunk_bytes);
    for (const auto& [row, extent_pointers] : groups) {
        std::vector<Chunk> data_chunks(config_.data_columns, Chunk(chunk_length, 0));
        for (std::uint32_t column = 0; column < config_.data_columns; ++column) {
            if (!read_data_chunk(row, column, data_chunks[column])) {
                return false;
            }
        }

        for (const MappedExtent* extent : extent_pointers) {
            const auto source_offset =
                static_cast<std::size_t>(extent->logical_offset - logical_offset);
            const auto destination_offset =
                static_cast<std::size_t>(extent->chunk_offset);
            const auto copy_length = static_cast<std::size_t>(extent->length);
            if (source_offset + copy_length > length ||
                destination_offset + copy_length > chunk_length) {
                return false;
            }
            std::memcpy(data_chunks[extent->logical_column].data() +
                            destination_offset,
                        data + source_offset, copy_length);
        }

        std::vector<Chunk> parity_chunks;
        codec_.encode_parity(data_chunks, parity_chunks);
        for (std::uint32_t column = 0; column < config_.data_columns; ++column) {
            if (!write_slot(row, column, data_chunks[column])) {
                return false;
            }
        }
        for (std::uint32_t parity = 0; parity < config_.parity_columns; ++parity) {
            if (!write_slot(row, config_.data_columns + parity,
                            parity_chunks[parity])) {
                return false;
            }
        }
    }
    return true;
}

bool DraidVolume::read_logical(offset_t logical_offset, byte_t* destination,
                               std::size_t length) const {
    if (length == 0U) {
        return true;
    }
    if (destination == nullptr) {
        return false;
    }
    const offset_t capacity = logical_capacity();
    if (logical_offset > capacity || length > capacity - logical_offset) {
        return false;
    }

    const std::vector<MappedExtent> extents =
        layout_.map_logical_range(logical_offset, static_cast<offset_t>(length));
    for (const MappedExtent& extent : extents) {
        Chunk chunk;
        if (!read_data_chunk(extent.row, extent.logical_column, chunk) &&
            !recover_data_chunk(extent.row, extent.logical_column, chunk)) {
            return false;
        }

        const auto source_offset = static_cast<std::size_t>(extent.chunk_offset);
        const auto destination_offset =
            static_cast<std::size_t>(extent.logical_offset - logical_offset);
        const auto copy_length = static_cast<std::size_t>(extent.length);
        if (source_offset + copy_length > chunk.size() ||
            destination_offset + copy_length > length) {
            return false;
        }
        std::memcpy(destination + destination_offset, chunk.data() + source_offset,
                    copy_length);
    }
    return true;
}

void DraidVolume::fail_disk(disk_id_t disk) {
    engine_.fail_disk(disk);
}

RebuildReport DraidVolume::rebuild(std::uint32_t workers, RebuildOptions options) {
    if (workers != 0U) {
        options.workers = workers;
    }
    return engine_.rebuild(options);
}

} // namespace draid
