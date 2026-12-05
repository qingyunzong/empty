#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace jit {

using VReg = uint32_t;
using PhysReg = uint32_t;
using BlockId = uint32_t;
using InstrId = uint32_t;
using Pos = uint64_t;
using SlotId = uint32_t;

constexpr Pos kInvalidPos = UINT64_MAX;
constexpr SlotId kInternalTempSlot = 0x7ffffffeU;
constexpr PhysReg kInvalidPhysReg = UINT32_MAX;

enum class LocKind : uint8_t { Reg, Stack };

struct Location {
  LocKind kind = LocKind::Reg;
  uint32_t index = 0;

  static Location reg(PhysReg id) { return Location{LocKind::Reg, id}; }
  static Location stack(SlotId slot) {
    return Location{LocKind::Stack, static_cast<uint32_t>(slot)};
  }

  bool isReg() const { return kind == LocKind::Reg; }
  bool isStack() const { return kind == LocKind::Stack; }
  PhysReg reg() const { return static_cast<PhysReg>(index); }
  SlotId slot() const { return static_cast<SlotId>(index); }
  std::string toString() const;

  bool operator==(const Location& other) const {
    return kind == other.kind && index == other.index;
  }
  bool operator!=(const Location& other) const { return !(*this == other); }
  bool operator<(const Location& other) const {
    if (kind != other.kind) {
      return static_cast<uint8_t>(kind) < static_cast<uint8_t>(other.kind);
    }
    return index < other.index;
  }
};

struct PhysRegInfo {
  PhysReg id = 0;
  std::string name;
  bool caller_saved = true;
  bool callee_saved = false;
  bool reserved = false;
};

enum class ConstraintKind : uint8_t { Clobber, Reserved, Fixed };

struct RegisterConstraint {
  PhysReg reg = 0;
  Pos begin = 0;
  Pos end = 0;
  ConstraintKind kind = ConstraintKind::Clobber;
  std::string reason;
};

struct RegisterFile {
  std::vector<PhysRegInfo> regs;
  std::vector<PhysReg> allocatable;
  std::vector<RegisterConstraint> constraints;
  std::optional<PhysReg> scratch;

  const PhysRegInfo* info(PhysReg id) const;
  bool isAllocatable(PhysReg id) const;
  bool overlapsConstraint(PhysReg reg, Pos begin, Pos end) const;
  bool compatibleWithSegment(PhysReg reg, Pos begin, Pos end) const;
};

struct LoopSpan {
  uint32_t loop_id = 0;
  uint32_t depth = 0;
  Pos begin = 0;
  Pos end = 0;
};

enum class UseRole : uint8_t { Def, Use, FixedUse };

struct UsePosition {
  Pos pos = 0;
  InstrId instruction = 0;
  UseRole role = UseRole::Use;
  uint32_t loop_depth = 0;
  uint32_t weight = 1;
  std::optional<PhysReg> fixed_reg;
};

struct LiveSegment {
  Pos begin = 0;
  Pos end = 0;
  uint32_t loop_depth = 0;
  uint32_t loop_id = 0;
};

struct LiveInterval {
  VReg vreg = 0;
  std::string name;
  std::vector<LiveSegment> segments;
  std::vector<UsePosition> uses;
  bool must_reside_in_register = false;
  std::optional<PhysReg> fixed_reg;
  uint64_t base_weight = 1;

  Pos begin() const;
  Pos end() const;
  bool empty() const;
  bool covers(Pos pos) const;
  bool overlapsSegment(const LiveSegment& other) const;
  bool overlaps(const LiveInterval& other) const;
  uint64_t spillWeight(uint64_t depth_factor = 10) const;
};

enum class OpCode : uint8_t {
  Nop,
  Copy,
  Add,
  Sub,
  Mul,
  And,
  Or,
  Xor,
  Cmp,
  Load,
  Store,
  Call,
  Return,
  Jump,
  Branch
};

struct Instruction {
  InstrId id = 0;
  BlockId block = 0;
  OpCode op = OpCode::Nop;
  std::vector<VReg> uses;
  std::optional<VReg> def;
  std::optional<PhysReg> fixed_def;
  std::vector<std::optional<PhysReg>> fixed_use_regs;
  std::vector<PhysReg> clobbers;
  std::string mnemonic;
};

struct Block {
  BlockId id = 0;
  std::string label;
  std::vector<InstrId> instructions;
  std::vector<BlockId> successors;
  std::vector<BlockId> predecessors;
  uint32_t loop_depth = 0;
  uint32_t loop_id = 0;
  bool entry = false;
};

struct CFG {
  std::vector<Block> blocks;
  std::vector<BlockId> linear_order;
  BlockId entry = 0;
  std::optional<BlockId> exit;

  Block& block(BlockId id);
  const Block& block(BlockId id) const;
  void addBlock(Block block);
  void addEdge(BlockId from, BlockId to);
  bool hasEdge(BlockId from, BlockId to) const;
};

struct BlockLayout {
  Pos begin = 0;
  Pos end = 0;
};

struct Layout {
  std::vector<BlockLayout> blocks;
  std::vector<Pos> instruction_pos;
};

struct Program {
  CFG cfg;
  std::vector<Instruction> instructions;
  RegisterFile registers;
  std::vector<VReg> must_register;
};

struct LivenessInfo {
  std::vector<LiveInterval> intervals;
  std::vector<std::set<VReg>> live_in;
  std::vector<std::set<VReg>> live_out;
  std::vector<LoopSpan> loops;
  Layout layout;
};

Layout buildLayout(const CFG& cfg, uint32_t instruction_count = 0);
LivenessInfo buildLiveness(const Program& program);
uint32_t loopDepthAt(const std::vector<LoopSpan>& loops, Pos pos);

enum class SplitReason : uint8_t {
  None,
  LifetimeHole,
  PressureCurrent,
  VictimPreemption,
  ClobberBoundary,
  FixedConstraint
};

enum class AllocationAction : uint8_t {
  FreeRegister,
  PreemptVictim,
  SpillCurrent,
  HoleSplit,
  CompleteExpire
};

struct SplitRecord {
  uint32_t sequence = 0;
  VReg vreg = 0;
  uint32_t fragment_id = 0;
  uint32_t prefix_id = UINT32_MAX;
  uint32_t suffix_id = UINT32_MAX;
  Pos position = 0;
  uint32_t loop_depth = 0;
  bool in_hole = false;
  bool outside_loop = false;
  SplitReason reason = SplitReason::None;
  std::optional<PhysReg> register_id;
  uint64_t victim_weight = 0;
  uint64_t current_weight = 0;
  std::string detail;
};

struct AllocationDecision {
  Pos at = 0;
  VReg vreg = 0;
  uint32_t fragment_id = 0;
  AllocationAction action = AllocationAction::FreeRegister;
  std::optional<PhysReg> reg;
  std::optional<SlotId> slot;
  uint64_t weight = 0;
  std::string detail;
};

struct RangeAllocation {
  uint32_t fragment_id = 0;
  VReg vreg = 0;
  std::vector<LiveSegment> segments;
  Location location;
  uint64_t weight = 0;
  bool fixed = false;
};

struct AllocationResult {
  bool ok = false;
  std::string error;
  std::vector<RangeAllocation> ranges;
  std::vector<SplitRecord> splits;
  std::vector<AllocationDecision> decisions;
  std::vector<Location> spill_slots;
  uint32_t stack_slot_count = 0;

  std::optional<Location> locationAt(VReg vreg, Pos pos) const;
  std::optional<Location> locationAtEntry(VReg vreg, const Layout& layout,
                                         BlockId block) const;
  std::optional<Location> locationAtExit(VReg vreg, const Layout& layout,
                                         BlockId block) const;
  std::vector<std::string> validate(
      const RegisterFile& file,
      const std::vector<LiveInterval>& original) const;
};

struct AllocatorOptions {
  uint64_t loop_depth_factor = 10;
  bool allow_preemption = true;
  bool heuristic_split = true;
  uint32_t max_iterations = 200000;
};

class LinearScanAllocator {
 public:
  LinearScanAllocator(RegisterFile file, AllocatorOptions options = {});

  AllocationResult allocate(const std::vector<LiveInterval>& intervals,
                            const std::vector<LoopSpan>& loops = {});

 private:
  struct Fragment {
    uint32_t id = 0;
    LiveInterval interval;
    uint64_t weight = 0;
    std::optional<Location> assigned;
  };

  struct SplitCandidate {
    Pos position = 0;
    uint32_t depth_after = 0;
    bool in_hole = false;
    bool loop_exit = false;
  };

  RegisterFile file_;
  AllocatorOptions options_;
  std::vector<LoopSpan> loops_;
  std::vector<Fragment> fragments_;
  std::vector<uint32_t> unhandled_;
  std::set<uint32_t> active_;
  std::set<uint32_t> inactive_;
  AllocationResult result_;
  uint32_t next_slot_ = 0;
  uint32_t split_sequence_ = 0;
  uint32_t iteration_ = 0;

  void resetState();
  uint32_t addFragment(LiveInterval interval);
  void insertUnhandled(uint32_t id);
  bool fragmentLess(uint32_t left, uint32_t right) const;
  void recordDecision(const AllocationDecision& decision);
  SlotId newStackSlot();
  std::vector<PhysReg> candidateRegisters(const Fragment& fragment) const;
  std::optional<SplitCandidate> chooseSplitPosition(const Fragment& fragment) const;
  void advanceActive(Pos cursor);
  void splitAtHole(uint32_t id, Pos cursor);
  uint32_t splitFragmentAt(uint32_t id, Pos position, SplitReason reason,
                          std::optional<PhysReg> reg, uint64_t victim_weight,
                          uint64_t current_weight, const std::string& detail);
  void assignFragment(uint32_t id, Location location, AllocationAction action,
                       const std::string& detail);
  void spillCurrent(uint32_t current_id);
  void preemptVictim(uint32_t victim_id, uint32_t current_id);
  void buildResult();
};

enum class InsertionKind : uint8_t {
  PredecessorTail,
  SuccessorEntry,
  CriticalEdgeSplit
};

struct InsertionPoint {
  InsertionKind kind = InsertionKind::PredecessorTail;
  BlockId block = 0;
  Pos position = 0;
  uint32_t split_index = UINT32_MAX;
  bool legal = false;
  std::string reason;
};

struct ParallelMove {
  Location destination;
  Location source;
};

struct Move {
  Location destination;
  Location source;
  bool swap = false;
  std::string toString() const;
};

struct EdgeMoveRequest {
  BlockId predecessor = 0;
  BlockId successor = 0;
  VReg vreg = 0;
  Location source;
  Location destination;
};

struct EdgeSplitBlock {
  uint32_t split_id = 0;
  BlockId predecessor = 0;
  BlockId successor = 0;
};

struct EdgePlan {
  BlockId predecessor = 0;
  BlockId successor = 0;
  std::vector<EdgeMoveRequest> requests;
  InsertionPoint insertion;
  std::vector<Move> moves;
  bool resolution_ok = false;
  bool used_temp = false;
  bool used_swap = false;
  std::vector<Location> temps;
  std::string error;
};

struct EdgeResolutionResult {
  std::vector<EdgePlan> edges;
  std::vector<EdgeSplitBlock> split_blocks;
  bool ok = false;
  std::string error;
};

struct MoveResolveOptions {
  std::optional<Location> temp;
  bool allow_swap = true;
};

class EdgeResolver {
 public:
  EdgeResolver(const CFG& cfg, const Layout& layout,
                const LivenessInfo& liveness,
                const AllocationResult& allocation,
                MoveResolveOptions options = {});

  EdgeResolutionResult resolve();
  static bool isCriticalEdge(const CFG& cfg, BlockId predecessor,
                             BlockId successor);
  static InsertionPoint selectInsertion(const CFG& cfg, const Layout& layout,
                                        BlockId predecessor, BlockId successor);
  static std::vector<Move> resolveParallelMoves(
      const std::vector<ParallelMove>& moves,
      const MoveResolveOptions& options,
      bool* used_temp = nullptr,
      bool* used_swap = nullptr,
      std::vector<Location>* temps = nullptr);

 private:
  const CFG& cfg_;
  const Layout& layout_;
  const LivenessInfo& liveness_;
  const AllocationResult& allocation_;
  MoveResolveOptions options_;
  std::vector<EdgeSplitBlock> split_blocks_;
};

struct SymbolicMoveCheck {
  bool ok = false;
  std::string error;
  std::map<Location, std::string> final_state;
};

SymbolicMoveCheck checkEdgePlanSymbolically(const EdgePlan& plan);
std::vector<std::string> verifyEdgeResolution(const EdgeResolutionResult& result,
                                              const CFG* cfg = nullptr);

std::string toString(SplitReason reason);
std::string toString(AllocationAction action);

}  // namespace jit
