#include "braun_ssa.hpp"

#include <algorithm>
#include <functional>
#include <limits>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace braun {

namespace {

std::uint64_t asUnsigned(std::int64_t value) {
  return static_cast<std::uint64_t>(value);
}

std::int64_t asSigned(std::uint64_t value) {
  return static_cast<std::int64_t>(value);
}

}  // namespace

std::int64_t evaluate(Op op, std::int64_t lhs, std::int64_t rhs) {
  switch (op) {
    case Op::Add:
      return asSigned(asUnsigned(lhs) + asUnsigned(rhs));
    case Op::Sub:
      return asSigned(asUnsigned(lhs) - asUnsigned(rhs));
    case Op::Mul:
      return asSigned(asUnsigned(lhs) * asUnsigned(rhs));
    case Op::Div:
      if (rhs == 0) throw std::domain_error("integer division by zero");
      if (lhs == std::numeric_limits<std::int64_t>::min() && rhs == -1) {
        return std::numeric_limits<std::int64_t>::min();
      }
      return lhs / rhs;
    case Op::Mod:
      if (rhs == 0) throw std::domain_error("integer modulo by zero");
      if (lhs == std::numeric_limits<std::int64_t>::min() && rhs == -1) {
        return 0;
      }
      return lhs % rhs;
    case Op::And:
      return asSigned(asUnsigned(lhs) & asUnsigned(rhs));
    case Op::Or:
      return asSigned(asUnsigned(lhs) | asUnsigned(rhs));
    case Op::Xor:
      return asSigned(asUnsigned(lhs) ^ asUnsigned(rhs));
    case Op::Shl:
      if (rhs < 0 || rhs >= 64) throw std::domain_error("invalid shift count");
      return asSigned(asUnsigned(lhs) << rhs);
    case Op::Shr:
      if (rhs < 0 || rhs >= 64) throw std::domain_error("invalid shift count");
      if (rhs == 0 || lhs >= 0) {
        return asSigned(asUnsigned(lhs) >> rhs);
      }
      return asSigned((asUnsigned(lhs) >> rhs) |
                      (~std::uint64_t{0} << (64 - rhs)));
    case Op::Eq:
      return lhs == rhs ? 1 : 0;
    case Op::Ne:
      return lhs != rhs ? 1 : 0;
    case Op::Lt:
      return lhs < rhs ? 1 : 0;
    case Op::Le:
      return lhs <= rhs ? 1 : 0;
    case Op::Gt:
      return lhs > rhs ? 1 : 0;
    case Op::Ge:
      return lhs >= rhs ? 1 : 0;
  }
  throw std::invalid_argument("unknown opcode");
}

std::string_view opName(Op op) {
  switch (op) {
    case Op::Add:
      return "add";
    case Op::Sub:
      return "sub";
    case Op::Mul:
      return "mul";
    case Op::Div:
      return "div";
    case Op::Mod:
      return "mod";
    case Op::And:
      return "and";
    case Op::Or:
      return "or";
    case Op::Xor:
      return "xor";
    case Op::Shl:
      return "shl";
    case Op::Shr:
      return "shr";
    case Op::Eq:
      return "eq";
    case Op::Ne:
      return "ne";
    case Op::Lt:
      return "lt";
    case Op::Le:
      return "le";
    case Op::Gt:
      return "gt";
    case Op::Ge:
      return "ge";
  }
  return "?";
}

SSAConstruction::SSAConstruction() {
  undef_ = makeValue(Value::Kind::Undef);
  undef_->constant = 0;
}

SSAConstruction::Value* SSAConstruction::makeValue(Value::Kind kind) {
  auto value = std::make_unique<Value>();
  value->kind = kind;
  value->id = nextValueId_++;
  Value* raw = value.get();
  values_.push_back(std::move(value));
  return raw;
}

SSAConstruction::Value* SSAConstruction::makePhi(Block* block,
                                                 VariableId variable,
                                                 bool complete) {
  Value* phi = makeValue(Value::Kind::Phi);
  phi->block = block;
  phi->variable = variable;
  phi->complete = complete;
  block->phiNodes.push_back(phi);
  if (complete) liveCompletePhis_.insert(phi);
  ++phiCreations_;
  return phi;
}

SSAConstruction::Block* SSAConstruction::createBlock(std::string name) {
  auto block = std::make_unique<Block>();
  block->id = nextBlockId_++;
  block->name = std::move(name);
  Block* raw = block.get();
  blocks_.push_back(std::move(block));
  return raw;
}

void SSAConstruction::addEdge(Block* from, Block* to) {
  if (from == nullptr || to == nullptr) {
    throw std::invalid_argument("addEdge requires two blocks");
  }
  if (to->sealed) {
    throw std::logic_error("cannot add a predecessor to a sealed block");
  }
  if (std::find(from->succs.begin(), from->succs.end(), to) !=
      from->succs.end()) {
    throw std::invalid_argument("duplicate control-flow edge");
  }
  from->succs.push_back(to);
  to->preds.push_back(from);
}

SSAConstruction::Value* SSAConstruction::constant(std::int64_t value) {
  auto it = constants_.find(value);
  if (it != constants_.end()) return it->second;
  Value* c = makeValue(Value::Kind::Constant);
  c->constant = value;
  constants_.emplace(value, c);
  return c;
}

SSAConstruction::Value* SSAConstruction::resolve(Value* value) const {
  if (value == nullptr) return nullptr;
  Value* root = value;
  while (root->replacement != nullptr) root = root->replacement;
  Value* current = value;
  while (current->replacement != nullptr) {
    Value* next = current->replacement;
    current->replacement = root;
    current = next;
  }
  return root;
}

const std::vector<SSAConstruction::Block*>& SSAConstruction::predecessors(
    const Block* block) const {
  if (block == nullptr) throw std::invalid_argument("null block");
  return block->preds;
}

const std::vector<SSAConstruction::Block*>& SSAConstruction::successors(
    const Block* block) const {
  if (block == nullptr) throw std::invalid_argument("null block");
  return block->succs;
}

void SSAConstruction::setLocal(Block* block, VariableId variable, Value* value) {
  block->localDefs[variable] = resolve(value);
}

SSAConstruction::Value* SSAConstruction::readVariable(Block* block,
                                                      VariableId variable) {
  if (block == nullptr) throw std::invalid_argument("readVariable: null block");

  Value* result = nullptr;
  auto it = block->localDefs.find(variable);
  if (it != block->localDefs.end()) {
    result = resolve(it->second);
  } else {
    result = readVariableImpl(block, variable);
  }

  if (simplifyPending_) simplifyToFixpoint();
  return resolve(result);
}

SSAConstruction::Value* SSAConstruction::readVariableImpl(Block* block,
                                                          VariableId variable) {
  auto it = block->localDefs.find(variable);
  if (it != block->localDefs.end()) return resolve(it->second);

  Value* value = nullptr;

  if (!block->sealed) {
    // The predecessor set may still grow, so the read cannot be resolved yet.
    value = makePhi(block, variable, /*complete=*/false);
    block->incompletePhis[variable] = value;
    setLocal(block, variable, value);
    return value;
  }

  if (block->preds.empty()) {
    setLocal(block, variable, undef_);
    return undef_;
  }

  if (block->preds.size() == 1) {
    value = readVariableImpl(block->preds.front(), variable);
    setLocal(block, variable, value);
    return resolve(value);
  }

  // Multiple predecessors and the block is sealed.  Install the phi in the
  // local definition table *before* recursing so that a back edge sees this
  // phi instead of recursing forever.
  value = makePhi(block, variable, /*complete=*/false);
  setLocal(block, variable, value);
  for (Block* pred : block->preds) {
    pushInput(value, readVariableImpl(pred, variable));
  }
  value->complete = true;
  liveCompletePhis_.insert(value);
  simplifyPending_ = true;
  Value* simplified = tryRemoveTrivialPhi(value);
  setLocal(block, variable, simplified);
  return resolve(simplified);
}

SSAConstruction::Value* SSAConstruction::writeConstant(Block* block,
                                                       VariableId variable,
                                                       std::int64_t value) {
  if (block == nullptr) {
    throw std::invalid_argument("writeConstant: null block");
  }
  Value* c = constant(value);
  setLocal(block, variable, c);
  return c;
}

SSAConstruction::Value* SSAConstruction::writeBinary(Block* block,
                                                     VariableId variable,
                                                     Op op, Value* lhs,
                                                     Value* rhs) {
  if (block == nullptr || lhs == nullptr || rhs == nullptr) {
    throw std::invalid_argument("writeBinary requires a block and two operands");
  }
  lhs = resolve(lhs);
  rhs = resolve(rhs);

  Value* value = makeValue(Value::Kind::Binary);
  value->op = op;
  value->block = block;
  pushInput(value, lhs);
  pushInput(value, rhs);
  block->instructions.push_back(value);

  setLocal(block, variable, value);
  return value;
}

SSAConstruction::Value* SSAConstruction::writeValue(Block* block,
                                                    VariableId variable,
                                                    Value* value) {
  if (block == nullptr || value == nullptr) {
    throw std::invalid_argument("writeValue requires a block and a value");
  }
  Value* canonical = resolve(value);
  setLocal(block, variable, canonical);
  return canonical;
}

void SSAConstruction::sealBlock(Block* block) {
  if (block == nullptr) throw std::invalid_argument("sealBlock: null block");
  if (block->sealed) return;

  // Sealing is final.  Mark the block first so recursion cannot create new
  // incomplete phis in this block while the pending ones are being filled.
  block->sealed = true;

  auto pending = std::move(block->incompletePhis);
  block->incompletePhis.clear();

  for (auto& entry : pending) {
    const VariableId variable = entry.first;
    Value* phi = entry.second;
    if (phi == nullptr || !phi->alive) continue;
    for (Block* pred : block->preds) {
      pushInput(phi, readVariableImpl(pred, variable));
    }
    phi->complete = true;
    liveCompletePhis_.insert(phi);
    simplifyPending_ = true;
  }

  if (simplifyPending_) simplifyToFixpoint();
}

void SSAConstruction::addUse(Value* operand, Value* user, int slot) {
  if (operand != nullptr) operand->uses.push_back(Value::Use{user, slot});
}

void SSAConstruction::removeUse(Value* operand, Value* user, int slot) {
  if (operand == nullptr) return;
  auto& uses = operand->uses;
  for (std::size_t i = 0; i < uses.size(); ++i) {
    if (uses[i].user == user && uses[i].slot == slot) {
      uses[i] = uses.back();
      uses.pop_back();
      return;
    }
  }
}

void SSAConstruction::setInput(Value* user, int slot, Value* operand) {
  if (user == nullptr || slot < 0 ||
      static_cast<std::size_t>(slot) >= user->inputs.size()) {
    throw std::invalid_argument("setInput: invalid operand slot");
  }
  Value* old = user->inputs[slot];
  if (old == operand) return;
  removeUse(old, user, slot);
  user->inputs[slot] = operand;
  addUse(operand, user, slot);
}

void SSAConstruction::pushInput(Value* user, Value* operand) {
  const int slot = static_cast<int>(user->inputs.size());
  user->inputs.push_back(operand);
  addUse(operand, user, slot);
}

void SSAConstruction::replaceUsesOf(Value* oldValue, Value* newValue) {
  if (oldValue == nullptr || newValue == nullptr || oldValue == newValue) {
    return;
  }
  const auto uses = oldValue->uses;  // copy: the original list is mutated below
  for (const Value::Use& use : uses) {
    if (use.user == nullptr || use.user == oldValue) continue;
    if (use.user->inputs[use.slot] == oldValue) {
      setInput(use.user, use.slot, newValue);
    }
  }
}

void SSAConstruction::killValue(Value* value, Value* replacement) {
  if (value == nullptr) return;
  for (std::size_t i = 0; i < value->inputs.size(); ++i) {
    removeUse(value->inputs[i], value, static_cast<int>(i));
  }
  value->inputs.clear();
  value->uses.clear();
  value->alive = false;
  value->complete = true;
  value->replacement = resolve(replacement);
  if (value->kind == Value::Kind::Phi) liveCompletePhis_.erase(value);
}

SSAConstruction::Value* SSAConstruction::tryRemoveTrivialPhi(Value* phi) {
  if (phi == nullptr || phi->kind != Value::Kind::Phi || !phi->alive ||
      !phi->complete) {
    return phi;
  }

  Value* same = nullptr;
  for (Value* raw : phi->inputs) {
    Value* operand = resolve(raw);
    if (operand == phi || operand == undef_) continue;
    if (same == nullptr) {
      same = operand;
    } else if (same != operand) {
      return phi;  // two distinct real operands: phi is not trivial
    }
  }
  if (same == nullptr) same = undef_;
  if (same == phi) return phi;

  std::vector<Value*> userPhis;
  std::unordered_set<Value*> seen;
  for (const Value::Use& use : phi->uses) {
    Value* user = use.user;
    if (user != nullptr && user != phi && user->kind == Value::Kind::Phi &&
        user->alive && seen.insert(user).second) {
      userPhis.push_back(user);
    }
  }

  replaceUsesOf(phi, same);
  killValue(phi, same);
  ++phiRemovals_;

  // The rewrite may have made users trivial as well; re-check them
  // recursively, exactly as the incremental Braun algorithm prescribes.
  for (Value* user : userPhis) {
    if (user->alive) tryRemoveTrivialPhi(user);
  }
  return resolve(same);
}

std::vector<SSAConstruction::Value*> SSAConstruction::completeLivePhis()
    const {
  std::vector<Value*> result;
  result.reserve(liveCompletePhis_.size());
  for (Value* phi : liveCompletePhis_) result.push_back(phi);
  return result;
}

std::vector<SSAConstruction::Value*> SSAConstruction::livePhisIn(
    const Block* block) const {
  if (block == nullptr) throw std::invalid_argument("livePhisIn: null block");
  std::vector<Value*> result;
  for (Value* phi : block->phiNodes) {
    if (phi->alive && phi->complete) result.push_back(phi);
  }
  return result;
}

std::vector<SSAConstruction::Value*> SSAConstruction::livePhis() const {
  return completeLivePhis();
}

SSAConstruction::Value* SSAConstruction::operandForPred(const Value* phi,
                                                        const Block* pred) const {
  if (phi == nullptr || phi->kind != Value::Kind::Phi || phi->block == nullptr ||
      pred == nullptr) {
    return nullptr;
  }
  const auto& preds = phi->block->preds;
  auto it = std::find(preds.begin(), preds.end(), pred);
  if (it == preds.end()) return nullptr;
  const std::size_t index = static_cast<std::size_t>(it - preds.begin());
  if (index >= phi->inputs.size()) return nullptr;
  return resolve(phi->inputs[index]);
}

bool SSAConstruction::isTrivialPhi(const Value* phi) const {
  if (phi == nullptr || phi->kind != Value::Kind::Phi || !phi->alive ||
      !phi->complete) {
    return false;
  }
  const Value* same = nullptr;
  for (Value* raw : phi->inputs) {
    Value* operand = resolve(raw);
    if (operand == phi || operand == undef_) continue;
    if (same == nullptr) {
      same = operand;
    } else if (same != operand) {
      return false;
    }
  }
  return true;
}

bool SSAConstruction::hasResidualTrivialPhi() const {
  for (Value* phi : completeLivePhis()) {
    if (isTrivialPhi(phi)) return true;
  }
  return false;
}

std::size_t SSAConstruction::livePhiCount() const {
  return liveCompletePhis_.size();
}

std::size_t SSAConstruction::incompletePhiCount() const {
  std::size_t count = 0;
  for (const auto& block : blocks_) count += block->incompletePhis.size();
  return count;
}

bool SSAConstruction::dependsOn(
    const Value* value, const std::unordered_map<const Value*, bool>& scc,
    std::unordered_map<const Value*, bool>& visited) const {
  if (value == nullptr) return false;
  Value* canonical = resolve(const_cast<Value*>(value));
  if (canonical == nullptr || canonical == undef_) return false;

  if (canonical->kind == Value::Kind::Phi) {
    if (scc.count(canonical)) return true;
    // An incomplete phi has unknown future operands.  Treat it as unsafe
    // rather than risking a premature collapse.
    if (!canonical->complete) return true;
  }

  if (!visited.emplace(canonical, true).second) return false;
  for (Value* raw : canonical->inputs) {
    if (dependsOn(raw, scc, visited)) return true;
  }
  return false;
}

bool SSAConstruction::collapseRedundantCycles() {
  const std::vector<Value*> phis = completeLivePhis();

  std::unordered_map<Value*, int> index;
  std::unordered_map<Value*, int> low;
  std::unordered_set<Value*> onStack;
  std::vector<Value*> stack;
  std::vector<std::vector<Value*>> components;
  int nextIndex = 0;

  // Tarjan SCC over the phi dependency graph.  Components are emitted in
  // reverse topological order, so a component is visited after the
  // components it depends on.  Collapsing an external origin cycle first can
  // expose a uniform origin for the dependent cycle.
  std::function<void(Value*)> visit = [&](Value* value) {
    index[value] = nextIndex;
    low[value] = nextIndex;
    ++nextIndex;
    stack.push_back(value);
    onStack.insert(value);

    for (Value* raw : value->inputs) {
      Value* operand = resolve(raw);
      if (operand == nullptr || operand->kind != Value::Kind::Phi ||
          !operand->alive || !operand->complete) {
        continue;
      }
      auto found = index.find(operand);
      if (found == index.end()) {
        visit(operand);
        low[value] = std::min(low[value], low[operand]);
      } else if (onStack.count(operand)) {
        low[value] = std::min(low[value], found->second);
      }
    }

    if (low[value] == index[value]) {
      std::vector<Value*> component;
      while (true) {
        Value* member = stack.back();
        stack.pop_back();
        onStack.erase(member);
        component.push_back(member);
        if (member == value) break;
      }
      components.push_back(std::move(component));
    }
  };

  for (Value* phi : phis) {
    if (index.find(phi) == index.end()) visit(phi);
  }

  for (const std::vector<Value*>& component : components) {
    bool cycle = component.size() > 1;
    if (!cycle && component.size() == 1) {
      Value* phi = component.front();
      for (Value* raw : phi->inputs) {
        if (resolve(raw) == phi) {
          cycle = true;
          break;
        }
      }
    }
    if (!cycle) continue;

    std::unordered_map<const Value*, bool> inComponent;
    for (Value* phi : component) inComponent.emplace(phi, true);

    // Collect the real values that enter this SCC from outside.  Undefined
    // operands are compatible with any origin, matching trivial-phi rules.
    std::unordered_set<Value*> external;
    for (Value* phi : component) {
      for (Value* raw : phi->inputs) {
        Value* operand = resolve(raw);
        if (operand == nullptr || operand == undef_) continue;
        if (operand->kind == Value::Kind::Phi &&
            inComponent.count(operand) > 0) {
          continue;
        }
        external.insert(operand);
      }
    }

    if (external.size() > 1) continue;
    Value* origin = undef_;
    if (external.size() == 1) origin = *external.begin();

    // The collapsed origin must not itself depend on this SCC, otherwise
    // folding would introduce a genuine value cycle.
    if (origin != undef_) {
      std::unordered_map<const Value*, bool> visited;
      if (dependsOn(origin, inComponent, visited)) continue;
    }

    std::vector<std::pair<Value*, int>> outsideUses;
    for (Value* phi : component) {
      for (const Value::Use& use : phi->uses) {
        Value* user = use.user;
        if (user == nullptr || !user->alive) continue;
        if (inComponent.count(user) > 0) continue;
        if (static_cast<std::size_t>(use.slot) < user->inputs.size() &&
            user->inputs[use.slot] == phi) {
          outsideUses.emplace_back(user, use.slot);
        }
      }
    }

    std::vector<Value*> userPhis;
    std::unordered_set<Value*> seenUsers;
    for (const auto& use : outsideUses) {
      setInput(use.first, use.second, origin);
      Value* user = use.first;
      if (user->kind == Value::Kind::Phi && user->alive &&
          seenUsers.insert(user).second) {
        userPhis.push_back(user);
      }
    }

    for (Value* phi : component) {
      killValue(phi, origin);
      ++phiRemovals_;
    }
    ++cycleCollapses_;

    for (Value* user : userPhis) {
      if (user->alive) tryRemoveTrivialPhi(user);
    }
    return true;  // one collapse per pass, then recompute the SCC graph
  }

  return false;
}

void SSAConstruction::simplifyToFixpoint() {
  if (simplifying_) return;
  simplifying_ = true;
  simplifyPending_ = false;

  bool changed = true;
  while (changed) {
    changed = false;

    const std::vector<Value*> phis = completeLivePhis();
    for (Value* phi : phis) {
      if (!phi->alive || !phi->complete) continue;
      tryRemoveTrivialPhi(phi);
      if (!phi->alive) changed = true;
    }

    if (collapseRedundantCycles()) changed = true;
  }

  simplifying_ = false;
}

}  // namespace braun
