#include "jit/linear_scan.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using namespace jit;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                            \
  do {                                                                             \
    ++g_checks;                                                                    \
    if (!(condition)) {                                                            \
      ++g_failures;                                                                \
      std::cerr << "CHECK failed: " << #condition << " at " << __FILE__ << ":"    \
                << __LINE__ << '\n';                                               \
    }                                                                              \
  } while (0)

#define CHECK_EQ(actual, expected)                                                 \
  do {                                                                             \
    ++g_checks;                                                                    \
    auto check_actual = (actual);                                                  \
    auto check_expected = (expected);                                               \
    if (!(check_actual == check_expected)) {                                       \
      ++g_failures;                                                                \
      std::cerr << "CHECK_EQ failed: " << #actual << " == " << #expected            \
                << " at " << __FILE__ << ":" << __LINE__ << '\n';                  \
    }                                                                              \
  } while (0)

RegisterFile makeGeneralRegisterFile(uint32_t count) {
  RegisterFile file;
  for (uint32_t id = 0; id < count; ++id) {
    PhysRegInfo reg;
    reg.id = id;
    reg.name = "r" + std::to_string(id);
    reg.caller_saved = id < count / 2;
    reg.callee_saved = id >= count / 2;
    file.regs.push_back(reg);
    file.allocatable.push_back(id);
  }
  PhysRegInfo scratch;
  scratch.id = 100;
  scratch.name = "r100";
  scratch.reserved = true;
  file.regs.push_back(scratch);
  file.scratch = 100;
  return file;
}

RegisterFile makeCallRegisterFile() {
  RegisterFile file;
  const char* names[] = {"rax", "rcx", "rdx", "rsi", "rbx", "rbp",
                         "r12", "r13"};
  for (uint32_t id = 0; id < 8; ++id) {
    PhysRegInfo reg;
    reg.id = id;
    reg.name = names[id];
    reg.caller_saved = id < 4;
    reg.callee_saved = id >= 4;
    file.regs.push_back(reg);
    file.allocatable.push_back(id);
  }
  PhysRegInfo scratch;
  scratch.id = 8;
  scratch.name = "r8";
  scratch.reserved = true;
  file.regs.push_back(scratch);
  file.scratch = 8;
  return file;
}

InstrId addInstruction(Program& program, BlockId block, OpCode op,
                       std::vector<VReg> uses = {},
                       std::optional<VReg> def = std::nullopt,
                       std::string mnemonic = "") {
  Instruction instruction;
  instruction.id = static_cast<InstrId>(program.instructions.size());
  instruction.block = block;
  instruction.op = op;
  instruction.uses = std::move(uses);
  instruction.def = def;
  instruction.mnemonic = std::move(mnemonic);
  program.instructions.push_back(std::move(instruction));
  program.cfg.blocks[block].instructions.push_back(
      program.instructions.back().id);
  return program.instructions.back().id;
}

void printIssues(const std::vector<std::string>& issues) {
  for (const std::string& issue : issues) {
    std::cerr << "  issue: " << issue << '\n';
  }
}

void test_parallel_move_cycles_and_symbolic_checks() {
  std::cout << "[test] parallel move cycles and symbolic resolution\n";

  std::vector<EdgeMoveRequest> swap_requests = {
      {0, 1, 0, Location::reg(2), Location::reg(1)},
      {0, 1, 1, Location::reg(1), Location::reg(2)}};
  std::vector<ParallelMove> swap_moves = {
      {Location::reg(1), Location::reg(2)},
      {Location::reg(2), Location::reg(1)}};
  bool used_swap = false;
  std::vector<Move> resolved_swap = EdgeResolver::resolveParallelMoves(
      swap_moves, MoveResolveOptions{}, nullptr, &used_swap);
  CHECK_EQ(resolved_swap.size(), 1U);
  CHECK(resolved_swap.size() == 1 && resolved_swap.front().swap);
  CHECK(used_swap);

  EdgePlan swap_plan;
  swap_plan.requests = swap_requests;
  swap_plan.moves = resolved_swap;
  swap_plan.resolution_ok = true;
  SymbolicMoveCheck swap_check = checkEdgePlanSymbolically(swap_plan);
  CHECK(swap_check.ok);
  if (!swap_check.ok) {
    std::cerr << swap_check.error << '\n';
  }

  MoveResolveOptions temp_options{Location::reg(8), false};
  bool used_temp = false;
  std::vector<Location> temps;
  std::vector<Move> resolved_temp = EdgeResolver::resolveParallelMoves(
      swap_moves, temp_options, &used_temp, nullptr, &temps);
  CHECK(used_temp);
  CHECK_EQ(resolved_temp.size(), 3U);
  CHECK(resolved_temp[0].destination == Location::reg(8));
  CHECK(resolved_temp[0].source == Location::reg(2));
  CHECK(resolved_temp[1].destination == Location::reg(2));
  CHECK(resolved_temp[1].source == Location::reg(1));
  CHECK(resolved_temp[2].destination == Location::reg(1));
  CHECK(resolved_temp[2].source == Location::reg(8));
  EdgePlan temp_plan;
  temp_plan.requests = swap_requests;
  temp_plan.moves = resolved_temp;
  temp_plan.resolution_ok = true;
  SymbolicMoveCheck temp_check = checkEdgePlanSymbolically(temp_plan);
  CHECK(temp_check.ok);

  std::vector<EdgeMoveRequest> three_requests = {
      {0, 2, 0, Location::reg(3), Location::reg(1)},
      {0, 2, 1, Location::reg(1), Location::reg(2)},
      {0, 2, 2, Location::reg(2), Location::reg(3)}};
  std::vector<ParallelMove> three_moves = {
      {Location::reg(1), Location::reg(3)},
      {Location::reg(2), Location::reg(1)},
      {Location::reg(3), Location::reg(2)}};
  std::vector<Move> resolved_three = EdgeResolver::resolveParallelMoves(
      three_moves, MoveResolveOptions{Location::reg(9), false});
  CHECK_EQ(resolved_three.size(), 4U);
  EdgePlan three_plan;
  three_plan.requests = three_requests;
  three_plan.moves = resolved_three;
  three_plan.resolution_ok = true;
  CHECK(checkEdgePlanSymbolically(three_plan).ok);

  std::mt19937 rng(20261206U);
  for (uint32_t iteration = 0; iteration < 300; ++iteration) {
    uint32_t count = 2U + static_cast<uint32_t>(rng() % 7U);
    std::vector<uint32_t> permutation(count);
    std::iota(permutation.begin(), permutation.end(), 0U);
    std::shuffle(permutation.begin(), permutation.end(), rng);

    std::vector<EdgeMoveRequest> requests;
    std::vector<ParallelMove> moves;
    for (uint32_t vreg = 0; vreg < count; ++vreg) {
      Location source = Location::reg(20 + vreg);
      Location destination = Location::reg(20 + permutation[vreg]);
      requests.push_back({0, 1, vreg, source, destination});
      moves.push_back({destination, source});
    }
    MoveResolveOptions options{Location::reg(99), (rng() & 1U) != 0};
    std::vector<Move> resolved =
        EdgeResolver::resolveParallelMoves(moves, options);
    EdgePlan plan;
    plan.requests = requests;
    plan.moves = resolved;
    plan.resolution_ok = !resolved.empty();
    SymbolicMoveCheck check = checkEdgePlanSymbolically(plan);
    if (!check.ok) {
      CHECK(check.ok);
      std::cerr << "random permutation failed iteration " << iteration
                << ": resolved=" << resolved.size()
                << " error=" << check.error << '\n';
      for (const Move& move : resolved) {
        std::cerr << "  " << move.toString() << '\n';
      }
    }
  }
}

void test_lifetime_hole_reuse() {
  std::cout << "[test] lifetime hole reuse\n";
  RegisterFile file = makeGeneralRegisterFile(2);

  LiveInterval long_with_hole;
  long_with_hole.vreg = 0;
  long_with_hole.name = "v0";
  long_with_hole.segments = {{0, 10, 0, 0}, {20, 30, 0, 0}};
  long_with_hole.uses = {
      {0, 0, UseRole::Def, 0, 1, std::nullopt},
      {25, 1, UseRole::Use, 0, 1, std::nullopt}};

  LiveInterval hole_value;
  hole_value.vreg = 1;
  hole_value.name = "v1";
  hole_value.segments = {{10, 20, 0, 0}};
  hole_value.uses = {{15, 2, UseRole::Use, 0, 1, std::nullopt}};

  std::vector<LiveInterval> intervals = {long_with_hole, hole_value};
  LinearScanAllocator allocator(file);
  AllocationResult result = allocator.allocate(intervals);
  CHECK(result.ok);
  if (!result.ok) {
    std::cerr << result.error << '\n';
    return;
  }
  std::vector<std::string> issues = result.validate(file, intervals);
  CHECK(issues.empty());
  printIssues(issues);

  bool hole_split_found = false;
  for (const SplitRecord& split : result.splits) {
    if (split.reason == SplitReason::LifetimeHole) {
      hole_split_found = true;
      CHECK_EQ(split.position, 20U);
    }
  }
  CHECK(hole_split_found);

  CHECK_EQ(result.locationAt(0, 5), Location::reg(0));
  CHECK_EQ(result.locationAt(1, 15), Location::reg(0));
  CHECK_EQ(result.locationAt(0, 25), Location::reg(0));
  CHECK(!result.locationAt(0, 15).has_value());
}

void test_fixed_register_preemption() {
  std::cout << "[test] fixed register constraint\n";
  RegisterFile file = makeGeneralRegisterFile(2);

  LiveInterval ordinary;
  ordinary.vreg = 0;
  ordinary.segments = {{0, 20, 0, 0}};
  ordinary.uses = {{0, 0, UseRole::Def, 0, 1, std::nullopt}};

  LiveInterval fixed_value;
  fixed_value.vreg = 1;
  fixed_value.segments = {{5, 10, 0, 0}};
  fixed_value.uses = {
      {7, 1, UseRole::FixedUse, 0, 1, std::optional<PhysReg>(0)}};
  fixed_value.fixed_reg = 0;
  fixed_value.must_reside_in_register = true;

  std::vector<LiveInterval> intervals = {ordinary, fixed_value};
  LinearScanAllocator allocator(file);
  AllocationResult result = allocator.allocate(intervals);
  CHECK(result.ok);
  std::vector<std::string> issues = result.validate(file, intervals);
  CHECK(issues.empty());
  printIssues(issues);

  CHECK_EQ(result.locationAt(1, 7), Location::reg(0));
  CHECK_EQ(result.locationAt(0, 3), Location::reg(0));
  CHECK_EQ(result.locationAt(0, 15), Location::reg(1));
  bool preemption_found = false;
  for (const SplitRecord& split : result.splits) {
    if (split.reason == SplitReason::VictimPreemption &&
        split.register_id == 0) {
      preemption_found = true;
      CHECK_EQ(split.position, 5U);
    }
  }
  CHECK(preemption_found);
}

void test_call_clobber_avoidance() {
  std::cout << "[test] call clobber register avoidance\n";
  Program program;
  program.registers = makeCallRegisterFile();

  Block block;
  block.id = 0;
  block.label = "call_site";
  block.entry = true;
  program.cfg.addBlock(block);
  program.cfg.entry = 0;
  program.cfg.linear_order = {0};

  for (VReg vreg = 0; vreg < 6; ++vreg) {
    addInstruction(program, 0, OpCode::Copy, {}, vreg,
                    "define v" + std::to_string(vreg));
  }
  InstrId call = addInstruction(program, 0, OpCode::Call, {}, std::nullopt,
                                "caller-saved clobber");
  program.instructions[call].clobbers = {0, 1, 2, 3};
  for (VReg vreg = 0; vreg < 6; ++vreg) {
    addInstruction(program, 0, OpCode::Add, {vreg}, std::nullopt,
                    "use after call v" + std::to_string(vreg));
  }
  addInstruction(program, 0, OpCode::Return, {0, 1, 2, 3, 4, 5},
                std::nullopt, "return live values");

  LivenessInfo liveness = buildLiveness(program);
  Pos call_position = liveness.layout.instruction_pos[call];
  for (PhysReg reg = 0; reg < 4; ++reg) {
    program.registers.constraints.push_back(
        {reg, call_position, call_position + 1, ConstraintKind::Clobber,
         "call clobbers caller-saved " + program.registers.info(reg)->name});
  }

  LinearScanAllocator allocator(program.registers);
  AllocationResult result =
      allocator.allocate(liveness.intervals, liveness.loops);
  CHECK(result.ok);
  if (!result.ok) {
    std::cerr << result.error << '\n';
    return;
  }
  std::vector<std::string> issues =
      result.validate(program.registers, liveness.intervals);
  CHECK(issues.empty());
  printIssues(issues);
  CHECK(result.stack_slot_count >= 4U);

  for (VReg vreg = 0; vreg < 6; ++vreg) {
    std::optional<Location> at_call =
        result.locationAt(vreg, call_position);
    CHECK(at_call.has_value());
    if (at_call.has_value() && at_call->isReg()) {
      CHECK(at_call->reg() >= 4U);
    }
  }

  EdgeResolver resolver(program.cfg, liveness.layout, liveness, result,
                       MoveResolveOptions{Location::reg(8), true});
  EdgeResolutionResult edges = resolver.resolve();
  CHECK(edges.ok);
  std::vector<std::string> edge_issues =
      verifyEdgeResolution(edges, &program.cfg);
  CHECK(edge_issues.empty());
  printIssues(edge_issues);
}

void test_critical_edge_cycle_integration() {
  std::cout << "[test] critical edge cycle integration\n";
  CFG cfg;
  for (BlockId id = 0; id < 5; ++id) {
    Block block;
    block.id = id;
    block.label = "block" + std::to_string(id);
    cfg.addBlock(block);
  }
  cfg.linear_order = {0, 1, 2, 3, 4};
  cfg.addEdge(0, 1);
  cfg.addEdge(0, 2);
  cfg.addEdge(2, 3);
  cfg.addEdge(3, 1);
  cfg.addEdge(1, 4);

  Layout layout = buildLayout(cfg);
  LivenessInfo liveness;
  liveness.layout = layout;
  liveness.live_in.resize(cfg.blocks.size());
  liveness.live_out.resize(cfg.blocks.size());
  liveness.live_out[0].insert(VReg{0});
  liveness.live_out[0].insert(VReg{1});
  liveness.live_in[1].insert(VReg{0});
  liveness.live_in[1].insert(VReg{1});

  AllocationResult allocation;
  allocation.ok = true;
  auto add_range = [&](VReg vreg, Pos begin, Pos end, Location location) {
    RangeAllocation range;
    range.fragment_id = static_cast<uint32_t>(allocation.ranges.size());
    range.vreg = vreg;
    range.segments.push_back({begin, end, 0, 0});
    range.location = location;
    allocation.ranges.push_back(range);
  };
  add_range(0, 0, 1, Location::reg(2));
  add_range(1, 0, 1, Location::reg(1));
  add_range(0, 1, 2, Location::reg(1));
  add_range(1, 1, 2, Location::reg(2));

  EdgeResolver swap_resolver(
      cfg, layout, liveness, allocation,
      MoveResolveOptions{Location::reg(8), true});
  EdgeResolutionResult swap_edges = swap_resolver.resolve();
  CHECK(swap_edges.ok);
  std::vector<std::string> swap_issues =
      verifyEdgeResolution(swap_edges, &cfg);
  CHECK(swap_issues.empty());
  printIssues(swap_issues);

  const EdgePlan* swap_critical = nullptr;
  for (const EdgePlan& plan : swap_edges.edges) {
    if (plan.predecessor == 0 && plan.successor == 1) {
      swap_critical = &plan;
    }
  }
  CHECK(swap_critical != nullptr);
  if (swap_critical != nullptr) {
    CHECK(swap_critical->insertion.kind ==
          InsertionKind::CriticalEdgeSplit);
    CHECK(swap_critical->insertion.legal);
    CHECK_EQ(swap_critical->moves.size(), 1U);
    CHECK(swap_critical->moves.front().swap);
    CHECK(swap_critical->used_swap);
    SymbolicMoveCheck check = checkEdgePlanSymbolically(*swap_critical);
    CHECK(check.ok);
  }

  EdgeResolver temp_resolver(
      cfg, layout, liveness, allocation,
      MoveResolveOptions{Location::reg(8), false});
  EdgeResolutionResult temp_edges = temp_resolver.resolve();
  CHECK(temp_edges.ok);
  std::vector<std::string> temp_issues =
      verifyEdgeResolution(temp_edges, &cfg);
  CHECK(temp_issues.empty());
  printIssues(temp_issues);
  const EdgePlan* temp_critical = nullptr;
  for (const EdgePlan& plan : temp_edges.edges) {
    if (plan.predecessor == 0 && plan.successor == 1) {
      temp_critical = &plan;
    }
  }
  CHECK(temp_critical != nullptr);
  if (temp_critical != nullptr) {
    CHECK(temp_critical->used_temp);
    CHECK_EQ(temp_critical->moves.size(), 3U);
    CHECK(checkEdgePlanSymbolically(*temp_critical).ok);
  }
}

struct NestedLoopPipeline {
  Program program;
  LivenessInfo liveness;
  AllocationResult allocation;
  EdgeResolutionResult edges;
};

NestedLoopPipeline buildNestedLoopPipeline() {
  NestedLoopPipeline pipeline;
  Program& program = pipeline.program;
  program.registers = makeGeneralRegisterFile(6);
  program.registers.scratch = 100;

  auto make_block = [&](BlockId id, std::string label, uint32_t depth,
                        uint32_t loop_id, bool entry = false) {
    Block block;
    block.id = id;
    block.label = std::move(label);
    block.loop_depth = depth;
    block.loop_id = loop_id;
    block.entry = entry;
    program.cfg.addBlock(std::move(block));
  };
  make_block(0, "entry", 0, 0, true);
  make_block(1, "outer_header", 1, 1);
  make_block(2, "inner_header", 2, 2);
  make_block(3, "inner_body", 2, 2);
  make_block(4, "inner_exit_outer_body", 1, 1);
  make_block(5, "outer_exit", 0, 0);
  program.cfg.entry = 0;
  program.cfg.linear_order = {0, 1, 2, 3, 4, 5};

  program.cfg.addEdge(0, 1);
  program.cfg.addEdge(1, 2);
  program.cfg.addEdge(1, 5);
  program.cfg.addEdge(2, 3);
  program.cfg.addEdge(2, 4);
  program.cfg.addEdge(3, 2);
  program.cfg.addEdge(4, 1);

  for (VReg vreg = 0; vreg < 16; ++vreg) {
    addInstruction(program, 0, OpCode::Copy, {}, vreg,
                   "initialized pressure value v" + std::to_string(vreg));
  }
  addInstruction(program, 0, OpCode::Jump, {}, std::nullopt, "to outer");

  addInstruction(program, 1, OpCode::Branch, {}, std::nullopt,
                 "outer condition");

  for (VReg vreg = 8; vreg < 16; ++vreg) {
    addInstruction(program, 2, OpCode::Add, {vreg}, std::nullopt,
                   "loop-carried use v" + std::to_string(vreg));
  }
  addInstruction(program, 2, OpCode::Branch, {}, std::nullopt,
                 "inner condition");

  for (VReg vreg = 0; vreg < 8; ++vreg) {
    addInstruction(program, 3, OpCode::Mul, {vreg}, std::nullopt,
                   "hot outer invariant use v" + std::to_string(vreg));
  }
  for (VReg vreg = 8; vreg < 16; ++vreg) {
    addInstruction(program, 3, OpCode::Add, {vreg}, vreg,
                   "loop-carried definition/use v" + std::to_string(vreg));
  }
  addInstruction(program, 3, OpCode::Jump, {}, std::nullopt,
                 "inner back edge");

  addInstruction(program, 4, OpCode::Nop, {}, std::nullopt,
                 "inner exit");
  addInstruction(program, 4, OpCode::Jump, {}, std::nullopt,
                 "outer back edge");

  std::vector<VReg> return_values;
  for (VReg vreg = 0; vreg < 8; ++vreg) {
    return_values.push_back(vreg);
  }
  addInstruction(program, 5, OpCode::Return, return_values, std::nullopt,
                 "all pressure values live out");

  pipeline.liveness = buildLiveness(program);
  LinearScanAllocator allocator(program.registers);
  pipeline.allocation =
      allocator.allocate(pipeline.liveness.intervals, pipeline.liveness.loops);
  EdgeResolver resolver(program.cfg, pipeline.liveness.layout,
                        pipeline.liveness, pipeline.allocation,
                        MoveResolveOptions{Location::reg(100), true});
  pipeline.edges = resolver.resolve();
  return pipeline;
}

void test_nested_loop_high_pressure_pipeline() {
  std::cout << "[test] nested loop high-pressure CFG pipeline\n";
  NestedLoopPipeline pipeline = buildNestedLoopPipeline();
  const AllocationResult& result = pipeline.allocation;
  const EdgeResolutionResult& edges = pipeline.edges;

  CHECK(result.ok);
  if (!result.ok) {
    std::cerr << result.error << '\n';
  }
  std::vector<std::string> allocation_issues =
      result.validate(pipeline.program.registers,
                       pipeline.liveness.intervals);
  CHECK(allocation_issues.empty());
  printIssues(allocation_issues);

  CHECK(result.splits.size() >= 4U);
  bool weighted_split_in_loop = false;
  bool pressure_or_preempt_split = false;
  for (const SplitRecord& split : result.splits) {
    if (split.loop_depth > 0 || split.in_hole || split.outside_loop) {
      weighted_split_in_loop = true;
    }
    if (split.reason == SplitReason::PressureCurrent ||
        split.reason == SplitReason::VictimPreemption ||
        split.reason == SplitReason::LifetimeHole) {
      pressure_or_preempt_split = true;
    }
    std::cout << "  split v" << split.vreg << " at " << split.position
              << " reason=" << toString(split.reason)
              << " depth=" << split.loop_depth
              << " hole=" << (split.in_hole ? 1 : 0)
              << " outside=" << (split.outside_loop ? 1 : 0) << '\n';
  }
  CHECK(weighted_split_in_loop);
  CHECK(pressure_or_preempt_split);

  CHECK(edges.ok);
  std::vector<std::string> edge_issues =
      verifyEdgeResolution(edges, &pipeline.program.cfg);
  CHECK(edge_issues.empty());
  printIssues(edge_issues);

  bool critical_edge_checked = false;
  size_t total_moves = 0;
  size_t symbolic_checks = 0;
  for (const EdgePlan& plan : edges.edges) {
    total_moves += plan.moves.size();
    SymbolicMoveCheck symbolic = checkEdgePlanSymbolically(plan);
    ++symbolic_checks;
    if (!symbolic.ok) {
      CHECK(false);
      std::cerr << "symbolic edge failure " << plan.predecessor << "->"
                << plan.successor << ": " << symbolic.error << '\n';
    }
    if (plan.predecessor == 1 && plan.successor == 2) {
      critical_edge_checked = true;
      CHECK(plan.insertion.kind == InsertionKind::CriticalEdgeSplit);
      CHECK(plan.insertion.legal);
      CHECK(plan.insertion.split_index < edges.split_blocks.size());
      const EdgeSplitBlock& split =
          edges.split_blocks[plan.insertion.split_index];
      CHECK_EQ(split.predecessor, 1U);
      CHECK_EQ(split.successor, 2U);
      CHECK_EQ(plan.requests.size(), 16U);
    }
    std::cout << "  edge " << plan.predecessor << "->" << plan.successor
              << " requests=" << plan.requests.size()
              << " moves=" << plan.moves.size()
              << " insertion=" << static_cast<int>(plan.insertion.kind)
              << " swap=" << (plan.used_swap ? 1 : 0)
              << " temp=" << (plan.used_temp ? 1 : 0) << '\n';
    for (const Move& move : plan.moves) {
      std::cout << "    " << move.toString() << '\n';
    }
  }
  CHECK(critical_edge_checked);
  CHECK(total_moves >= 1U);
  CHECK(symbolic_checks >= pipeline.program.cfg.blocks.size());

  for (BlockId block = 0; block < pipeline.program.cfg.blocks.size();
       ++block) {
    for (VReg vreg = 0; vreg < 16; ++vreg) {
      std::optional<Location> entry =
          result.locationAtEntry(vreg, pipeline.liveness.layout, block);
      std::optional<Location> exit =
          result.locationAtExit(vreg, pipeline.liveness.layout, block);
      if (pipeline.liveness.live_in[block].count(vreg) != 0) {
        CHECK(entry.has_value());
      }
      if (pipeline.liveness.live_out[block].count(vreg) != 0) {
        CHECK(exit.has_value());
      }
    }
  }
}

void test_deterministic_repeated_allocation() {
  std::cout << "[test] deterministic repeated allocation\n";
  NestedLoopPipeline first = buildNestedLoopPipeline();
  NestedLoopPipeline second = buildNestedLoopPipeline();
  CHECK_EQ(first.allocation.ranges.size(), second.allocation.ranges.size());
  CHECK_EQ(first.allocation.splits.size(), second.allocation.splits.size());
  for (size_t index = 0; index < first.allocation.ranges.size(); ++index) {
    CHECK_EQ(first.allocation.ranges[index].location,
             second.allocation.ranges[index].location);
    CHECK_EQ(first.allocation.ranges[index].segments.size(),
             second.allocation.ranges[index].segments.size());
  }
  for (size_t index = 0; index < first.edges.edges.size(); ++index) {
    CHECK_EQ(first.edges.edges[index].moves.size(),
             second.edges.edges[index].moves.size());
  }
}

void test_random_allocation_invariants() {
  std::cout << "[test] random allocation invariants\n";
  std::mt19937 rng(424242U);
  for (uint32_t iteration = 0; iteration < 1000; ++iteration) {
    uint32_t register_count = 1U + static_cast<uint32_t>(rng() % 5U);
    RegisterFile file = makeGeneralRegisterFile(register_count);
    uint32_t vreg_count = 1U + static_cast<uint32_t>(rng() % 12U);
    std::vector<LiveInterval> intervals;

    for (VReg vreg = 0; vreg < vreg_count; ++vreg) {
      LiveInterval interval;
      interval.vreg = vreg;
      interval.name = "v" + std::to_string(vreg);
      uint32_t segment_count = 1U + static_cast<uint32_t>(rng() % 3U);
      Pos cursor = 0;
      for (uint32_t segment_index = 0; segment_index < segment_count;
           ++segment_index) {
        Pos begin = cursor + static_cast<Pos>(rng() % 5U);
        Pos length = 1U + static_cast<Pos>(rng() % 8U);
        Pos end = begin + length;
        uint32_t depth = static_cast<uint32_t>(rng() % 3U);
        interval.segments.push_back({begin, end, depth, 1U});
        UsePosition use;
        use.pos = begin + static_cast<Pos>(rng() % length);
        use.instruction = static_cast<InstrId>(vreg * 16U + segment_index);
        use.role = UseRole::Use;
        use.loop_depth = depth;
        use.weight = 1U + static_cast<uint32_t>(rng() % 3U);
        interval.uses.push_back(use);
        cursor = end;
      }
      std::sort(interval.uses.begin(), interval.uses.end(),
                [](const UsePosition& left, const UsePosition& right) {
                  return left.pos < right.pos;
                });
      intervals.push_back(std::move(interval));
    }

    LinearScanAllocator allocator(file);
    AllocationResult result = allocator.allocate(intervals);
    if (!result.ok) {
      CHECK(result.ok);
      std::cerr << "random allocation iteration " << iteration
                << " failed: " << result.error << '\n';
      return;
    }
    std::vector<std::string> issues = result.validate(file, intervals);
    if (!issues.empty()) {
      CHECK(issues.empty());
      std::cerr << "random allocation iteration " << iteration
                << " register_count=" << register_count
                << " vreg_count=" << vreg_count << '\n';
      printIssues(issues);
      return;
    }
  }
}

}  // namespace

int main() {
  test_parallel_move_cycles_and_symbolic_checks();
  test_lifetime_hole_reuse();
  test_fixed_register_preemption();
  test_call_clobber_avoidance();
  test_critical_edge_cycle_integration();
  test_nested_loop_high_pressure_pipeline();
  test_deterministic_repeated_allocation();
  test_random_allocation_invariants();

  std::cout << "\nchecks=" << g_checks << " failures=" << g_failures << '\n';
  if (g_failures != 0) {
    return EXIT_FAILURE;
  }
  std::cout << "all linear-scan tests passed\n";
  return EXIT_SUCCESS;
}
