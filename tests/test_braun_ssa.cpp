#include "braun_ssa.hpp"

#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

[[noreturn]] void fail(const std::string& message) {
  throw std::runtime_error(message);
}

void require(bool condition, const std::string& message) {
  if (!condition) fail(message);
}

struct Env {
  std::map<int, std::int64_t> values;

  bool has(int variable) const { return values.find(variable) != values.end(); }

  std::int64_t get(int variable) const {
    auto it = values.find(variable);
    if (it == values.end()) {
      fail("source variable " + std::to_string(variable) + " is undefined");
    }
    return it->second;
  }

  void set(int variable, std::int64_t value) { values[variable] = value; }
};

std::string envToString(const Env& env) {
  std::ostringstream out;
  out << '{';
  bool first = true;
  for (const auto& entry : env.values) {
    if (!first) out << ", ";
    first = false;
    out << entry.first << '=' << entry.second;
  }
  out << '}';
  return out.str();
}

struct Operand {
  bool isConstant = false;
  int variable = -1;
  std::int64_t constant = 0;

  static Operand var(int v) {
    Operand operand;
    operand.variable = v;
    return operand;
  }

  static Operand imm(std::int64_t c) {
    Operand operand;
    operand.isConstant = true;
    operand.constant = c;
    return operand;
  }
};

std::int64_t operandValue(const Operand& operand, const Env& env) {
  return operand.isConstant ? operand.constant : env.get(operand.variable);
}

enum class SrcKind { Constant, Copy, Binary };

struct SrcOp {
  SrcKind kind = SrcKind::Constant;
  int dst = -1;
  std::int64_t constant = 0;
  Operand lhs;
  Operand rhs;
  braun::Op op = braun::Op::Add;
};

SrcOp makeConstant(int dst, std::int64_t value) {
  SrcOp op;
  op.kind = SrcKind::Constant;
  op.dst = dst;
  op.constant = value;
  return op;
}

SrcOp makeCopy(int dst, Operand src) {
  SrcOp op;
  op.kind = SrcKind::Copy;
  op.dst = dst;
  op.lhs = src;
  return op;
}

SrcOp makeBinary(int dst, braun::Op code, Operand lhs, Operand rhs) {
  SrcOp op;
  op.kind = SrcKind::Binary;
  op.dst = dst;
  op.op = code;
  op.lhs = lhs;
  op.rhs = rhs;
  return op;
}

struct TestBlock {
  std::string name;
  braun::SSAConstruction::Block* block = nullptr;
  std::vector<SrcOp> ops;
  std::vector<braun::SSAConstruction::Value*> results;
  std::function<TestBlock*(const Env&)> next;
};

struct Program {
  braun::SSAConstruction ssa;
  std::deque<TestBlock> blocks;
  TestBlock* entry = nullptr;
  int maxSteps = 100000;

  TestBlock* addBlock(const std::string& name) {
    blocks.emplace_back();
    TestBlock* testBlock = &blocks.back();
    testBlock->name = name;
    testBlock->block = ssa.createBlock(name);
    if (entry == nullptr) entry = testBlock;
    return testBlock;
  }

  void addEdge(TestBlock* from, TestBlock* to) {
    ssa.addEdge(from->block, to->block);
  }

  braun::SSAConstruction::Value* operandValue(
      TestBlock* block, const Operand& operand) {
    if (operand.isConstant) return ssa.constant(operand.constant);
    return ssa.readVariable(block->block, operand.variable);
  }

  braun::SSAConstruction::Value* addOp(TestBlock* block, const SrcOp& op) {
    block->ops.push_back(op);
    braun::SSAConstruction::Value* result = nullptr;
    switch (op.kind) {
      case SrcKind::Constant:
        result = ssa.writeConstant(block->block, op.dst, op.constant);
        break;
      case SrcKind::Copy:
        result =
            ssa.writeValue(block->block, op.dst,
                           operandValue(block, op.lhs));
        break;
      case SrcKind::Binary: {
        auto* lhs = operandValue(block, op.lhs);
        auto* rhs = operandValue(block, op.rhs);
        result = ssa.writeBinary(block->block, op.dst, op.op, lhs, rhs);
        break;
      }
    }
    block->results.push_back(ssa.resolve(result));
    return result;
  }

  void seal(const std::vector<TestBlock*>& order) {
    for (TestBlock* block : order) ssa.sealBlock(block->block);
  }
};

std::int64_t applySourceOp(const SrcOp& op, Env& env) {
  switch (op.kind) {
    case SrcKind::Constant:
      env.set(op.dst, op.constant);
      return op.constant;
    case SrcKind::Copy: {
      const std::int64_t value = operandValue(op.lhs, env);
      env.set(op.dst, value);
      return value;
    }
    case SrcKind::Binary: {
      const std::int64_t lhs = operandValue(op.lhs, env);
      const std::int64_t rhs = operandValue(op.rhs, env);
      const std::int64_t value = braun::evaluate(op.op, lhs, rhs);
      env.set(op.dst, value);
      return value;
    }
  }
  fail("unknown source op");
}

struct TraceEntry {
  TestBlock* block = nullptr;
  std::vector<std::int64_t> results;
  Env env;
  TestBlock* next = nullptr;
};

std::vector<TraceEntry> executeSource(Program& program, Env env) {
  std::vector<TraceEntry> trace;
  TestBlock* current = program.entry;
  if (current == nullptr) fail("program has no entry block");

  int steps = 0;
  while (current != nullptr) {
    if (++steps > program.maxSteps) fail("source execution step limit reached");
    TraceEntry entry;
    entry.block = current;
    for (const SrcOp& op : current->ops) {
      entry.results.push_back(applySourceOp(op, env));
    }
    entry.env = env;
    entry.next = current->next ? current->next(env) : nullptr;
    trace.push_back(entry);
    current = trace.back().next;
  }
  return trace;
}

std::int64_t ssaValueOf(
    braun::SSAConstruction::Value* value,
    const std::unordered_map<braun::SSAConstruction::Value*, std::int64_t>&
        runtime,
    const braun::SSAConstruction& ssa, std::size_t step) {
  value = ssa.resolve(value);
  if (value == nullptr || value == ssa.undefinedValue()) {
    fail("undefined SSA value encountered at step " + std::to_string(step));
  }
  if (value->kind == braun::SSAConstruction::Value::Kind::Constant) {
    return value->constant;
  }
  auto it = runtime.find(value);
  if (it == runtime.end()) {
    fail("SSA value " + std::to_string(value->id) +
         " was used before it was evaluated at step " + std::to_string(step));
  }
  return it->second;
}

Env executeAndVerifySSA(Program& program,
                        const std::vector<TraceEntry>& trace, Env env) {
  std::unordered_map<braun::SSAConstruction::Value*, std::int64_t> runtime;
  braun::SSAConstruction::Block* previous = nullptr;

  std::size_t step = 0;
  for (const TraceEntry& entry : trace) {
    ++step;
    TestBlock* testBlock = entry.block;
    braun::SSAConstruction::Block* block = testBlock->block;

    // Resolve every live phi at block entry using the operand belonging to
    // the concrete predecessor edge taken by the source interpreter.
    if (previous != nullptr) {
      for (auto* phi : program.ssa.livePhisIn(block)) {
        auto* operand = program.ssa.operandForPred(phi, previous);
        require(operand != nullptr,
                "phi in block " + testBlock->name +
                    " has no operand for predecessor block " +
                    (previous->name.empty() ? std::to_string(previous->id)
                                            : previous->name));
        const std::int64_t value = ssaValueOf(operand, runtime, program.ssa, step);
        runtime[phi] = value;
        env.set(phi->variable, value);
      }
    }

    require(entry.results.size() == testBlock->ops.size(),
            "trace / operation count mismatch in block " + testBlock->name);

    for (std::size_t i = 0; i < testBlock->ops.size(); ++i) {
      const SrcOp& op = testBlock->ops[i];
      auto* value = program.ssa.resolve(testBlock->results[i]);
      if (value == nullptr || value == program.ssa.undefinedValue()) {
        fail("operation produced an undefined SSA value in block " +
             testBlock->name);
      }

      std::int64_t actual = 0;
      switch (value->kind) {
        case braun::SSAConstruction::Value::Kind::Constant:
          actual = value->constant;
          break;
        case braun::SSAConstruction::Value::Kind::Binary: {
          const std::int64_t lhs =
              ssaValueOf(value->inputs[0], runtime, program.ssa, step);
          const std::int64_t rhs =
              ssaValueOf(value->inputs[1], runtime, program.ssa, step);
          actual = braun::evaluate(value->op, lhs, rhs);
          break;
        }
        case braun::SSAConstruction::Value::Kind::Phi:
          actual = ssaValueOf(value, runtime, program.ssa, step);
          break;
        case braun::SSAConstruction::Value::Kind::Undef:
          fail("operation produced the undefined SSA value in block " +
               testBlock->name);
      }

      runtime[value] = actual;
      env.set(op.dst, actual);

      require(actual == entry.results[i],
              "semantic mismatch in block " + testBlock->name + ", op " +
                  std::to_string(i) + ": source=" +
                  std::to_string(entry.results[i]) + " ssa=" +
                  std::to_string(actual));
    }

    require(env.values == entry.env.values,
            "environment mismatch after block " + testBlock->name +
                ": source=" + envToString(entry.env) + " ssa=" +
                envToString(env));

    TestBlock* ssaNext = testBlock->next ? testBlock->next(env) : nullptr;
    require(ssaNext == entry.next,
            "control-flow mismatch after block " + testBlock->name);

    previous = block;
  }
  return env;
}

void verifyClean(const Program& program, std::size_t expectedLivePhis) {
  require(!program.ssa.hasResidualTrivialPhi(),
          "graph still contains a trivial phi");
  require(program.ssa.incompletePhiCount() == 0,
          "graph still contains incomplete phis");
  require(program.ssa.livePhiCount() == expectedLivePhis,
          "unexpected live phi count: expected " +
              std::to_string(expectedLivePhis) + ", got " +
              std::to_string(program.ssa.livePhiCount()));
}

void runProgram(Program& program, Env start, std::size_t expectedLivePhis) {
  const auto trace = executeSource(program, start);
  const Env finalEnv = executeAndVerifySSA(program, trace, start);
  verifyClean(program, expectedLivePhis);
  (void)finalEnv;
}

// -------------------------------------------------------------------------
// Test 1: diamond with two different definitions at the join.
// -------------------------------------------------------------------------
void testDiamondDifferentValues() {
  enum { X = 1, Y = 2, FLAG = 3 };
  Program program;
  auto* entry = program.addBlock("entry");
  auto* thenBlock = program.addBlock("then");
  auto* elseBlock = program.addBlock("else");
  auto* join = program.addBlock("join");

  program.addEdge(entry, thenBlock);
  program.addEdge(entry, elseBlock);
  program.addEdge(thenBlock, join);
  program.addEdge(elseBlock, join);

  program.addOp(entry, makeConstant(X, 0));
  program.addOp(thenBlock,
                makeBinary(X, braun::Op::Add, Operand::var(X), Operand::imm(100)));
  program.addOp(elseBlock,
                makeBinary(X, braun::Op::Add, Operand::var(X), Operand::imm(200)));
  program.addOp(join,
                makeBinary(Y, braun::Op::Add, Operand::var(X), Operand::imm(1)));

  entry->next = [=](const Env& env) {
    return env.get(FLAG) != 0 ? thenBlock : elseBlock;
  };
  thenBlock->next = [=](const Env&) { return join; };
  elseBlock->next = [=](const Env&) { return join; };

  // Seal in reverse topological order to exercise placeholder resolution.
  program.seal({join, thenBlock, elseBlock, entry});

  Env start;
  start.set(FLAG, 1);
  runProgram(program, start, 1);
  start.set(FLAG, 0);
  runProgram(program, start, 1);
}

// -------------------------------------------------------------------------
// Test 2: diamond where both arms define the same interned constant.
// -------------------------------------------------------------------------
void testDiamondSameValue() {
  enum { X = 1, Y = 2, FLAG = 3 };
  Program program;
  auto* entry = program.addBlock("entry");
  auto* thenBlock = program.addBlock("then");
  auto* elseBlock = program.addBlock("else");
  auto* join = program.addBlock("join");

  program.addEdge(entry, thenBlock);
  program.addEdge(entry, elseBlock);
  program.addEdge(thenBlock, join);
  program.addEdge(elseBlock, join);

  program.addOp(entry, makeConstant(X, 0));
  program.addOp(thenBlock, makeConstant(X, 7));
  program.addOp(elseBlock, makeConstant(X, 7));
  program.addOp(join,
                makeBinary(Y, braun::Op::Add, Operand::var(X), Operand::imm(1)));

  entry->next = [=](const Env& env) {
    return env.get(FLAG) != 0 ? thenBlock : elseBlock;
  };
  thenBlock->next = [=](const Env&) { return join; };
  elseBlock->next = [=](const Env&) { return join; };

  program.seal({entry, thenBlock, elseBlock, join});

  Env start;
  start.set(FLAG, 1);
  runProgram(program, start, 0);
  start.set(FLAG, 0);
  runProgram(program, start, 0);
}

// -------------------------------------------------------------------------
// Test 3: nested loops with loop-carried i, j and sum variables.
//
//   entry         i = 0, sum = 0
//   outer_header  while i < 3
//   outer_body    j = 0
//   inner_header  while j < 2
//   inner_body    sum += i; j += 1
//   outer_latch   i += 1
//   outer_exit    out = sum
//
// The expected result is 0+0+1+1+2+2 = 6.
// -------------------------------------------------------------------------
void testNestedLoops() {
  enum { I = 1, J = 2, SUM = 3, OUT = 4 };
  Program program;
  auto* entry = program.addBlock("entry");
  auto* outerHeader = program.addBlock("outer_header");
  auto* outerBody = program.addBlock("outer_body");
  auto* innerHeader = program.addBlock("inner_header");
  auto* innerBody = program.addBlock("inner_body");
  auto* outerLatch = program.addBlock("outer_latch");
  auto* outerExit = program.addBlock("outer_exit");

  program.addEdge(entry, outerHeader);
  program.addEdge(outerHeader, outerBody);
  program.addEdge(outerHeader, outerExit);
  program.addEdge(outerBody, innerHeader);
  program.addEdge(innerHeader, innerBody);
  program.addEdge(innerHeader, outerLatch);
  program.addEdge(innerBody, innerHeader);
  program.addEdge(outerLatch, outerHeader);

  program.addOp(entry, makeConstant(I, 0));
  program.addOp(entry, makeConstant(SUM, 0));
  program.addOp(outerBody, makeConstant(J, 0));
  program.addOp(innerBody,
                makeBinary(SUM, braun::Op::Add, Operand::var(SUM),
                           Operand::var(I)));
  program.addOp(innerBody,
                makeBinary(J, braun::Op::Add, Operand::var(J), Operand::imm(1)));
  program.addOp(outerLatch,
                makeBinary(I, braun::Op::Add, Operand::var(I), Operand::imm(1)));
  program.addOp(outerExit, makeCopy(OUT, Operand::var(SUM)));

  entry->next = [=](const Env&) { return outerHeader; };
  outerHeader->next = [=](const Env& env) {
    return env.get(I) < 3 ? outerBody : outerExit;
  };
  outerBody->next = [=](const Env&) { return innerHeader; };
  innerHeader->next = [=](const Env& env) {
    return env.get(J) < 2 ? innerBody : outerLatch;
  };
  innerBody->next = [=](const Env&) { return innerHeader; };
  outerLatch->next = [=](const Env&) { return outerHeader; };

  // Deliberately non-topological sealing order.
  program.seal(
      {outerExit, innerBody, outerLatch, innerHeader, outerBody, outerHeader,
       entry});

  Env start;
  runProgram(program, start, 4);

  Env finalEnv = executeSource(program, start).back().env;
  require(finalEnv.get(OUT) == 6,
          "nested loop produced " + std::to_string(finalEnv.get(OUT)) +
              " instead of 6");
}

// -------------------------------------------------------------------------
// Test 4: two-entry irreducible graph.
//
//        entry
//        /   |
//       B <-> C
//        |   /
//        (exit only from C)
//
// B and C are both loop entries.  No variable is modified in the loop, so
// the two phis mutually reference each other but must collapse to entry's
// value 5.  The source program additionally computes y in B and z in C.
// -------------------------------------------------------------------------
void testIrreducibleRedundantPhiCycle() {
  enum { X = 1, Y = 2, Z = 3, OUT = 4, FLAG = 5 };
  Program program;
  auto* entry = program.addBlock("entry");
  auto* b = program.addBlock("B");
  auto* c = program.addBlock("C");
  auto* exit = program.addBlock("exit");

  program.addEdge(entry, b);
  program.addEdge(entry, c);
  program.addEdge(b, c);
  program.addEdge(c, b);
  program.addEdge(c, exit);

  program.addOp(entry, makeConstant(X, 5));
  program.addOp(b,
                makeBinary(Y, braun::Op::Add, Operand::var(X), Operand::imm(1)));
  program.addOp(c,
                makeBinary(Z, braun::Op::Add, Operand::var(X), Operand::imm(2)));
  program.addOp(exit,
                makeBinary(OUT, braun::Op::Add, Operand::var(Z),
                           Operand::var(X)));

  entry->next = [=](const Env& env) {
    return env.get(FLAG) != 0 ? c : b;
  };
  b->next = [=](const Env&) { return c; };
  // On the direct-entry path, B has not executed yet, so Y is absent and we
  // stay in the loop for one iteration.  On the other path Y is present.
  c->next = [=](const Env& env) { return env.has(Y) ? exit : b; };

  program.seal({exit, c, b, entry});

  Env start;
  start.set(FLAG, 0);  // entry -> B -> C -> exit
  runProgram(program, start, 0);
  start.set(FLAG, 1);  // entry -> C -> B -> C -> exit
  runProgram(program, start, 0);
}

// -------------------------------------------------------------------------
// Test 5: the same two-entry irreducible graph, but X is loop carried.
// The phis are genuinely different and must not be collapsed.
// -------------------------------------------------------------------------
void testIrreducibleLoopCarriedValues() {
  enum { X = 1, OUT = 2, FLAG = 3 };
  Program program;
  auto* entry = program.addBlock("entry");
  auto* b = program.addBlock("B");
  auto* c = program.addBlock("C");
  auto* exit = program.addBlock("exit");

  program.addEdge(entry, b);
  program.addEdge(entry, c);
  program.addEdge(b, c);
  program.addEdge(c, b);
  program.addEdge(c, exit);

  program.addOp(entry, makeConstant(X, 5));
  program.addOp(b,
                makeBinary(X, braun::Op::Add, Operand::var(X), Operand::imm(1)));
  program.addOp(c,
                makeBinary(X, braun::Op::Add, Operand::var(X), Operand::imm(2)));
  program.addOp(exit,
                makeBinary(OUT, braun::Op::Add, Operand::var(X), Operand::imm(1)));

  entry->next = [=](const Env& env) {
    return env.get(FLAG) != 0 ? c : b;
  };
  b->next = [=](const Env&) { return c; };
  // The direct-entry path visits C once (x becomes 7), then B, then C again
  // (x becomes 10) and exits.  The other path exits after its first C.
  c->next = [=](const Env& env) { return env.get(X) == 7 ? b : exit; };

  program.seal({entry, c, b, exit});

  Env start;
  start.set(FLAG, 0);  // entry -> B -> C -> exit, out = 8 + 1 = 9
  runProgram(program, start, 2);
  start.set(FLAG, 1);  // entry -> C -> B -> C -> exit, out = 10 + 1 = 11
  runProgram(program, start, 2);
}

// -------------------------------------------------------------------------
// Test 6: nested irreducible cycles.  The inner two-entry cycle C <-> D has
// the outer phi of B as its external origin; the outer cycle A <-> B has
// the constant from entry as its origin.  SCC collapse must resolve both
// cycles, independent of the order in which the blocks are sealed.
// -------------------------------------------------------------------------
void testNestedIrreducibleCycles() {
  enum { X = 1, Y = 2, Z = 3, W = 4, V = 5, OUT = 6, FLAG = 7 };
  Program program;
  auto* entry = program.addBlock("entry");
  auto* a = program.addBlock("A");
  auto* b = program.addBlock("B");
  auto* c = program.addBlock("C");
  auto* d = program.addBlock("D");
  auto* exit = program.addBlock("exit");

  program.addEdge(entry, a);
  program.addEdge(entry, b);
  program.addEdge(a, b);
  program.addEdge(b, a);
  program.addEdge(b, c);
  program.addEdge(b, d);
  program.addEdge(c, d);
  program.addEdge(d, c);
  program.addEdge(d, exit);

  program.addOp(entry, makeConstant(X, 5));
  program.addOp(a,
                makeBinary(Y, braun::Op::Add, Operand::var(X), Operand::imm(1)));
  program.addOp(b,
                makeBinary(Z, braun::Op::Add, Operand::var(X), Operand::imm(2)));
  program.addOp(c,
                makeBinary(W, braun::Op::Add, Operand::var(X), Operand::imm(3)));
  program.addOp(d,
                makeBinary(V, braun::Op::Add, Operand::var(X), Operand::imm(4)));
  program.addOp(exit,
                makeBinary(OUT, braun::Op::Add, Operand::var(X),
                           Operand::imm(10)));

  entry->next = [=](const Env& env) {
    return env.get(FLAG) != 0 ? b : a;
  };
  a->next = [=](const Env&) { return b; };
  b->next = [=](const Env& env) { return env.get(FLAG) != 0 ? d : c; };
  c->next = [=](const Env&) { return d; };
  // Entering D directly, W has not been produced yet, so C is visited once
  // before exiting.  On the other path C already produced W.
  d->next = [=](const Env& env) { return env.has(W) ? exit : c; };

  program.seal({exit, d, c, b, a, entry});

  Env start;
  start.set(FLAG, 0);  // entry -> A -> B -> C -> D -> exit
  runProgram(program, start, 0);
  start.set(FLAG, 1);  // entry -> B -> D -> C -> D -> exit
  runProgram(program, start, 0);

  require(program.ssa.cycleCollapseCount() == 2,
          "expected two irreducible phi-cycle collapses, got " +
              std::to_string(program.ssa.cycleCollapseCount()));
}

// -------------------------------------------------------------------------
// Test 7: API invariants (pending phi registration, idempotent sealing,
// duplicate-edge rejection, and rejection of predecessors for sealed blocks).
// -------------------------------------------------------------------------
void testApiInvariants() {
  enum { X = 1 };
  Program program;
  auto* entry = program.addBlock("entry");
  auto* a = program.addBlock("a");
  auto* unused = program.addBlock("unused");

  program.addEdge(entry, a);
  program.addEdge(entry, unused);
  program.addOp(entry, makeConstant(X, 10));

  auto* read = program.ssa.readVariable(a->block, X);
  require(read != program.ssa.undefinedValue(),
          "read in unsealed block unexpectedly produced undefined");
  require(program.ssa.incompletePhiCount() == 1,
          "placeholder phi was not registered in incompletePhis");

  const std::size_t removalsBefore = program.ssa.phiRemovalCount();
  program.seal({a});
  require(program.ssa.incompletePhiCount() == 0,
          "sealBlock did not consume incompletePhis");
  require(!program.ssa.hasResidualTrivialPhi(),
          "single-predecessor placeholder phi survived sealing");
  require(program.ssa.phiRemovalCount() == removalsBefore + 1,
          "expected exactly one placeholder phi removal");

  program.seal({a});  // idempotent
  require(program.ssa.phiRemovalCount() == removalsBefore + 1,
          "second sealBlock on an already sealed block changed the graph");

  bool duplicateRejected = false;
  try {
    program.addEdge(entry, unused);  // already present
  } catch (const std::invalid_argument&) {
    duplicateRejected = true;
  }
  require(duplicateRejected, "duplicate edge was not rejected");

  bool sealedPredecessorRejected = false;
  try {
    program.addEdge(unused, a);  // a is sealed
  } catch (const std::logic_error&) {
    sealedPredecessorRejected = true;
  }
  require(sealedPredecessorRejected,
          "predecessor added to a sealed block was not rejected");
}

// -------------------------------------------------------------------------
// Test 8: a block with a self edge.  On the back edge the phi operand must
// be the block's final definition, not the block-entry phi itself.
// -------------------------------------------------------------------------
void testSelfLoop() {
  enum { X = 1, OUT = 2 };
  Program program;
  auto* entry = program.addBlock("entry");
  auto* loop = program.addBlock("loop");
  auto* exit = program.addBlock("exit");

  program.addEdge(entry, loop);
  program.addEdge(loop, loop);
  program.addEdge(loop, exit);

  program.addOp(entry, makeConstant(X, 0));
  program.addOp(loop,
                makeBinary(X, braun::Op::Add, Operand::var(X), Operand::imm(1)));
  program.addOp(exit, makeCopy(OUT, Operand::var(X)));

  entry->next = [=](const Env&) { return loop; };
  loop->next = [=](const Env& env) { return env.get(X) < 3 ? loop : exit; };

  program.seal({exit, loop, entry});

  Env start;
  runProgram(program, start, 1);
  const Env finalEnv = executeSource(program, start).back().env;
  require(finalEnv.get(OUT) == 3,
          "self-loop produced " + std::to_string(finalEnv.get(OUT)) +
              " instead of 3");
}

// -------------------------------------------------------------------------
// Test 9: undefined operands.  A phi with one real operand and one undefined
// operand collapses to the real operand; a phi whose operands are all
// undefined collapses to the undefined value.
// -------------------------------------------------------------------------
void testUndefinedOperands() {
  enum { X = 1 };
  {
    Program program;
    auto* entry = program.addBlock("entry");
    auto* t = program.addBlock("t");
    auto* f = program.addBlock("f");
    auto* join = program.addBlock("join");

    program.addEdge(entry, t);
    program.addEdge(entry, f);
    program.addEdge(t, join);
    program.addEdge(f, join);

    program.addOp(t, makeConstant(X, 2));
    program.seal({entry, t, f, join});

    auto* value = program.ssa.readVariable(join->block, X);
    require(value == program.ssa.constant(2),
            "phi(2, undef) did not collapse to the real operand");
    require(program.ssa.livePhiCount() == 0,
            "trivial phi with an undefined operand survived");
  }

  {
    Program program;
    auto* entry = program.addBlock("entry");
    auto* join = program.addBlock("join");
    program.addEdge(entry, join);
    program.seal({entry, join});
    auto* value = program.ssa.readVariable(join->block, X);
    require(value == program.ssa.undefinedValue(),
            "all-undefined phi did not collapse to undefined");
    require(program.ssa.livePhiCount() == 0,
            "all-undefined phi survived simplification");
  }
}

struct TestCase {
  const char* name;
  void (*run)();
};

}  // namespace

int main() {
  const std::vector<TestCase> tests = {
      {"diamond_different_values", testDiamondDifferentValues},
      {"diamond_same_value", testDiamondSameValue},
      {"nested_loops", testNestedLoops},
      {"irreducible_redundant_phi_cycle", testIrreducibleRedundantPhiCycle},
      {"irreducible_loop_carried_values", testIrreducibleLoopCarriedValues},
      {"nested_irreducible_cycles", testNestedIrreducibleCycles},
      {"api_invariants", testApiInvariants},
      {"self_loop", testSelfLoop},
      {"undefined_operands", testUndefinedOperands},
  };

  int failures = 0;
  for (const TestCase& test : tests) {
    try {
      test.run();
      std::cout << "[PASS] " << test.name << '\n';
    } catch (const std::exception& error) {
      ++failures;
      std::cout << "[FAIL] " << test.name << ": " << error.what() << '\n';
    }
  }

  if (failures != 0) {
    std::cout << failures << " test(s) failed\n";
    return 1;
  }
  std::cout << "All " << tests.size() << " tests passed\n";
  return 0;
}
