#ifndef BRAUN_SSA_HPP
#define BRAUN_SSA_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace braun {

// Binary arithmetic and comparison opcodes supported by the kernel.
enum class Op {
  Add,
  Sub,
  Mul,
  Div,
  Mod,
  And,
  Or,
  Xor,
  Shl,
  Shr,
  Eq,
  Ne,
  Lt,
  Le,
  Gt,
  Ge,
};

// Evaluates a binary instruction.  Comparisons return 0 or 1.
std::int64_t evaluate(Op op, std::int64_t lhs, std::int64_t rhs);

// Human readable opcode name (useful for diagnostics and tests).
std::string_view opName(Op op);

// Incremental Braun-style SSA construction.
//
// The builder is intentionally small and dependency free.  It performs no
// dominance-tree or dominance-frontier computation: blocks are sealed
// explicitly and unresolved reads are represented by placeholder phi nodes.
//
// The API is single-threaded and non-copyable.  Block and Value pointers
// remain stable for the lifetime of the builder.
class SSAConstruction {
 public:
  using VariableId = int;

  struct Block;

  struct Value {
    enum class Kind { Constant, Binary, Phi, Undef };

    struct Use {
      Value* user = nullptr;
      int slot = -1;  // index into user->inputs
    };

    Kind kind = Kind::Undef;
    int id = -1;

    // Constant payload.
    std::int64_t constant = 0;

    // Binary instruction payload.
    Op op = Op::Add;
    Block* block = nullptr;  // defining block (binary and phi values)

    // Phi payload.
    VariableId variable = -1;
    bool complete = true;  // false while a phi is still in incompletePhis

    // Operands.  For a binary value this always has two entries, for a phi
    // value it is parallel to block->preds, and constants have no operands.
    std::vector<Value*> inputs;

    // Reverse def-use information.  Every operand reference is tracked so
    // that phi rewrites can update all users in constant time per use.
    std::vector<Use> uses;

    bool alive = true;
    Value* replacement = nullptr;  // path-compressed redirect for dead phis
  };

  struct Block {
    int id = -1;
    std::string name;

    std::vector<Block*> preds;
    std::vector<Block*> succs;
    bool sealed = false;

    // Current definition of every variable at this block.
    std::unordered_map<VariableId, Value*> localDefs;

    // Pending phi nodes for variables read before the block was sealed.
    std::unordered_map<VariableId, Value*> incompletePhis;

    // Values created in this block, in creation order.
    std::vector<Value*> phiNodes;
    std::vector<Value*> instructions;
  };

  SSAConstruction();
  ~SSAConstruction() = default;

  SSAConstruction(const SSAConstruction&) = delete;
  SSAConstruction& operator=(const SSAConstruction&) = delete;
  SSAConstruction(SSAConstruction&&) = default;
  SSAConstruction& operator=(SSAConstruction&&) = default;

  // ------------------------------------------------------------------
  // Graph construction
  // ------------------------------------------------------------------

  Block* createBlock(std::string name = {});

  // Adds a directed control-flow edge.  A predecessor may not be added to
  // a block after sealBlock() has been called, and duplicate edges are
  // rejected because phi operands are aligned with preds.
  void addEdge(Block* from, Block* to);

  // ------------------------------------------------------------------
  // Values and variable definitions
  // ------------------------------------------------------------------

  // Constants are interned by value, which makes equal constants compare
  // equal during trivial-phi elimination.
  Value* constant(std::int64_t value);

  // The canonical undefined value.
  Value* undefinedValue() const { return undef_; }

  // Reads the current definition of a variable at block.  If no local
  // definition exists this follows the Braun incremental procedure:
  //   * unsealed block       -> placeholder phi, also recorded in
  //                            incompletePhis;
  //   * sealed, one pred     -> recurse into the predecessor;
  //   * sealed, several preds-> create an operand-less phi, write it to
  //                            localDefs to break cycles, then fill every
  //                            predecessor operand.
  // The returned value is canonical (dead phi redirects are followed).
  Value* readVariable(Block* block, VariableId variable);

  Value* writeConstant(Block* block, VariableId variable, std::int64_t value);

  Value* writeBinary(Block* block, VariableId variable, Op op, Value* lhs,
                     Value* rhs);

  // Assigns an existing value to a variable (a copy / alias definition).
  Value* writeValue(Block* block, VariableId variable, Value* value);

  // Declares that no more predecessor edges will be added to block and
  // fills all pending incomplete phi nodes.  Idempotent.
  void sealBlock(Block* block);

  // ------------------------------------------------------------------
  // Introspection
  // ------------------------------------------------------------------

  bool isSealed(const Block* block) const {
    return block != nullptr && block->sealed;
  }

  const std::vector<Block*>& predecessors(const Block* block) const;
  const std::vector<Block*>& successors(const Block* block) const;

  bool isPhi(const Value* value) const {
    return value != nullptr && value->kind == Value::Kind::Phi;
  }
  bool isConstant(const Value* value) const {
    return value != nullptr && value->kind == Value::Kind::Constant;
  }
  bool isBinary(const Value* value) const {
    return value != nullptr && value->kind == Value::Kind::Binary;
  }

  bool isAlive(const Value* value) const {
    return value != nullptr && value->alive;
  }

  // Follows redirect chains left by trivial-phi elimination / cyclic
  // collapse and path-compresses them.
  Value* resolve(Value* value) const;

  // Live, completely filled phi nodes in a block / in the whole graph.
  std::vector<Value*> livePhisIn(const Block* block) const;
  std::vector<Value*> livePhis() const;

  // Returns the phi operand corresponding to predecessor pred.
  Value* operandForPred(const Value* phi, const Block* pred) const;

  // True when all non-self operands denote the same value (undefined
  // operands are ignored; an all-undefined phi is also trivial).
  bool isTrivialPhi(const Value* phi) const;

  // True if any live phi is still trivial.  A correctly simplified graph
  // should return false.
  bool hasResidualTrivialPhi() const;

  std::size_t livePhiCount() const;
  std::size_t incompletePhiCount() const;
  std::size_t phiCreationCount() const { return phiCreations_; }
  std::size_t phiRemovalCount() const { return phiRemovals_; }
  std::size_t cycleCollapseCount() const { return cycleCollapses_; }

 private:
  // Core recursive construction routine (no fix-point simplification).
  Value* readVariableImpl(Block* block, VariableId variable);

  Value* makeValue(Value::Kind kind);
  Value* makePhi(Block* block, VariableId variable, bool complete);

  void setLocal(Block* block, VariableId variable, Value* value);

  // Use-list maintenance.
  void addUse(Value* operand, Value* user, int slot);
  void removeUse(Value* operand, Value* user, int slot);
  void setInput(Value* user, int slot, Value* operand);
  void pushInput(Value* user, Value* operand);

  // Phi simplification.
  Value* tryRemoveTrivialPhi(Value* phi);
  void replaceUsesOf(Value* oldValue, Value* newValue);
  void killValue(Value* value, Value* replacement);
  void simplifyToFixpoint();

  // SCC-based collapse of mutually recursive, externally uniform phi cycles.
  bool collapseRedundantCycles();
  bool dependsOn(const Value* value,
                 const std::unordered_map<const Value*, bool>& scc,
                 std::unordered_map<const Value*, bool>& visited) const;

  std::vector<Value*> completeLivePhis() const;

  std::vector<std::unique_ptr<Block>> blocks_;
  std::vector<std::unique_ptr<Value>> values_;
  std::unordered_map<std::int64_t, Value*> constants_;
  std::unordered_set<Value*> liveCompletePhis_;
  Value* undef_ = nullptr;

  int nextBlockId_ = 0;
  int nextValueId_ = 0;

  std::size_t phiCreations_ = 0;
  std::size_t phiRemovals_ = 0;
  std::size_t cycleCollapses_ = 0;

  bool simplifying_ = false;
  bool simplifyPending_ = false;
};

}  // namespace braun

#endif  // BRAUN_SSA_HPP
