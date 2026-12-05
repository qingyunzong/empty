#include "jit/linear_scan.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <queue>
#include <sstream>
#include <utility>

namespace jit {

namespace {

bool segmentsOverlap(Pos left_begin, Pos left_end, Pos right_begin,
                     Pos right_end) {
  return left_begin < right_end && right_begin < left_end;
}

std::string decimal(uint32_t value) { return std::to_string(value); }

bool segmentIsCovered(const LiveSegment& target,
                      const std::vector<RangeAllocation>& ranges, VReg vreg) {
  std::vector<std::pair<Pos, Pos>> covered;
  for (const RangeAllocation& range : ranges) {
    if (range.vreg != vreg) {
      continue;
    }
    for (const LiveSegment& segment : range.segments) {
      covered.emplace_back(segment.begin, segment.end);
    }
  }
  std::sort(covered.begin(), covered.end(),
            [](const auto& left, const auto& right) {
              if (left.first != right.first) {
                return left.first < right.first;
              }
              return left.second < right.second;
            });

  Pos cursor = target.begin;
  for (const auto& [begin, end] : covered) {
    if (begin > cursor) {
      return false;
    }
    cursor = std::max(cursor, end);
    if (cursor >= target.end) {
      return true;
    }
  }
  return cursor >= target.end;
}

}  // namespace

std::string Location::toString() const {
  std::ostringstream stream;
  if (kind == LocKind::Reg) {
    stream << "r" << index;
  } else {
    stream << "stack" << index;
  }
  return stream.str();
}

std::string Move::toString() const {
  std::ostringstream stream;
  if (swap) {
    stream << "swap " << destination.toString() << ", "
           << source.toString();
  } else {
    stream << destination.toString() << " <- " << source.toString();
  }
  return stream.str();
}

Pos LiveInterval::begin() const {
  if (segments.empty()) {
    return kInvalidPos;
  }
  Pos result = segments.front().begin;
  for (const LiveSegment& segment : segments) {
    result = std::min(result, segment.begin);
  }
  return result;
}

Pos LiveInterval::end() const {
  if (segments.empty()) {
    return 0;
  }
  Pos result = segments.front().end;
  for (const LiveSegment& segment : segments) {
    result = std::max(result, segment.end);
  }
  return result;
}

bool LiveInterval::empty() const { return segments.empty(); }

bool LiveInterval::covers(Pos pos) const {
  for (const LiveSegment& segment : segments) {
    if (segment.begin <= pos && pos < segment.end) {
      return true;
    }
  }
  return false;
}

bool LiveInterval::overlapsSegment(const LiveSegment& other) const {
  for (const LiveSegment& segment : segments) {
    if (segmentsOverlap(segment.begin, segment.end, other.begin, other.end)) {
      return true;
    }
  }
  return false;
}

bool LiveInterval::overlaps(const LiveInterval& other) const {
  for (const LiveSegment& segment : segments) {
    if (other.overlapsSegment(segment)) {
      return true;
    }
  }
  return false;
}

uint64_t LiveInterval::spillWeight(uint64_t depth_factor) const {
  uint64_t total = 0;
  for (const UsePosition& use : uses) {
    uint64_t factor = 1;
    for (uint32_t depth = 0; depth < use.loop_depth && depth < 8; ++depth) {
      factor *= depth_factor;
    }
    total += static_cast<uint64_t>(use.weight) * factor;
  }
  if (uses.empty()) {
    for (const LiveSegment& segment : segments) {
      uint64_t factor = 1;
      for (uint32_t depth = 0; depth < segment.loop_depth && depth < 8;
           ++depth) {
        factor *= depth_factor;
      }
      total += (segment.end - segment.begin) * factor;
    }
  }
  return total * base_weight;
}

const PhysRegInfo* RegisterFile::info(PhysReg id) const {
  for (const PhysRegInfo& reg : regs) {
    if (reg.id == id) {
      return &reg;
    }
  }
  return nullptr;
}

bool RegisterFile::isAllocatable(PhysReg id) const {
  if (!allocatable.empty()) {
    for (PhysReg candidate : allocatable) {
      if (candidate == id) {
        return true;
      }
    }
    return false;
  }
  const PhysRegInfo* reg = info(id);
  return reg != nullptr && !reg->reserved;
}

bool RegisterFile::overlapsConstraint(PhysReg reg, Pos begin, Pos end) const {
  for (const RegisterConstraint& constraint : constraints) {
    if (constraint.reg != reg) {
      continue;
    }
    if (segmentsOverlap(begin, end, constraint.begin, constraint.end)) {
      return true;
    }
  }
  return false;
}

bool RegisterFile::compatibleWithSegment(PhysReg reg, Pos begin, Pos end) const {
  return !overlapsConstraint(reg, begin, end);
}

Block& CFG::block(BlockId id) { return blocks.at(id); }

const Block& CFG::block(BlockId id) const { return blocks.at(id); }

void CFG::addBlock(Block block) { blocks.push_back(std::move(block)); }

bool CFG::hasEdge(BlockId from, BlockId to) const {
  if (from >= blocks.size() || to >= blocks.size()) {
    return false;
  }
  for (BlockId successor : blocks[from].successors) {
    if (successor == to) {
      return true;
    }
  }
  return false;
}

void CFG::addEdge(BlockId from, BlockId to) {
  if (from >= blocks.size() || to >= blocks.size() || from == to) {
    return;
  }
  Block& predecessor = blocks[from];
  if (!hasEdge(from, to)) {
    predecessor.successors.push_back(to);
  }
  bool has_predecessor = false;
  for (BlockId predecessor_id : blocks[to].predecessors) {
    if (predecessor_id == from) {
      has_predecessor = true;
      break;
    }
  }
  if (!has_predecessor) {
    blocks[to].predecessors.push_back(from);
  }
}

Layout buildLayout(const CFG& cfg, uint32_t instruction_count) {
  Layout layout;
  layout.blocks.resize(cfg.blocks.size());
  uint32_t max_instruction = instruction_count;
  for (const Block& block : cfg.blocks) {
    for (InstrId id : block.instructions) {
      max_instruction = std::max(max_instruction, id + 1U);
    }
  }
  layout.instruction_pos.resize(max_instruction, 0);

  Pos cursor = 0;
  for (BlockId block_id : cfg.linear_order) {
    const Block& block = cfg.block(block_id);
    BlockLayout& block_layout = layout.blocks[block_id];
    block_layout.begin = cursor;
    if (block.instructions.empty()) {
      block_layout.end = cursor + 1;
      cursor += 1;
      continue;
    }
    for (InstrId instruction_id : block.instructions) {
      layout.instruction_pos[instruction_id] = cursor;
      ++cursor;
    }
    block_layout.end = cursor;
  }

  for (const Block& block : cfg.blocks) {
    BlockId block_id = block.id;
    if (layout.blocks[block_id].end == 0) {
      layout.blocks[block_id] = {0, 1};
    }
  }
  return layout;
}

uint32_t loopDepthAt(const std::vector<LoopSpan>& loops, Pos pos) {
  uint32_t depth = 0;
  for (const LoopSpan& loop : loops) {
    if (loop.begin <= pos && pos < loop.end) {
      depth = std::max(depth, loop.depth);
    }
  }
  return depth;
}

LivenessInfo buildLiveness(const Program& program) {
  const CFG& cfg = program.cfg;
  LivenessInfo info;
  info.layout = buildLayout(
      cfg, static_cast<uint32_t>(program.instructions.size()));
  const size_t block_count = cfg.blocks.size();

  std::vector<std::set<VReg>> uses(block_count);
  std::vector<std::set<VReg>> definitions(block_count);
  for (const Instruction& instruction : program.instructions) {
    for (VReg vreg : instruction.uses) {
      uses[instruction.block].insert(vreg);
    }
    if (instruction.def.has_value()) {
      definitions[instruction.block].insert(*instruction.def);
    }
  }

  info.live_in.assign(block_count, {});
  info.live_out.assign(block_count, {});
  std::queue<BlockId> worklist;
  std::vector<bool> queued(block_count, true);
  for (BlockId id = 0; id < block_count; ++id) {
    worklist.push(id);
  }

  while (!worklist.empty()) {
    BlockId block_id = worklist.front();
    worklist.pop();
    queued[block_id] = false;

    std::set<VReg> new_live_out;
    for (BlockId successor : cfg.blocks[block_id].successors) {
      new_live_out.insert(info.live_in[successor].begin(),
                          info.live_in[successor].end());
    }

    std::set<VReg> new_live_in = uses[block_id];
    for (VReg vreg : new_live_out) {
      if (definitions[block_id].find(vreg) == definitions[block_id].end()) {
        new_live_in.insert(vreg);
      }
    }

    bool changed = new_live_in != info.live_in[block_id] ||
                   new_live_out != info.live_out[block_id];
    info.live_in[block_id] = std::move(new_live_in);
    info.live_out[block_id] = std::move(new_live_out);

    if (changed) {
      for (BlockId predecessor : cfg.blocks[block_id].predecessors) {
        if (!queued[predecessor]) {
          queued[predecessor] = true;
          worklist.push(predecessor);
        }
      }
    }
  }

  for (const Block& block : cfg.blocks) {
    if (block.loop_depth > 0 || block.loop_id != 0) {
      info.loops.push_back({block.loop_id, block.loop_depth,
                            info.layout.blocks[block.id].begin,
                            info.layout.blocks[block.id].end});
    }
  }

  std::map<VReg, size_t> interval_index;
  auto get_interval = [&](VReg vreg) -> LiveInterval& {
    auto found = interval_index.find(vreg);
    if (found != interval_index.end()) {
      return info.intervals[found->second];
    }
    LiveInterval interval;
    interval.vreg = vreg;
    interval.name = "v" + decimal(vreg);
    for (VReg required : program.must_register) {
      if (required == vreg) {
        interval.must_reside_in_register = true;
        break;
      }
    }
    size_t index = info.intervals.size();
    interval_index.emplace(vreg, index);
    info.intervals.push_back(std::move(interval));
    return info.intervals[index];
  };

  for (BlockId block_id : cfg.linear_order) {
    const Block& block = cfg.block(block_id);
    const BlockLayout& block_layout = info.layout.blocks[block_id];
    std::set<VReg> relevant;
    relevant.insert(info.live_in[block_id].begin(),
                    info.live_in[block_id].end());
    relevant.insert(info.live_out[block_id].begin(),
                    info.live_out[block_id].end());
    for (InstrId instruction_id : block.instructions) {
      const Instruction& instruction = program.instructions[instruction_id];
      for (VReg vreg : instruction.uses) {
        relevant.insert(vreg);
      }
      if (instruction.def.has_value()) {
        relevant.insert(*instruction.def);
      }
    }

    for (VReg vreg : relevant) {
      LiveInterval& interval = get_interval(vreg);
      Pos segment_begin = block_layout.end;
      Pos segment_end = block_layout.begin;
      bool has_event = false;

      if (info.live_in[block_id].count(vreg) != 0) {
        segment_begin = std::min(segment_begin, block_layout.begin);
        has_event = true;
      }
      if (info.live_out[block_id].count(vreg) != 0) {
        segment_end = std::max(segment_end, block_layout.end);
        has_event = true;
      }

      for (InstrId instruction_id : block.instructions) {
        const Instruction& instruction = program.instructions[instruction_id];
        Pos position = info.layout.instruction_pos[instruction_id];
        for (size_t use_index = 0; use_index < instruction.uses.size();
             ++use_index) {
          if (instruction.uses[use_index] != vreg) {
            continue;
          }
          segment_begin = std::min(segment_begin, position);
          segment_end = std::max(segment_end, position + 1);
          has_event = true;
          UsePosition use;
          use.pos = position;
          use.instruction = instruction_id;
          use.role = UseRole::Use;
          use.loop_depth = block.loop_depth;
          if (use_index < instruction.fixed_use_regs.size() &&
              instruction.fixed_use_regs[use_index].has_value()) {
            use.fixed_reg = *instruction.fixed_use_regs[use_index];
          }
          interval.uses.push_back(use);
        }
        if (instruction.def.has_value() && *instruction.def == vreg) {
          segment_begin = std::min(segment_begin, position);
          segment_end = std::max(segment_end, position + 1);
          has_event = true;
          UsePosition definition;
          definition.pos = position;
          definition.instruction = instruction_id;
          definition.role = UseRole::Def;
          definition.loop_depth = block.loop_depth;
          if (instruction.fixed_def.has_value()) {
            definition.fixed_reg = *instruction.fixed_def;
            interval.fixed_reg = *instruction.fixed_def;
          }
          interval.uses.push_back(definition);
        }
      }

      if (has_event && segment_end > segment_begin) {
        interval.segments.push_back(
            {segment_begin, segment_end, block.loop_depth, block.loop_id});
      }
    }
  }

  for (LiveInterval& interval : info.intervals) {
    std::sort(interval.segments.begin(), interval.segments.end(),
              [](const LiveSegment& left, const LiveSegment& right) {
                if (left.begin != right.begin) {
                  return left.begin < right.begin;
                }
                return left.end < right.end;
              });
    std::sort(interval.uses.begin(), interval.uses.end(),
              [](const UsePosition& left, const UsePosition& right) {
                if (left.pos != right.pos) {
                  return left.pos < right.pos;
                }
                return static_cast<uint8_t>(left.role) <
                       static_cast<uint8_t>(right.role);
              });
  }
  std::sort(info.intervals.begin(), info.intervals.end(),
            [](const LiveInterval& left, const LiveInterval& right) {
              return left.vreg < right.vreg;
            });
  return info;
}

LinearScanAllocator::LinearScanAllocator(RegisterFile file,
                                         AllocatorOptions options)
    : file_(std::move(file)), options_(options) {}

void LinearScanAllocator::resetState() {
  fragments_.clear();
  unhandled_.clear();
  active_.clear();
  inactive_.clear();
  result_ = AllocationResult{};
  next_slot_ = 0;
  split_sequence_ = 0;
  iteration_ = 0;
}

uint32_t LinearScanAllocator::addFragment(LiveInterval interval) {
  Fragment fragment;
  fragment.id = static_cast<uint32_t>(fragments_.size());
  fragment.interval = std::move(interval);
  fragment.weight =
      fragment.interval.spillWeight(options_.loop_depth_factor);
  fragments_.push_back(std::move(fragment));
  return static_cast<uint32_t>(fragments_.size() - 1);
}

bool LinearScanAllocator::fragmentLess(uint32_t left_id,
                                      uint32_t right_id) const {
  const Fragment& left = fragments_[left_id];
  const Fragment& right = fragments_[right_id];
  Pos left_begin = left.interval.begin();
  Pos right_begin = right.interval.begin();
  if (left_begin != right_begin) {
    return left_begin < right_begin;
  }
  Pos left_end = left.interval.end();
  Pos right_end = right.interval.end();
  if (left_end != right_end) {
    return left_end < right_end;
  }
  if (left.interval.vreg != right.interval.vreg) {
    return left.interval.vreg < right.interval.vreg;
  }
  return left_id < right_id;
}

void LinearScanAllocator::insertUnhandled(uint32_t id) {
  auto position = std::lower_bound(
      unhandled_.begin(), unhandled_.end(), id,
      [this](uint32_t existing, uint32_t candidate) {
        return fragmentLess(existing, candidate);
      });
  unhandled_.insert(position, id);
}

SlotId LinearScanAllocator::newStackSlot() {
  return next_slot_++;
}

void LinearScanAllocator::recordDecision(
    const AllocationDecision& decision) {
  result_.decisions.push_back(decision);
}

std::vector<PhysReg> LinearScanAllocator::candidateRegisters(
    const Fragment& fragment) const {
  if (fragment.interval.fixed_reg.has_value()) {
    return {*fragment.interval.fixed_reg};
  }
  std::vector<PhysReg> candidates;
  if (file_.allocatable.empty()) {
    for (const PhysRegInfo& reg : file_.regs) {
      if (reg.reserved) {
        continue;
      }
      candidates.push_back(reg.id);
    }
  } else {
    candidates = file_.allocatable;
  }
  candidates.erase(
      std::remove_if(candidates.begin(), candidates.end(),
                     [&](PhysReg reg) {
                       for (const LiveSegment& segment :
                            fragment.interval.segments) {
                         if (!file_.compatibleWithSegment(
                                 reg, segment.begin, segment.end)) {
                           return true;
                         }
                       }
                       return false;
                     }),
      candidates.end());
  return candidates;
}

std::optional<LinearScanAllocator::SplitCandidate>
LinearScanAllocator::chooseSplitPosition(const Fragment& fragment) const {
  if (!options_.heuristic_split || fragment.interval.empty()) {
    return std::nullopt;
  }
  std::vector<SplitCandidate> candidates;
  const Pos interval_begin = fragment.interval.begin();
  const Pos interval_end = fragment.interval.end();

  auto add_candidate = [&](Pos position, bool in_hole, bool loop_exit) {
    if (position <= interval_begin || position >= interval_end) {
      return;
    }
    uint32_t depth_after = 0;
    for (const LiveSegment& segment : fragment.interval.segments) {
      if (position >= segment.begin && position < segment.end) {
        depth_after = segment.loop_depth;
        break;
      }
    }
    if (depth_after == 0) {
      for (const LiveSegment& segment : fragment.interval.segments) {
        if (position <= segment.begin) {
          depth_after = segment.loop_depth;
          break;
        }
      }
    }
    candidates.push_back({position, depth_after, in_hole, loop_exit});
  };

  const auto& segments = fragment.interval.segments;
  for (size_t index = 0; index < segments.size(); ++index) {
    const LiveSegment& segment = segments[index];
    bool hole_before =
        index > 0 && segment.begin >= segments[index - 1].end;
    bool hole_after =
        index + 1 < segments.size() && segments[index + 1].begin >= segment.end;
    add_candidate(segment.begin, hole_before, false);
    add_candidate(segment.end, hole_after, hole_after);
  }
  for (const UsePosition& use : fragment.interval.uses) {
    add_candidate(use.pos, false, false);
  }
  for (const LoopSpan& loop : loops_) {
    add_candidate(loop.begin, false, false);
    add_candidate(loop.end, false, true);
  }

  std::sort(candidates.begin(), candidates.end(),
            [](const SplitCandidate& left, const SplitCandidate& right) {
              if (left.position != right.position) {
                return left.position < right.position;
              }
              return false;
            });
  candidates.erase(
      std::unique(candidates.begin(), candidates.end(),
                  [](const SplitCandidate& left, const SplitCandidate& right) {
                    return left.position == right.position;
                  }),
      candidates.end());
  for (SplitCandidate& candidate : candidates) {
    for (const SplitCandidate& other : candidates) {
      if (other.position == candidate.position) {
        candidate.in_hole = candidate.in_hole || other.in_hole;
        candidate.loop_exit = candidate.loop_exit || other.loop_exit;
      }
    }
  }
  if (candidates.empty()) {
    return std::nullopt;
  }

  std::sort(candidates.begin(), candidates.end(),
            [](const SplitCandidate& left, const SplitCandidate& right) {
              if (left.depth_after != right.depth_after) {
                return left.depth_after < right.depth_after;
              }
              if (left.in_hole != right.in_hole) {
                return left.in_hole > right.in_hole;
              }
              if (left.loop_exit != right.loop_exit) {
                return left.loop_exit > right.loop_exit;
              }
              return left.position < right.position;
            });
  return candidates.front();
}

uint32_t LinearScanAllocator::splitFragmentAt(
    uint32_t id, Pos position, SplitReason reason,
    std::optional<PhysReg> register_id, uint64_t victim_weight,
    uint64_t current_weight, const std::string& detail) {
  Fragment& original = fragments_[id];
  LiveInterval prefix = original.interval;
  LiveInterval suffix = original.interval;
  prefix.segments.clear();
  prefix.uses.clear();
  suffix.segments.clear();
  suffix.uses.clear();

  bool in_hole = true;
  for (const LiveSegment& segment : original.interval.segments) {
    if (segment.begin <= position && position < segment.end) {
      in_hole = false;
    }
    if (segment.end <= position) {
      prefix.segments.push_back(segment);
    } else if (segment.begin >= position) {
      suffix.segments.push_back(segment);
    } else {
      LiveSegment prefix_segment = segment;
      prefix_segment.end = position;
      prefix.segments.push_back(prefix_segment);

      LiveSegment suffix_segment = segment;
      suffix_segment.begin = position;
      suffix.segments.push_back(suffix_segment);
    }
  }

  for (const UsePosition& use : original.interval.uses) {
    if (use.pos < position) {
      prefix.uses.push_back(use);
    } else {
      suffix.uses.push_back(use);
    }
  }

  original.interval = std::move(prefix);
  original.weight = original.interval.spillWeight(options_.loop_depth_factor);
  uint32_t suffix_id = addFragment(std::move(suffix));
  insertUnhandled(suffix_id);

  SplitRecord record;
  record.sequence = ++split_sequence_;
  record.vreg = fragments_[id].interval.vreg;
  record.fragment_id = id;
  record.prefix_id = id;
  record.suffix_id = suffix_id;
  record.position = position;
  record.loop_depth = loopDepthAt(loops_, position);
  record.in_hole = in_hole;
  record.outside_loop = record.loop_depth == 0;
  record.reason = reason;
  record.register_id = register_id;
  record.victim_weight = victim_weight;
  record.current_weight = current_weight;
  record.detail = detail;
  result_.splits.push_back(record);
  return suffix_id;
}

void LinearScanAllocator::advanceActive(Pos cursor) {
  std::vector<uint32_t> active_ids(active_.begin(), active_.end());
  for (uint32_t id : active_ids) {
    if (active_.find(id) == active_.end()) {
      continue;
    }
    Fragment& fragment = fragments_[id];
    if (fragment.interval.covers(cursor)) {
      continue;
    }

    bool has_future = false;
    Pos split_position = cursor;
    for (const LiveSegment& segment : fragment.interval.segments) {
      if (segment.begin >= cursor) {
        has_future = true;
        split_position = segment.begin;
        break;
      }
      if (segment.end <= cursor) {
        split_position = segment.end;
      }
    }

    if (!has_future) {
      active_.erase(id);
      inactive_.insert(id);
      AllocationDecision decision;
      decision.at = cursor;
      decision.vreg = fragment.interval.vreg;
      decision.fragment_id = id;
      decision.action = AllocationAction::CompleteExpire;
      decision.weight = fragment.weight;
      decision.detail = "active interval expired";
      recordDecision(decision);
      continue;
    }

    splitFragmentAt(id, split_position, SplitReason::LifetimeHole,
                    fragment.assigned.has_value() &&
                            fragment.assigned->isReg()
                        ? std::optional<PhysReg>(fragment.assigned->reg())
                        : std::nullopt,
                    0, fragment.weight,
                    "split at lifetime hole so the next segment can reuse "
                    "the register");
    active_.erase(id);
    inactive_.insert(id);
  }
}

void LinearScanAllocator::assignFragment(uint32_t id, Location location,
                                         AllocationAction action,
                                         const std::string& detail) {
  Fragment& fragment = fragments_[id];
  fragment.assigned = location;
  AllocationDecision decision;
  decision.at = fragment.interval.begin();
  decision.vreg = fragment.interval.vreg;
  decision.fragment_id = id;
  decision.action = action;
  decision.weight = fragment.weight;
  decision.detail = detail;
  if (location.isReg()) {
    decision.reg = location.reg();
  } else {
    decision.slot = location.slot();
    result_.spill_slots.push_back(location);
  }
  result_.decisions.push_back(decision);
}

void LinearScanAllocator::spillCurrent(uint32_t current_id) {
  Fragment& current = fragments_[current_id];
  std::optional<SplitCandidate> candidate = chooseSplitPosition(current);
  if (candidate.has_value() && candidate->position > current.interval.begin() &&
      candidate->position < current.interval.end()) {
    Pos position = candidate->position;
    uint64_t weight = current.weight;
    uint32_t suffix = splitFragmentAt(
        current_id, position, SplitReason::PressureCurrent, std::nullopt, 0,
        weight, "split current interval at weighted boundary and spill prefix");
    (void)suffix;
    if (!result_.splits.empty()) {
      SplitRecord& record = result_.splits.back();
      record.loop_depth = candidate->depth_after;
      record.in_hole = candidate->in_hole;
      record.outside_loop = candidate->depth_after == 0;
      record.detail += "; chosen depth=" +
                       std::to_string(candidate->depth_after);
    }
    Location slot = Location::stack(newStackSlot());
    assignFragment(current_id, slot, AllocationAction::SpillCurrent,
                   "prefix spilled after weighted split");
  } else {
    Location slot = Location::stack(newStackSlot());
    assignFragment(current_id, slot, AllocationAction::SpillCurrent,
                   "whole interval spilled because no safe split boundary");
  }
}

void LinearScanAllocator::preemptVictim(uint32_t victim_id,
                                        uint32_t current_id) {
  Location victim_location = *fragments_[victim_id].assigned;
  PhysReg victim_reg = victim_location.reg();
  Pos split_position = fragments_[current_id].interval.begin();
  uint64_t victim_weight = fragments_[victim_id].weight;
  uint64_t current_weight = fragments_[current_id].weight;

  if (fragments_[victim_id].interval.begin() >= split_position) {
    active_.erase(victim_id);
    fragments_[victim_id].assigned.reset();
    insertUnhandled(victim_id);
    SplitRecord record;
    record.sequence = ++split_sequence_;
    record.vreg = fragments_[victim_id].interval.vreg;
    record.fragment_id = victim_id;
    record.prefix_id = victim_id;
    record.suffix_id = victim_id;
    record.position = split_position;
    record.loop_depth = loopDepthAt(loops_, split_position);
    record.reason = SplitReason::VictimPreemption;
    record.register_id = victim_reg;
    record.victim_weight = victim_weight;
    record.current_weight = current_weight;
    record.detail = "same-start victim returned to unhandled";
    result_.splits.push_back(record);
  } else {
    splitFragmentAt(victim_id, split_position,
                    SplitReason::VictimPreemption, victim_reg, victim_weight,
                    current_weight,
                    "preempt cheapest active interval at current start");
    active_.erase(victim_id);
    inactive_.insert(victim_id);
  }

  assignFragment(current_id, Location::reg(victim_reg),
                  AllocationAction::PreemptVictim,
                  "current takes weighted victim physical register");
  active_.insert(current_id);
}

AllocationResult LinearScanAllocator::allocate(
    const std::vector<LiveInterval>& intervals,
    const std::vector<LoopSpan>& loops) {
  resetState();
  loops_ = loops;
  for (const LiveInterval& interval : intervals) {
    addFragment(interval);
  }
  unhandled_.resize(fragments_.size());
  for (uint32_t id = 0; id < fragments_.size(); ++id) {
    unhandled_[id] = id;
  }
  std::sort(unhandled_.begin(), unhandled_.end(),
            [this](uint32_t left, uint32_t right) {
              return fragmentLess(left, right);
            });

  while (!unhandled_.empty()) {
    ++iteration_;
    if (iteration_ > options_.max_iterations) {
      result_.ok = false;
      result_.error = "linear scan iteration limit exceeded";
      return result_;
    }

    uint32_t current_id = unhandled_.front();
    unhandled_.erase(unhandled_.begin());
    Pos cursor = fragments_[current_id].interval.begin();
    advanceActive(cursor);

    std::vector<PhysReg> candidates = candidateRegisters(fragments_[current_id]);
    std::map<PhysReg, uint32_t> occupied;
    for (uint32_t active_id : active_) {
      const Fragment& active_fragment = fragments_[active_id];
      if (active_fragment.assigned.has_value() &&
          active_fragment.assigned->isReg()) {
        occupied.emplace(active_fragment.assigned->reg(), active_id);
      }
    }

    std::vector<PhysReg> free_registers;
    for (PhysReg reg : candidates) {
      if (occupied.find(reg) == occupied.end()) {
        free_registers.push_back(reg);
      }
    }

    if (!free_registers.empty()) {
      PhysReg chosen = free_registers.front();
      assignFragment(current_id, Location::reg(chosen),
                      AllocationAction::FreeRegister,
                      "assigned a free register compatible with all segments");
      active_.insert(current_id);
      continue;
    }

    struct VictimChoice {
      uint32_t fragment_id;
      PhysReg reg;
      uint64_t weight;
    };
    std::vector<VictimChoice> victims;
    for (PhysReg reg : candidates) {
      auto occupied_it = occupied.find(reg);
      if (occupied_it == occupied.end()) {
        continue;
      }
      uint32_t victim_id = occupied_it->second;
      const Fragment& victim = fragments_[victim_id];
      if (victim.interval.fixed_reg.has_value() ||
          victim.interval.must_reside_in_register) {
        continue;
      }
      victims.push_back({victim_id, reg, victim.weight});
    }

    bool current_must_register =
        fragments_[current_id].interval.must_reside_in_register;
    if (victims.empty()) {
      if (current_must_register) {
        result_.ok = false;
        result_.error =
            "must-register interval has no preemptable compatible register";
        return result_;
      }
      spillCurrent(current_id);
      active_.insert(current_id);
      continue;
    }

    std::sort(victims.begin(), victims.end(),
              [](const VictimChoice& left, const VictimChoice& right) {
                if (left.weight != right.weight) {
                  return left.weight < right.weight;
                }
                return left.fragment_id < right.fragment_id;
              });
    const VictimChoice& best = victims.front();
    uint64_t current_weight = fragments_[current_id].weight;
    if (current_must_register || current_weight > best.weight) {
      preemptVictim(best.fragment_id, current_id);
    } else {
      spillCurrent(current_id);
      active_.insert(current_id);
    }
  }

  for (const Fragment& fragment : fragments_) {
    if (!fragment.assigned.has_value()) {
      result_.ok = false;
      result_.error = "fragment " + std::to_string(fragment.id) +
                      " was not assigned";
      return result_;
    }
    RangeAllocation range;
    range.fragment_id = fragment.id;
    range.vreg = fragment.interval.vreg;
    range.segments = fragment.interval.segments;
    range.location = *fragment.assigned;
    range.weight = fragment.weight;
    range.fixed = fragment.interval.fixed_reg.has_value();
    result_.ranges.push_back(std::move(range));
  }
  result_.stack_slot_count = next_slot_;
  result_.ok = true;
  return result_;
}

std::optional<Location> AllocationResult::locationAt(VReg vreg, Pos pos) const {
  for (const RangeAllocation& range : ranges) {
    if (range.vreg != vreg) {
      continue;
    }
    for (const LiveSegment& segment : range.segments) {
      if (segment.begin <= pos && pos < segment.end) {
        return range.location;
      }
    }
  }
  return std::nullopt;
}

std::optional<Location> AllocationResult::locationAtEntry(
    VReg vreg, const Layout& layout, BlockId block) const {
  if (block >= layout.blocks.size()) {
    return std::nullopt;
  }
  return locationAt(vreg, layout.blocks[block].begin);
}

std::optional<Location> AllocationResult::locationAtExit(
    VReg vreg, const Layout& layout, BlockId block) const {
  if (block >= layout.blocks.size()) {
    return std::nullopt;
  }
  Pos end = layout.blocks[block].end;
  return locationAt(vreg, end > 0 ? end - 1 : 0);
}

std::vector<std::string> AllocationResult::validate(
    const RegisterFile& file,
    const std::vector<LiveInterval>& original) const {
  std::vector<std::string> issues;
  for (const LiveInterval& interval : original) {
    for (const LiveSegment& segment : interval.segments) {
      if (!segmentIsCovered(segment, ranges, interval.vreg)) {
        issues.push_back("v" + std::to_string(interval.vreg) +
                         " segment [" + std::to_string(segment.begin) + "," +
                         std::to_string(segment.end) + ") is not covered");
      }
    }
    if (interval.fixed_reg.has_value()) {
      for (const RangeAllocation& range : ranges) {
        if (range.vreg != interval.vreg) {
          continue;
        }
        if (!range.location.isReg() ||
            range.location.reg() != *interval.fixed_reg) {
          issues.push_back("v" + std::to_string(interval.vreg) +
                           " violates fixed register constraint");
        }
      }
    }
  }

  for (size_t left_index = 0; left_index < ranges.size(); ++left_index) {
    const RangeAllocation& left = ranges[left_index];
    if (!left.location.isReg()) {
      continue;
    }
    for (size_t right_index = left_index + 1; right_index < ranges.size();
         ++right_index) {
      const RangeAllocation& right = ranges[right_index];
      if (!right.location.isReg() ||
          left.location.reg() != right.location.reg()) {
        continue;
      }
      for (const LiveSegment& left_segment : left.segments) {
        for (const LiveSegment& right_segment : right.segments) {
          if (segmentsOverlap(left_segment.begin, left_segment.end,
                              right_segment.begin, right_segment.end)) {
            issues.push_back("physical " + left.location.toString() +
                             " has overlapping ranges for v" +
                             std::to_string(left.vreg) + " and v" +
                             std::to_string(right.vreg));
          }
        }
      }
    }
  }

  std::map<VReg, PhysReg> fixed_regs;
  for (const LiveInterval& interval : original) {
    if (interval.fixed_reg.has_value()) {
      fixed_regs[interval.vreg] = *interval.fixed_reg;
    }
  }
  for (const RangeAllocation& range : ranges) {
    if (!range.location.isReg()) {
      continue;
    }
    PhysReg reg = range.location.reg();
    if (file.info(reg) == nullptr) {
      issues.push_back("allocation uses unknown physical register r" +
                       std::to_string(reg));
    }
    auto fixed = fixed_regs.find(range.vreg);
    for (const RegisterConstraint& constraint : file.constraints) {
      if (constraint.reg != reg) {
        continue;
      }
      if (fixed != fixed_regs.end() && fixed->second == reg) {
        continue;
      }
      for (const LiveSegment& segment : range.segments) {
        if (segmentsOverlap(segment.begin, segment.end, constraint.begin,
                            constraint.end)) {
          issues.push_back("v" + std::to_string(range.vreg) + " assigned " +
                           range.location.toString() + " crosses constraint " +
                           constraint.reason);
        }
      }
    }
  }
  return issues;
}

std::string toString(SplitReason reason) {
  switch (reason) {
    case SplitReason::None:
      return "none";
    case SplitReason::LifetimeHole:
      return "lifetime-hole";
    case SplitReason::PressureCurrent:
      return "pressure-current";
    case SplitReason::VictimPreemption:
      return "victim-preemption";
    case SplitReason::ClobberBoundary:
      return "clobber-boundary";
    case SplitReason::FixedConstraint:
      return "fixed-constraint";
  }
  return "unknown";
}

std::string toString(AllocationAction action) {
  switch (action) {
    case AllocationAction::FreeRegister:
      return "free-register";
    case AllocationAction::PreemptVictim:
      return "preempt-victim";
    case AllocationAction::SpillCurrent:
      return "spill-current";
    case AllocationAction::HoleSplit:
      return "hole-split";
    case AllocationAction::CompleteExpire:
      return "complete-expire";
  }
  return "unknown";
}

EdgeResolver::EdgeResolver(const CFG& cfg, const Layout& layout,
                           const LivenessInfo& liveness,
                           const AllocationResult& allocation,
                           MoveResolveOptions options)
    : cfg_(cfg),
      layout_(layout),
      liveness_(liveness),
      allocation_(allocation),
      options_(std::move(options)) {}

bool EdgeResolver::isCriticalEdge(const CFG& cfg, BlockId predecessor,
                                 BlockId successor) {
  if (predecessor >= cfg.blocks.size() || successor >= cfg.blocks.size()) {
    return false;
  }
  return cfg.blocks[predecessor].successors.size() > 1 &&
         cfg.blocks[successor].predecessors.size() > 1;
}

InsertionPoint EdgeResolver::selectInsertion(const CFG& cfg,
                                             const Layout& layout,
                                             BlockId predecessor,
                                             BlockId successor) {
  InsertionPoint insertion;
  insertion.position = 0;
  if (cfg.blocks[predecessor].successors.size() == 1) {
    insertion.kind = InsertionKind::PredecessorTail;
    insertion.block = predecessor;
    insertion.position = layout.blocks[predecessor].end;
    insertion.legal = true;
    insertion.reason =
        "predecessor has one successor, so its tail is edge-local";
    return insertion;
  }
  if (cfg.blocks[successor].predecessors.size() == 1) {
    insertion.kind = InsertionKind::SuccessorEntry;
    insertion.block = successor;
    insertion.position = layout.blocks[successor].begin;
    insertion.legal = true;
    insertion.reason =
        "successor has one predecessor, so its entry is edge-local";
    return insertion;
  }
  insertion.kind = InsertionKind::CriticalEdgeSplit;
  insertion.block = predecessor;
  insertion.position = kInvalidPos;
  insertion.legal = false;
  insertion.reason =
      "critical edge: a dedicated split block with one predecessor and "
      "one successor is required";
  return insertion;
}

std::vector<Move> EdgeResolver::resolveParallelMoves(
    const std::vector<ParallelMove>& moves,
    const MoveResolveOptions& options, bool* used_temp, bool* used_swap,
    std::vector<Location>* temps) {
  std::vector<ParallelMove> pending;
  for (const ParallelMove& move : moves) {
    if (move.destination == move.source) {
      continue;
    }
    bool duplicate = false;
    for (const ParallelMove& existing : pending) {
      if (existing.destination == move.destination &&
          existing.source == move.source) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) {
      pending.push_back(move);
    }
  }

  Location temp = options.temp.value_or(Location::stack(kInternalTempSlot));
  auto location_is_pending = [&](const Location& location) {
    for (const ParallelMove& move : pending) {
      if (move.destination == location || move.source == location) {
        return true;
      }
    }
    return false;
  };
  if (location_is_pending(temp)) {
    SlotId candidate = kInternalTempSlot;
    while (location_is_pending(Location::stack(candidate))) {
      ++candidate;
    }
    temp = Location::stack(candidate);
  }

  std::vector<Move> emitted;
  uint32_t guard = 0;
  while (!pending.empty()) {
    if (++guard > 100000U) {
      return {};
    }

    int ready_index = -1;
    for (size_t index = 0; index < pending.size(); ++index) {
      bool destination_is_pending_source = false;
      for (const ParallelMove& other : pending) {
        if (other.source == pending[index].destination) {
          destination_is_pending_source = true;
          break;
        }
      }
      if (!destination_is_pending_source) {
        ready_index = static_cast<int>(index);
        break;
      }
    }

    if (ready_index >= 0) {
      const ParallelMove& move =
          pending[static_cast<size_t>(ready_index)];
      emitted.push_back(Move{move.destination, move.source, false});
      pending.erase(pending.begin() + ready_index);
      continue;
    }

    if (options.allow_swap) {
      int swap_first = -1;
      int swap_second = -1;
      for (size_t left = 0; left < pending.size() && swap_first < 0;
           ++left) {
        for (size_t right = left + 1; right < pending.size(); ++right) {
          if (pending[left].destination == pending[right].source &&
              pending[left].source == pending[right].destination) {
            swap_first = static_cast<int>(left);
            swap_second = static_cast<int>(right);
            break;
          }
        }
      }
      if (swap_first >= 0) {
        Location first =
            pending[static_cast<size_t>(swap_first)].destination;
        Location second =
            pending[static_cast<size_t>(swap_first)].source;
        emitted.push_back(Move{first, second, true});
        if (used_swap != nullptr) {
          *used_swap = true;
        }
        pending.erase(pending.begin() + swap_second);
        pending.erase(pending.begin() + swap_first);
        continue;
      }
    }

    ParallelMove broken = pending.front();
    emitted.push_back(Move{temp, broken.source, false});
    if (used_temp != nullptr) {
      *used_temp = true;
    }
    if (temps != nullptr) {
      bool already_recorded = false;
      for (const Location& recorded : *temps) {
        if (recorded == temp) {
          already_recorded = true;
          break;
        }
      }
      if (!already_recorded) {
        temps->push_back(temp);
      }
    }
    pending.erase(pending.begin());
    pending.push_back(ParallelMove{broken.destination, temp});
  }
  return emitted;
}

EdgeResolutionResult EdgeResolver::resolve() {
  EdgeResolutionResult result;
  result.ok = true;

  for (BlockId predecessor = 0; predecessor < cfg_.blocks.size();
       ++predecessor) {
    for (BlockId successor : cfg_.blocks[predecessor].successors) {
      EdgePlan plan;
      plan.predecessor = predecessor;
      plan.successor = successor;

      std::map<Location, VReg> source_owner;
      std::map<Location, VReg> destination_owner;
      for (VReg vreg : liveness_.live_out[predecessor]) {
        if (liveness_.live_in[successor].find(vreg) ==
            liveness_.live_in[successor].end()) {
          continue;
        }
        std::optional<Location> source =
            allocation_.locationAtExit(vreg, layout_, predecessor);
        std::optional<Location> destination =
            allocation_.locationAtEntry(vreg, layout_, successor);
        if (!source.has_value() || !destination.has_value()) {
          plan.resolution_ok = false;
          plan.error = "missing allocation at edge for v" +
                       std::to_string(vreg);
          result.ok = false;
          continue;
        }

        EdgeMoveRequest request;
        request.predecessor = predecessor;
        request.successor = successor;
        request.vreg = vreg;
        request.source = *source;
        request.destination = *destination;
        plan.requests.push_back(request);

        auto source_it = source_owner.find(*source);
        if (source_it != source_owner.end() && source_it->second != vreg) {
          plan.resolution_ok = false;
          plan.error = "two live values share edge source " +
                       source->toString();
          result.ok = false;
        } else {
          source_owner.emplace(*source, vreg);
        }
        auto destination_it = destination_owner.find(*destination);
        if (destination_it != destination_owner.end() &&
            destination_it->second != vreg) {
          plan.resolution_ok = false;
          plan.error = "two live values share edge destination " +
                       destination->toString();
          result.ok = false;
        } else {
          destination_owner.emplace(*destination, vreg);
        }
      }

      std::sort(plan.requests.begin(), plan.requests.end(),
                [](const EdgeMoveRequest& left,
                   const EdgeMoveRequest& right) {
                  return left.vreg < right.vreg;
                });

      plan.insertion =
          selectInsertion(cfg_, layout_, predecessor, successor);
      if (plan.insertion.kind == InsertionKind::CriticalEdgeSplit) {
        uint32_t split_id =
            static_cast<uint32_t>(result.split_blocks.size());
        EdgeSplitBlock split;
        split.split_id = split_id;
        split.predecessor = predecessor;
        split.successor = successor;
        result.split_blocks.push_back(split);
        plan.insertion.split_index = split_id;
        plan.insertion.block =
            static_cast<BlockId>(cfg_.blocks.size() + split_id);
        plan.insertion.legal =
            isCriticalEdge(cfg_, predecessor, successor);
        plan.insertion.reason += "; allocated dedicated split block id " +
                                 std::to_string(plan.insertion.block);
      }
      if (!plan.insertion.legal) {
        result.ok = false;
      }

      std::vector<ParallelMove> parallel;
      for (const EdgeMoveRequest& request : plan.requests) {
        if (request.source != request.destination) {
          parallel.push_back(
              ParallelMove{request.destination, request.source});
        }
      }
      if (!parallel.empty()) {
        bool used_temp = false;
        bool used_swap = false;
        plan.moves = resolveParallelMoves(
            parallel, options_, &used_temp, &used_swap, &plan.temps);
        plan.used_temp = used_temp;
        plan.used_swap = used_swap;
        if (plan.moves.empty()) {
          plan.resolution_ok = false;
          plan.error = "parallel move resolver exceeded its step guard";
          result.ok = false;
        } else {
          plan.resolution_ok = true;
        }
      } else {
        plan.resolution_ok = true;
      }

      result.edges.push_back(std::move(plan));
    }
  }

  std::vector<std::string> verification =
      verifyEdgeResolution(result, &cfg_);
  if (!verification.empty()) {
    result.ok = false;
    result.error = verification.front();
  }
  return result;
}

SymbolicMoveCheck checkEdgePlanSymbolically(const EdgePlan& plan) {
  SymbolicMoveCheck check;
  std::map<Location, std::string> state;
  for (const EdgeMoveRequest& request : plan.requests) {
    std::string token = "v" + std::to_string(request.vreg);
    auto existing = state.find(request.source);
    if (existing != state.end() && existing->second != token) {
      check.error = "ambiguous symbolic source at " +
                    request.source.toString();
      return check;
    }
    state[request.source] = token;
  }

  for (const Move& move : plan.moves) {
    if (move.swap) {
      std::string& destination_value = state[move.destination];
      std::string& source_value = state[move.source];
      destination_value.swap(source_value);
    } else {
      state[move.destination] = state[move.source];
    }
  }

  for (const EdgeMoveRequest& request : plan.requests) {
    auto final_value = state.find(request.destination);
    std::string expected = "v" + std::to_string(request.vreg);
    if (final_value == state.end() || final_value->second != expected) {
      check.error = "edge for v" + std::to_string(request.vreg) +
                   " does not preserve its symbolic value";
      return check;
    }
  }
  check.ok = true;
  check.final_state = std::move(state);
  return check;
}

std::vector<std::string> verifyEdgeResolution(
    const EdgeResolutionResult& result, const CFG* cfg) {
  std::vector<std::string> issues;
  for (const EdgePlan& plan : result.edges) {
    if (!plan.resolution_ok) {
      issues.push_back("edge " + std::to_string(plan.predecessor) + "->" +
                       std::to_string(plan.successor) + ": " + plan.error);
    }
    if (!plan.insertion.legal) {
      issues.push_back("edge " + std::to_string(plan.predecessor) + "->" +
                       std::to_string(plan.successor) +
                       " has illegal insertion point");
    }
    if (plan.insertion.kind == InsertionKind::CriticalEdgeSplit) {
      uint32_t index = plan.insertion.split_index;
      if (index >= result.split_blocks.size()) {
        issues.push_back("critical edge " +
                         std::to_string(plan.predecessor) + "->" +
                         std::to_string(plan.successor) +
                         " has no split block");
      } else {
        const EdgeSplitBlock& split = result.split_blocks[index];
        if (split.predecessor != plan.predecessor ||
            split.successor != plan.successor) {
          issues.push_back("critical split block does not match edge");
        }
        if (cfg != nullptr &&
            !EdgeResolver::isCriticalEdge(*cfg, plan.predecessor,
                                          plan.successor)) {
          issues.push_back("recorded critical edge is not critical in CFG");
        }
      }
    }
    SymbolicMoveCheck symbolic = checkEdgePlanSymbolically(plan);
    if (!symbolic.ok) {
      issues.push_back("edge " + std::to_string(plan.predecessor) + "->" +
                       std::to_string(plan.successor) + ": " +
                       symbolic.error);
    }
  }
  return issues;
}

}  // namespace jit
