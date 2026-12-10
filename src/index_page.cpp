#include "psdb/index_page.h"

#include <algorithm>
#include <bitset>
#include <cstdint>

namespace psdb {
namespace {

[[nodiscard]] Status advance_one(ByteView page, const IndexHeader& header,
                                 std::uint32_t origin,
                                 std::uint32_t& next_origin,
                                 RecordHeader& out,
                                 bool& is_supremum) noexcept {
  if (origin < kPageData || origin >= header.heap_top) {
    return status_error(ErrorCode::record_out_of_bounds, origin);
  }
  const Status hs =
      parse_record_header(page, origin, RowFormat::compact, out);
  if (!hs.ok()) return hs;

  is_supremum = out.status == kRecStatusSupremum;
  if (out.next_offset == 0) {
    next_origin = 0;
    return status_ok();
  }

  const std::int64_t target =
      static_cast<std::int64_t>(origin) + out.next_offset;
  if (target < 0 ||
      target + static_cast<std::int64_t>(kRecNewExtraBytes) >
          static_cast<std::int64_t>(header.heap_top)) {
    return status_error(ErrorCode::record_out_of_bounds,
                        static_cast<std::uint32_t>(origin),
                        static_cast<std::uint32_t>(target));
  }
  if (target != static_cast<std::int64_t>(header.supremum) &&
      target < static_cast<std::int64_t>(kPageNewSupremumEnd)) {
    return status_error(ErrorCode::record_out_of_bounds,
                        static_cast<std::uint32_t>(origin),
                        static_cast<std::uint32_t>(target));
  }
  next_origin = static_cast<std::uint32_t>(target);
  return status_ok();
}

}  // namespace

Status parse_index_header(ByteView page, IndexHeader& out) noexcept {
  if (page.size() < kPageData + kFilPageDataEnd) {
    return status_error(ErrorCode::short_buffer, 0,
                        static_cast<std::uint32_t>(page.size()));
  }
  FilHeader fil{};
  const Status fs = parse_fil_header(page, fil);
  if (!fs.ok()) return fs;
  if (fil.page_type != kPageTypeIndex && fil.page_type != kPageTypeRtree) {
    return status_error(ErrorCode::page_type_mismatch, kFilPageType,
                        fil.page_type);
  }

  IndexHeader h{};
  checked_be16(page, kPageHeaderOffset + kPageNDirSlots, h.n_dir_slots);
  checked_be16(page, kPageHeaderOffset + kPageHeapTop, h.heap_top);
  checked_be16(page, kPageHeaderOffset + kPageNHeap, h.n_heap);
  checked_be16(page, kPageHeaderOffset + kPageFree, h.free_offset);
  checked_be16(page, kPageHeaderOffset + kPageGarbage, h.garbage);
  checked_be16(page, kPageHeaderOffset + kPageLastInsert, h.last_insert);
  checked_be16(page, kPageHeaderOffset + kPageDirection, h.direction);
  checked_be16(page, kPageHeaderOffset + kPageNDirection, h.n_direction);
  checked_be16(page, kPageHeaderOffset + kPageNRecs, h.n_recs);
  checked_be64(page, kPageHeaderOffset + kPageMaxTrxId, h.max_trx_id);
  checked_be16(page, kPageHeaderOffset + kPageLevel, h.level);
  checked_be64(page, kPageHeaderOffset + kPageIndexId, h.index_id);

  h.compact = (h.n_heap & kPageHeapCompactFlag) != 0;
  h.n_heap_records = h.n_heap & kPageNHeapMask;
  if (!h.compact) {
    return status_error(ErrorCode::unsupported_row_format, kPageHeaderOffset);
  }
  h.infimum = static_cast<std::uint16_t>(kPageNewInfimum);
  h.supremum = static_cast<std::uint16_t>(kPageNewSupremum);

  const std::uint32_t page_size = static_cast<std::uint32_t>(page.size());
  if (h.n_dir_slots < 2) {
    return status_error(ErrorCode::corrupt_page_header,
                        kPageHeaderOffset + kPageNDirSlots, h.n_dir_slots);
  }
  if (static_cast<std::uint32_t>(h.n_dir_slots) * 2 >
      page_size - kPageData - kFilPageDataEnd) {
    return status_error(ErrorCode::corrupt_page_header,
                        kPageHeaderOffset + kPageNDirSlots, h.n_dir_slots);
  }
  if (h.heap_top < kPageNewSupremumEnd || h.heap_top > page_size - kFilPageDataEnd) {
    return status_error(ErrorCode::corrupt_page_header,
                        kPageHeaderOffset + kPageHeapTop, h.heap_top);
  }
  const std::uint32_t dir_start =
      page_size - kFilPageDataEnd - 2u * h.n_dir_slots;
  if (h.heap_top > dir_start) {
    return status_error(ErrorCode::corrupt_page_header,
                        kPageHeaderOffset + kPageHeapTop, h.heap_top);
  }
  if (h.n_heap_records < 2 || h.n_recs > h.n_heap_records - 2) {
    return status_error(ErrorCode::corrupt_page_header,
                        kPageHeaderOffset + kPageNRecs, h.n_recs);
  }
  if (h.level > 64) {
    return status_error(ErrorCode::corrupt_page_header,
                        kPageHeaderOffset + kPageLevel, h.level);
  }
  h.heap_data_end = dir_start;
  out = h;
  return status_ok();
}

Status page_directory_slot_value(ByteView page, std::uint16_t slot_index,
                                 std::uint16_t& out) noexcept {
  const std::uint32_t page_size = static_cast<std::uint32_t>(page.size());
  const std::uint32_t offset =
      page_size - kFilPageDataEnd - 2u * (static_cast<std::uint32_t>(slot_index) + 1);
  std::uint16_t value = 0;
  if (offset + 2 > page.size() ||
      !checked_be16(page, offset, value)) {
    return status_error(ErrorCode::bad_page_directory, offset, slot_index);
  }
  out = value;
  return status_ok();
}

Status validate_page_directory(ByteView page, const IndexHeader& header,
                               DirectoryInfo& out) noexcept {
  DirectoryInfo info{};
  info.slots = header.n_dir_slots;
  info.record_bytes = 2u * header.n_dir_slots;
  const std::uint32_t page_size = static_cast<std::uint32_t>(page.size());
  info.start_offset = page_size - kFilPageDataEnd - info.record_bytes;
  if (info.start_offset < header.heap_top) {
    return status_error(ErrorCode::bad_page_directory, info.start_offset);
  }

  std::bitset<65536> seen;
  seen.set(header.infimum);
  seen.set(header.supremum);
  for (std::uint16_t i = 0; i < header.n_dir_slots; ++i) {
    std::uint16_t value = 0;
    const Status s = page_directory_slot_value(page, i, value);
    if (!s.ok()) return s;
    if (i == 0) {
      if (value != header.infimum) {
        return status_error(ErrorCode::bad_page_directory, value, i);
      }
      info.first_record = value;
    } else {
      if (value >= header.heap_top) {
        return status_error(ErrorCode::bad_page_directory, value, i);
      }
      if (value != header.supremum &&
          value < kPageNewSupremumEnd) {
        return status_error(ErrorCode::bad_page_directory, value, i);
      }
      if (value == header.supremum) {
        if (i + 1 != header.n_dir_slots) {
          return status_error(ErrorCode::bad_page_directory, value, i);
        }
      } else if (seen.test(value)) {
        return status_error(ErrorCode::bad_page_directory, value, i);
      } else {
        seen.set(value);
      }
    }
  }

  std::uint16_t last = 0;
  const Status ls = page_directory_slot_value(page,
                                              header.n_dir_slots - 1, last);
  if (!ls.ok()) return ls;
  if (last != header.supremum) {
    return status_error(ErrorCode::bad_page_directory, last,
                        header.n_dir_slots - 1);
  }
  info.last_record = last;
  out = info;
  return status_ok();
}

Status validate_record_chain(ByteView page, const IndexHeader& header,
                             RecordChainInfo& out) noexcept {
  RecordChainInfo info{};
  std::bitset<65536> visited;
  std::uint32_t origin = header.infimum;
  const std::uint32_t max_steps =
      (static_cast<std::uint32_t>(page.size()) - kPageData) /
          kRecNewExtraBytes +
      2;
  bool saw_supremum = false;

  for (std::uint32_t step = 0; step < max_steps; ++step) {
    if (origin >= page.size()) {
      return status_error(ErrorCode::record_out_of_bounds, origin);
    }
    if (visited.test(origin)) {
      return status_error(ErrorCode::record_cycle, origin);
    }
    visited.set(origin);
    ++info.steps;

    RecordHeader rh{};
    std::uint32_t next = 0;
    bool is_supremum = false;
    const Status s = advance_one(page, header, origin, next, rh, is_supremum);
    if (!s.ok()) return s;

    if (origin == header.infimum) {
      if (rh.status != kRecStatusInfimum || rh.heap_no != 0) {
        return status_error(ErrorCode::bad_record_header, origin, rh.status);
      }
    } else if (is_supremum) {
      if (rh.heap_no != 1) {
        return status_error(ErrorCode::bad_record_header, origin, rh.heap_no);
      }
      saw_supremum = true;
    } else {
      if (rh.status != kRecStatusOrdinary &&
          rh.status != kRecStatusNodePtr) {
        return status_error(ErrorCode::bad_record_header, origin, rh.status);
      }
      if (rh.heap_no < 2) {
        return status_error(ErrorCode::bad_record_header, origin, rh.heap_no);
      }
      ++info.user_records;
      if (info.first_user == 0) info.first_user = origin;
      info.last_user = origin;
    }

    if (rh.next_offset == 0) {
      info.terminated_at_supremum = saw_supremum;
      info.acyclic = saw_supremum;
      if (!saw_supremum) {
        return status_error(ErrorCode::record_count_mismatch, origin, step);
      }
      out = info;
      return status_ok();
    }
    if (saw_supremum) {
      return status_error(ErrorCode::record_out_of_bounds, origin, next);
    }
    origin = next;
  }

  return status_error(ErrorCode::record_cycle, origin, max_steps);
}

Status validate_index_page(ByteView page, IndexPageReport& out) noexcept {
  IndexPageReport report{};
  const Status hs = parse_index_header(page, report.header);
  if (!hs.ok()) return hs;
  const Status ds =
      validate_page_directory(page, report.header, report.directory);
  if (!ds.ok()) return ds;

  // A single synchronized pass validates the chain and matches every directory
  // slot in key order.  The step bound makes cycles terminate deterministically
  // without clearing a page-sized visited bitmap.
  std::uint32_t origin = report.header.infimum;
  std::uint16_t slot = 0;
  std::uint32_t owned = 0;
  std::uint32_t user_records = 0;
  std::uint32_t first_user = 0;
  std::uint32_t last_user = 0;
  std::uint32_t steps = 0;
  bool saw_supremum = false;
  const std::uint32_t max_steps =
      (static_cast<std::uint32_t>(page.size()) - kPageData) /
          kRecNewExtraBytes +
      2;
  const std::uint32_t step_limit =
      std::min(max_steps, static_cast<std::uint32_t>(report.header.n_recs) + 3u);

  while (steps < step_limit) {
    if (origin >= page.size()) {
      return status_error(ErrorCode::record_out_of_bounds, origin);
    }
    ++steps;

    std::uint16_t slot_value = 0;
    if (slot < report.header.n_dir_slots) {
      const Status ss = page_directory_slot_value(page, slot, slot_value);
      if (!ss.ok()) return ss;
      if (slot_value < origin) {
        return status_error(ErrorCode::bad_page_directory, origin, slot);
      }
    }
    if (slot < report.header.n_dir_slots && slot_value == origin) {
      RecordHeader rh{};
      const Status ps = parse_record_header(page, origin, RowFormat::compact, rh);
      if (!ps.ok()) return ps;
      if (rh.n_owned == 0 || rh.n_owned > 8) {
        return status_error(ErrorCode::bad_page_directory, origin, rh.n_owned);
      }
      if (origin == report.header.infimum && rh.n_owned != 1) {
        return status_error(ErrorCode::bad_page_directory, origin, rh.n_owned);
      }
      owned += rh.n_owned;
      ++slot;
    }

    RecordHeader rh{};
    std::uint32_t next = 0;
    bool is_supremum = false;
    const Status as = advance_one(page, report.header, origin, next, rh,
                                  is_supremum);
    if (!as.ok()) return as;

    if (origin == report.header.infimum) {
      if (rh.status != kRecStatusInfimum || rh.heap_no != 0) {
        return status_error(ErrorCode::bad_record_header, origin, rh.status);
      }
    } else if (is_supremum) {
      if (rh.heap_no != 1) {
        return status_error(ErrorCode::bad_record_header, origin, rh.heap_no);
      }
      saw_supremum = true;
    } else {
      if (rh.status != kRecStatusOrdinary &&
          rh.status != kRecStatusNodePtr) {
        return status_error(ErrorCode::bad_record_header, origin, rh.status);
      }
      if (rh.heap_no < 2) {
        return status_error(ErrorCode::bad_record_header, origin, rh.heap_no);
      }
      ++user_records;
      if (first_user == 0) first_user = origin;
      last_user = origin;
    }

    if (rh.next_offset == 0) {
      if (!saw_supremum) {
        return status_error(ErrorCode::record_count_mismatch, origin, steps);
      }
      break;
    }
    if (saw_supremum) {
      return status_error(ErrorCode::record_out_of_bounds, origin, next);
    }
    origin = next;
  }

  if (steps == step_limit && !saw_supremum) {
    return status_error(ErrorCode::record_cycle, origin, steps);
  }
  if (slot != report.header.n_dir_slots) {
    return status_error(ErrorCode::bad_page_directory,
                        static_cast<std::uint32_t>(slot),
                        report.header.n_dir_slots);
  }
  if (user_records != report.header.n_recs) {
    return status_error(ErrorCode::record_count_mismatch,
                        kPageHeaderOffset + kPageNRecs, user_records);
  }
  if (owned != static_cast<std::uint32_t>(report.header.n_recs) + 2u) {
    return status_error(ErrorCode::bad_page_directory, owned,
                        report.header.n_recs + 2u);
  }
  report.chain.steps = steps;
  report.chain.user_records = user_records;
  report.chain.first_user = first_user;
  report.chain.last_user = last_user;
  report.chain.acyclic = saw_supremum;
  report.chain.terminated_at_supremum = saw_supremum;
  report.owned_sum = owned;
  report.matched_slots = slot;
  out = report;
  return status_ok();
}

}  // namespace psdb
