#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tsched {

class ScheduleError : public std::runtime_error {
public:
    explicit ScheduleError(const std::string& message) : std::runtime_error(message) {}
};

using VarEnv = std::map<std::string, std::int64_t>;

// ---------------------------------------------------------------------------
// Affine expressions and exact integer interval projection
// ---------------------------------------------------------------------------

struct Interval {
    std::int64_t lo = 0;
    std::int64_t hi = -1;

    bool empty() const { return lo > hi; }
    std::int64_t size() const { return empty() ? 0 : hi - lo + 1; }
};

inline Interval uniteIntervals(const Interval& a, const Interval& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return {std::min(a.lo, b.lo), std::max(a.hi, b.hi)};
}

class AffineExpr {
public:
    AffineExpr() = default;
    explicit AffineExpr(std::int64_t constant) : constant_(constant) {}
    AffineExpr(std::string variable, std::int64_t coefficient = 1) {
        if (coefficient != 0) terms_[std::move(variable)] = coefficient;
    }

    bool isConstant() const { return terms_.empty(); }
    std::int64_t constant() const { return constant_; }
    const std::map<std::string, std::int64_t>& terms() const { return terms_; }

    AffineExpr& operator+=(const AffineExpr& other) {
        constant_ += other.constant_;
        for (const auto& [name, coefficient] : other.terms_) {
            auto it = terms_.find(name);
            if (it == terms_.end()) terms_.emplace(name, coefficient);
            else {
                it->second += coefficient;
                if (it->second == 0) terms_.erase(it);
            }
        }
        return *this;
    }

    AffineExpr& operator-=(const AffineExpr& other) {
        constant_ -= other.constant_;
        for (const auto& [name, coefficient] : other.terms_) {
            auto it = terms_.find(name);
            if (it == terms_.end()) terms_.emplace(name, -coefficient);
            else {
                it->second -= coefficient;
                if (it->second == 0) terms_.erase(it);
            }
        }
        return *this;
    }

    AffineExpr operator+(const AffineExpr& other) const {
        AffineExpr result = *this;
        result += other;
        return result;
    }

    AffineExpr operator-(const AffineExpr& other) const {
        AffineExpr result = *this;
        result -= other;
        return result;
    }

    AffineExpr scaled(std::int64_t factor) const {
        AffineExpr result;
        result.constant_ = constant_ * factor;
        for (const auto& [name, coefficient] : terms_) {
            if (coefficient * factor != 0) result.terms_[name] = coefficient * factor;
        }
        return result;
    }

    AffineExpr operator*(std::int64_t factor) const { return scaled(factor); }
    friend AffineExpr operator*(std::int64_t factor, const AffineExpr& expression) {
        return expression.scaled(factor);
    }

    static AffineExpr substitute(const AffineExpr& expression,
                                 const std::string& variable,
                                 const AffineExpr& replacement) {
        AffineExpr result(expression.constant());
        for (const auto& [name, coefficient] : expression.terms()) {
            if (name == variable) result += replacement * coefficient;
            else result += AffineExpr(name, coefficient);
        }
        return result;
    }

    std::int64_t eval(const VarEnv& environment) const {
        std::int64_t value = constant_;
        for (const auto& [name, coefficient] : terms_) {
            auto it = environment.find(name);
            if (it == environment.end()) {
                throw ScheduleError("Affine expression references unbound variable: " + name);
            }
            value += coefficient * it->second;
        }
        return value;
    }

    std::string toString() const {
        std::string result = std::to_string(constant_);
        for (const auto& [name, coefficient] : terms_) {
            result += (coefficient >= 0 ? " + " : " - ");
            result += std::to_string(std::llabs(coefficient));
            result += " * " + name;
        }
        return result;
    }

private:
    std::int64_t constant_ = 0;
    std::map<std::string, std::int64_t> terms_;
};

inline Interval projectAffine(const AffineExpr& expression,
                            const std::map<std::string, Interval>& ranges) {
    std::int64_t minimum = expression.constant();
    std::int64_t maximum = expression.constant();
    for (const auto& [variable, coefficient] : expression.terms()) {
        auto it = ranges.find(variable);
        if (it == ranges.end()) {
            throw ScheduleError("Bounds projection has no range for loop variable: " + variable);
        }
        const Interval& range = it->second;
        if (coefficient >= 0) {
            minimum += coefficient * range.lo;
            maximum += coefficient * range.hi;
        } else {
            minimum += coefficient * range.hi;
            maximum += coefficient * range.lo;
        }
    }
    return {minimum, maximum};
}

// General runtime expression used by loop bounds and dynamically sized buffers.
struct Expr {
    enum Op { CONSTANT, VARIABLE, ADD, SUBTRACT, SCALE, DIVIDE, MODULO, MINIMUM, MAXIMUM } op =
        CONSTANT;
    std::int64_t scalar = 0;
    std::string variableName;
    std::vector<Expr> arguments;

    Expr() = default;
    Expr(std::int64_t value) : op(CONSTANT), scalar(value) {}

    static Expr constant(std::int64_t value) {
        Expr result;
        result.op = CONSTANT;
        result.scalar = value;
        return result;
    }

    static Expr variable(std::string name) {
        Expr result;
        result.op = VARIABLE;
        result.variableName = std::move(name);
        return result;
    }

    static Expr binary(Op operation, Expr left, Expr right) {
        Expr result;
        result.op = operation;
        result.arguments.push_back(std::move(left));
        result.arguments.push_back(std::move(right));
        return result;
    }

    static Expr add(Expr left, Expr right) { return binary(ADD, std::move(left), std::move(right)); }
    static Expr subtract(Expr left, Expr right) {
        return binary(SUBTRACT, std::move(left), std::move(right));
    }
    static Expr divide(Expr numerator, Expr denominator) {
        return binary(DIVIDE, std::move(numerator), std::move(denominator));
    }
    static Expr modulo(Expr value, Expr modulus) {
        return binary(MODULO, std::move(value), std::move(modulus));
    }
    static Expr minimum(Expr left, Expr right) {
        return binary(MINIMUM, std::move(left), std::move(right));
    }
    static Expr maximum(Expr left, Expr right) {
        return binary(MAXIMUM, std::move(left), std::move(right));
    }

    static Expr scale(Expr expression, std::int64_t factor) {
        Expr result;
        result.op = SCALE;
        result.scalar = factor;
        result.arguments.push_back(std::move(expression));
        return result;
    }

    Expr operator+(const Expr& other) const { return add(*this, other); }
    Expr operator-(const Expr& other) const { return subtract(*this, other); }

    std::int64_t eval(const VarEnv& environment) const {
        switch (op) {
        case CONSTANT:
            return scalar;
        case VARIABLE: {
            auto it = environment.find(variableName);
            if (it == environment.end()) {
                throw ScheduleError("Expression references unbound variable: " + variableName);
            }
            return it->second;
        }
        case ADD:
            return arguments[0].eval(environment) + arguments[1].eval(environment);
        case SUBTRACT:
            return arguments[0].eval(environment) - arguments[1].eval(environment);
        case SCALE:
            return arguments[0].eval(environment) * scalar;
        case DIVIDE: {
            const std::int64_t denominator = arguments[1].eval(environment);
            if (denominator == 0) throw ScheduleError("Division by zero in loop/bounds expression");
            return arguments[0].eval(environment) / denominator;
        }
        case MODULO: {
            const std::int64_t modulus = arguments[1].eval(environment);
            if (modulus == 0) throw ScheduleError("Modulo by zero in loop/bounds expression");
            return arguments[0].eval(environment) % modulus;
        }
        case MINIMUM:
            return std::min(arguments[0].eval(environment), arguments[1].eval(environment));
        case MAXIMUM:
            return std::max(arguments[0].eval(environment), arguments[1].eval(environment));
        }
        throw ScheduleError("Unknown expression operation");
    }

    std::vector<std::string> variables() const {
        std::vector<std::string> result;
        if (op == VARIABLE) result.push_back(variableName);
        for (const Expr& argument : arguments) {
            std::vector<std::string> nested = argument.variables();
            result.insert(result.end(), nested.begin(), nested.end());
        }
        std::sort(result.begin(), result.end());
        result.erase(std::unique(result.begin(), result.end()), result.end());
        return result;
    }

    Expr substitute(const std::string& name, const Expr& replacement) const {
        if (op == VARIABLE && variableName == name) return replacement;
        Expr result = *this;
        for (Expr& argument : result.arguments) argument = argument.substitute(name, replacement);
        return result;
    }

    std::string toString() const {
        switch (op) {
        case CONSTANT: return std::to_string(scalar);
        case VARIABLE: return variableName;
        case ADD: return "(" + arguments[0].toString() + " + " + arguments[1].toString() + ")";
        case SUBTRACT: return "(" + arguments[0].toString() + " - " + arguments[1].toString() + ")";
        case SCALE: return "(" + arguments[0].toString() + " * " + std::to_string(scalar) + ")";
        case DIVIDE: return "(" + arguments[0].toString() + " / " + arguments[1].toString() + ")";
        case MODULO: return "(" + arguments[0].toString() + " % " + arguments[1].toString() + ")";
        case MINIMUM: return "min(" + arguments[0].toString() + "," + arguments[1].toString() + ")";
        case MAXIMUM: return "max(" + arguments[0].toString() + "," + arguments[1].toString() + ")";
        }
        return "?";
    }
};

inline Expr affineToExpr(const AffineExpr& expression) {
    Expr result = Expr::constant(expression.constant());
    for (const auto& [name, coefficient] : expression.terms()) {
        result = result + Expr::scale(Expr::variable(name), coefficient);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Nested-loop AST
// ---------------------------------------------------------------------------

struct AliasSpec {
    std::string name;
    Expr value;
    Interval domain;
};

struct LoopSpec {
    std::string variable;
    Expr extent;
    std::vector<AliasSpec> aliases;
};

struct AllocBinding {
    std::string buffer;
    std::vector<Expr> shape;
    std::vector<Expr> offset;
};

struct AllocSpec {
    std::vector<AllocBinding> bindings;
};

struct Stmt {
    enum Kind { SEQUENCE, LOOP, ALLOC, COMPUTE, CAPTURE } kind = SEQUENCE;
    std::vector<std::unique_ptr<Stmt>> children;
    LoopSpec loop;
    AllocSpec alloc;
    std::string stage;
    std::string buffer;

    static std::unique_ptr<Stmt> makeSequence(std::vector<std::unique_ptr<Stmt>> children) {
        auto result = std::make_unique<Stmt>();
        result->kind = SEQUENCE;
        result->children = std::move(children);
        return result;
    }

    static std::unique_ptr<Stmt> makeLoop(LoopSpec spec, std::unique_ptr<Stmt> body) {
        auto result = std::make_unique<Stmt>();
        result->kind = LOOP;
        result->loop = std::move(spec);
        result->children.push_back(std::move(body));
        return result;
    }

    static std::unique_ptr<Stmt> makeAlloc(AllocSpec spec,
                                          std::vector<std::unique_ptr<Stmt>> children) {
        auto result = std::make_unique<Stmt>();
        result->kind = ALLOC;
        result->alloc = std::move(spec);
        result->children = std::move(children);
        return result;
    }

    static std::unique_ptr<Stmt> makeCompute(std::string stage_id, std::string buffer_id) {
        auto result = std::make_unique<Stmt>();
        result->kind = COMPUTE;
        result->stage = std::move(stage_id);
        result->buffer = std::move(buffer_id);
        return result;
    }

    static std::unique_ptr<Stmt> makeCapture(std::string stage_id, std::string buffer_id) {
        auto result = std::make_unique<Stmt>();
        result->kind = CAPTURE;
        result->stage = std::move(stage_id);
        result->buffer = std::move(buffer_id);
        return result;
    }
};

// ---------------------------------------------------------------------------
// Multi-stage tensor IR and schedule state
// ---------------------------------------------------------------------------

struct TensorData {
    std::string id;
    std::vector<std::int64_t> shape;
    std::vector<double> data;
};

struct Access {
    std::string producer;
    std::vector<AffineExpr> coordinate;
};

struct KernelContext;
using KernelFunction =
    std::function<double(const std::vector<std::int64_t>&, KernelContext&)>;

struct KernelContext {
    std::function<double(std::size_t)> readAccess;
    std::function<double(const std::string&, const std::vector<std::int64_t>&)> readProducer;

    double access(std::size_t index) {
        if (!readAccess) throw ScheduleError("KernelContext has no access reader");
        return readAccess(index);
    }

    double producer(const std::string& id, const std::vector<std::int64_t>& coordinates) {
        if (!readProducer) throw ScheduleError("KernelContext has no producer reader");
        return readProducer(id, coordinates);
    }
};

enum class AxisKind { Root, SplitOuter, SplitInner, Fused };

struct Axis {
    std::string name;
    int dimension = -1;
    std::int64_t extent = 0;
    AxisKind kind = AxisKind::Root;
    std::int64_t splitFactor = 0;
    std::string outerVariable;
    std::int64_t baseExtent = 0;
    std::vector<AliasSpec> aliases;
};

inline Expr axisExtentExpression(const Axis& axis) {
    if (axis.kind == AxisKind::SplitInner && !axis.outerVariable.empty()) {
        Expr remaining =
            Expr::constant(axis.baseExtent) -
            Expr::scale(Expr::variable(axis.outerVariable), axis.splitFactor);
        return Expr::minimum(Expr::constant(axis.splitFactor), remaining);
    }
    return Expr::constant(axis.extent);
}

inline std::string uniqueAxisName(const std::string& desired, const std::vector<Axis>& axes) {
    std::string name = desired;
    for (int suffix = 2; std::any_of(axes.begin(), axes.end(),
                                      [&](const Axis& axis) { return axis.name == name; });
                     ++suffix) {
        name = desired + "_" + std::to_string(suffix);
    }
    return name;
}

struct Schedule {
    std::vector<std::string> dimensionNames;
    std::vector<std::int64_t> shape;
    std::vector<Axis> axes;
    std::vector<AffineExpr> logicalMap;

    void initialize() {
        axes.clear();
        logicalMap.clear();
        for (std::size_t dimension = 0; dimension < dimensionNames.size(); ++dimension) {
            Axis axis;
            axis.name = dimensionNames[dimension];
            axis.dimension = static_cast<int>(dimension);
            axis.extent = shape[dimension];
            axis.kind = AxisKind::Root;
            axes.push_back(axis);
            logicalMap.push_back(AffineExpr(dimensionNames[dimension]));
        }
    }

    void split(const std::string& axis_name, std::int64_t factor) {
        if (factor <= 0) throw ScheduleError("split factor must be positive");
        auto position = findAxis(axis_name);
        Axis original = axes[position];
        if (original.kind == AxisKind::Fused) {
            throw ScheduleError("Cannot split fused axis '" + axis_name +
                                "'; split its component axes before fusing");
        }

        const std::int64_t original_extent = original.extent;
        const std::int64_t outer_extent = (original_extent + factor - 1) / factor;
        const std::string outer_name = uniqueAxisName(axis_name + ".outer", axes);
        const std::string inner_name = uniqueAxisName(axis_name + ".inner", axes);

        Axis outer;
        outer.name = outer_name;
        outer.dimension = original.dimension;
        outer.extent = outer_extent;
        outer.kind = AxisKind::SplitOuter;
        outer.splitFactor = factor;
        outer.baseExtent = original_extent;

        Axis inner;
        inner.name = inner_name;
        inner.dimension = original.dimension;
        inner.extent = factor;
        inner.kind = AxisKind::SplitInner;
        inner.splitFactor = factor;
        inner.outerVariable = outer_name;
        inner.baseExtent = original_extent;

        const AffineExpr replacement =
            AffineExpr(outer_name, factor) + AffineExpr(inner_name, 1);
        for (AffineExpr& mapping : logicalMap) {
            mapping = AffineExpr::substitute(mapping, original.name, replacement);
        }

        axes[position] = outer;
        axes.insert(axes.begin() + static_cast<std::ptrdiff_t>(position + 1), inner);
    }

    void reorder(const std::vector<std::string>& order) {
        if (order.size() != axes.size()) {
            throw ScheduleError("reorder order must be a permutation of all scheduled axes");
        }
        std::map<std::string, std::size_t> positions;
        for (std::size_t i = 0; i < axes.size(); ++i) {
            if (!positions.emplace(axes[i].name, i).second) {
                throw ScheduleError("Duplicate scheduled axis: " + axes[i].name);
            }
        }
        std::vector<Axis> reordered;
        reordered.reserve(axes.size());
        std::vector<bool> used(axes.size(), false);
        for (const std::string& name : order) {
            auto it = positions.find(name);
            if (it == positions.end()) throw ScheduleError("reorder references unknown axis: " + name);
            if (used[it->second]) throw ScheduleError("reorder references axis twice: " + name);
            used[it->second] = true;
            reordered.push_back(axes[it->second]);
        }
        axes.swap(reordered);
    }

    void fuse(const std::string& outer_name, const std::string& inner_name) {
        auto outer_position = findAxis(outer_name);
        if (outer_position + 1 >= axes.size() || axes[outer_position + 1].name != inner_name) {
            throw ScheduleError("fuse requires '" + outer_name + "' and '" + inner_name +
                                "' to be adjacent outer/inner axes");
        }
        const Axis& outer_axis = axes[outer_position];
        const Axis& inner_axis = axes[outer_position + 1];
        if (outer_axis.extent <= 0 || inner_axis.extent <= 0) {
            throw ScheduleError("Cannot fuse axes with non-positive extent");
        }
        if (outer_axis.extent > std::numeric_limits<std::int64_t>::max() / inner_axis.extent) {
            throw ScheduleError("Fused axis extent overflows int64");
        }

        const std::int64_t inner_extent = inner_axis.extent;
        const std::string fused_name = uniqueAxisName(outer_name + "_" + inner_name + ".fused", axes);
        Axis fused;
        fused.name = fused_name;
        fused.dimension = -1;
        fused.extent = outer_axis.extent * inner_axis.extent;
        fused.kind = AxisKind::Fused;

        AliasSpec outer_alias;
        outer_alias.name = outer_axis.name;
        outer_alias.value = Expr::divide(Expr::variable(fused_name), Expr::constant(inner_extent));
        outer_alias.domain = Interval{0, outer_axis.extent - 1};

        AliasSpec inner_alias;
        inner_alias.name = inner_axis.name;
        inner_alias.value = Expr::modulo(Expr::variable(fused_name), Expr::constant(inner_extent));
        inner_alias.domain = Interval{0, inner_extent - 1};

        fused.aliases = {outer_alias, inner_alias};
        axes[outer_position] = fused;
        axes.erase(axes.begin() + static_cast<std::ptrdiff_t>(outer_position + 1));
    }

    std::size_t findAxis(const std::string& name) const {
        for (std::size_t i = 0; i < axes.size(); ++i) {
            if (axes[i].name == name) return i;
        }
        throw ScheduleError("Unknown scheduled axis: " + name);
    }
};

enum class PlacementKind { Root, ComputeAt, Inline };

struct Placement {
    PlacementKind kind = PlacementKind::Root;
    std::string consumer;
    int loop_level = 0;

    static Placement root() { return Placement{}; }
    static Placement at(std::string consumer_id, int level) {
        Placement result;
        result.kind = PlacementKind::ComputeAt;
        result.consumer = std::move(consumer_id);
        result.loop_level = level;
        return result;
    }
    static Placement inlined() {
        Placement result;
        result.kind = PlacementKind::Inline;
        return result;
    }
};

struct Stage {
    std::string id;
    std::vector<std::string> dimensionNames;
    std::vector<std::int64_t> extent;
    std::vector<Access> reads;
    KernelFunction kernel;
    Schedule schedule;
    Placement placement;
};

struct Graph {
    std::map<std::string, TensorData> inputs;
    std::vector<Stage> stages;
    std::vector<std::string> outputs;

    std::size_t addInput(TensorData input) {
        const std::string id = input.id;
        inputs[id] = std::move(input);
        return 0;
    }

    std::size_t addStage(Stage stage) {
        stage.schedule.dimensionNames = stage.dimensionNames;
        stage.schedule.shape = stage.extent;
        if (stage.schedule.axes.empty()) stage.schedule.initialize();
        stages.push_back(std::move(stage));
        return stages.size() - 1;
    }

    Stage& stage(const std::string& id) {
        for (Stage& candidate : stages) if (candidate.id == id) return candidate;
        throw ScheduleError("Unknown stage: " + id);
    }

    const Stage& stage(const std::string& id) const {
        for (const Stage& candidate : stages) if (candidate.id == id) return candidate;
        throw ScheduleError("Unknown stage: " + id);
    }

    bool hasStage(const std::string& id) const {
        return std::any_of(stages.begin(), stages.end(),
                           [&](const Stage& candidate) { return candidate.id == id; });
    }

    std::size_t stageIndex(const std::string& id) const {
        for (std::size_t i = 0; i < stages.size(); ++i) {
            if (stages[i].id == id) return i;
        }
        throw ScheduleError("Unknown stage: " + id);
    }

    void setOutput(const std::string& id) { outputs.push_back(id); }

    std::vector<std::size_t> topologicalOrder() const {
        std::vector<std::size_t> order;
        std::vector<int> state(stages.size(), 0);

        std::function<void(std::size_t)> visit = [&](std::size_t index) {
            if (state[index] == 2) return;
            if (state[index] == 1) throw ScheduleError("Cyclic stage dependency graph detected");
            state[index] = 1;
            for (const Access& access : stages[index].reads) {
                if (hasStage(access.producer)) visit(stageIndex(access.producer));
            }
            state[index] = 2;
            order.push_back(index);
        };

        for (std::size_t i = 0; i < stages.size(); ++i) visit(i);
        return order;
    }

    void computeAt(const std::string& producer, const std::string& consumer, int loop_level) {
        if (!hasStage(producer)) throw ScheduleError("Unknown producer stage: " + producer);
        if (!hasStage(consumer)) throw ScheduleError("Unknown consumer stage: " + consumer);
        if (producer == consumer) throw ScheduleError("A stage cannot be compute_at itself");
        const Stage& consumer_stage = stage(consumer);
        if (loop_level < 0 || loop_level > static_cast<int>(consumer_stage.schedule.axes.size())) {
            throw ScheduleError("compute_at loop_level is outside consumer axis nesting");
        }
        bool direct_read = false;
        for (const Access& access : consumer_stage.reads) {
            if (access.producer == producer) direct_read = true;
        }
        if (!direct_read) {
            throw ScheduleError("compute_at requires a direct read edge " + producer + " -> " + consumer);
        }
        stage(producer).placement = Placement::at(consumer, loop_level);
    }

    void computeInline(const std::string& stage_id) {
        if (!hasStage(stage_id)) throw ScheduleError("Unknown stage: " + stage_id);
        bool has_consumer = std::any_of(stages.begin(), stages.end(), [&](const Stage& consumer) {
            return std::any_of(consumer.reads.begin(), consumer.reads.end(),
                               [&](const Access& access) { return access.producer == stage_id; });
        });
        if (!has_consumer) {
            throw ScheduleError("compute_inline stage must have a consumer stage");
        }
        stage(stage_id).placement = Placement::inlined();
    }
};

// ---------------------------------------------------------------------------
// Reverse interval bounds inference
// ---------------------------------------------------------------------------

struct BoundsSlice {
    VarEnv prefix;
    std::vector<Interval> dimensions;
    std::vector<std::int64_t> shape;
    std::vector<std::int64_t> offset;
};

struct PlacementBounds {
    std::string producer;
    std::string consumer;
    int level = 0;
    std::vector<std::string> prefixVariables;
    std::vector<Expr> symbolicLo;
    std::vector<Expr> symbolicHi;
    std::vector<bool> symbolicExact;
    std::vector<BoundsSlice> slices;
    std::vector<Interval> global;
    std::vector<std::string> diagnostics;

    std::pair<Expr, Expr> bindingRange(std::size_t dimension) const {
        if (dimension < symbolicExact.size() && symbolicExact[dimension]) {
            return {symbolicLo[dimension], symbolicHi[dimension]};
        }
        return {Expr::constant(global[dimension].lo), Expr::constant(global[dimension].hi)};
    }
};

struct BoundsReport {
    std::vector<PlacementBounds> placements;
    std::map<std::string, std::vector<Interval>> stageIntervals;
    std::vector<std::string> errors;

    bool ok() const { return errors.empty(); }

    const PlacementBounds& require(const std::string& producer,
                                   const std::string& consumer,
                                   int level) const {
        for (const PlacementBounds& bounds : placements) {
            if (bounds.producer == producer && bounds.consumer == consumer &&
                bounds.level == level) {
                return bounds;
            }
        }
        throw ScheduleError("Missing bounds result for " + producer + " compute_at " + consumer);
    }
};

namespace bounds_detail {

inline AffineExpr composeAccess(const Stage& consumer, const AffineExpr& access) {
    AffineExpr result(access.constant());
    for (const auto& [dimension_name, coefficient] : access.terms()) {
        auto it = std::find(consumer.dimensionNames.begin(), consumer.dimensionNames.end(),
                            dimension_name);
        if (it == consumer.dimensionNames.end()) {
            throw ScheduleError("Access uses unknown stage dimension: " + dimension_name);
        }
        const std::size_t dimension = static_cast<std::size_t>(
            std::distance(consumer.dimensionNames.begin(), it));
        result += consumer.schedule.logicalMap[dimension] * coefficient;
    }
    return result;
}

inline std::vector<VarEnv> enumeratePrefix(const std::vector<Axis>& axes, int level) {
    std::vector<VarEnv> environments{VarEnv{}};
    for (int axis_index = 0; axis_index < level; ++axis_index) {
        const Axis& axis = axes[static_cast<std::size_t>(axis_index)];
        std::vector<VarEnv> next;
        for (const VarEnv& base : environments) {
            std::int64_t count = axis.extent;
            if (axis.kind == AxisKind::SplitInner && base.count(axis.outerVariable) != 0) {
                count = axisExtentExpression(axis).eval(base);
            }
            for (std::int64_t value = 0; value < count; ++value) {
                VarEnv environment = base;
                environment[axis.name] = value;
                for (const AliasSpec& alias : axis.aliases) {
                    environment[alias.name] = alias.value.eval(environment);
                }
                next.push_back(std::move(environment));
            }
        }
        environments.swap(next);
    }
    return environments;
}

inline std::vector<VarEnv> enumerateSuffixEnvironments(const std::vector<Axis>& axes,
                                                       int level,
                                                       const VarEnv& prefix) {
    std::vector<VarEnv> environments{prefix};
    for (int axis_index = level; axis_index < static_cast<int>(axes.size()); ++axis_index) {
        const Axis& axis = axes[static_cast<std::size_t>(axis_index)];
        std::vector<VarEnv> next;
        for (const VarEnv& base : environments) {
            std::int64_t count = axis.extent;
            if (axis.kind == AxisKind::SplitInner) {
                try {
                    count = axisExtentExpression(axis).eval(base);
                } catch (const ScheduleError&) {
                    count = axis.extent;
                }
            }
            for (std::int64_t value = 0; value < count; ++value) {
                VarEnv environment = base;
                environment[axis.name] = value;
                for (const AliasSpec& alias : axis.aliases) {
                    environment[alias.name] = alias.value.eval(environment);
                }
                next.push_back(std::move(environment));
            }
        }
        environments.swap(next);
    }
    return environments;
}

inline void addConcreteRange(const Axis& axis,
                             const VarEnv& environment,
                             bool fixed_prefix,
                             std::map<std::string, Interval>& ranges) {
    if (axis.kind == AxisKind::Fused) {
        if (fixed_prefix) {
            const std::int64_t value = environment.at(axis.name);
            ranges[axis.name] = {value, value};
            for (const AliasSpec& alias : axis.aliases) {
                const std::int64_t alias_value = alias.value.eval(environment);
                ranges[alias.name] = {alias_value, alias_value};
            }
        } else {
            ranges[axis.name] = {0, axis.extent - 1};
            for (const AliasSpec& alias : axis.aliases) ranges[alias.name] = alias.domain;
        }
        return;
    }

    if (fixed_prefix) {
        const std::int64_t value = environment.at(axis.name);
        ranges[axis.name] = {value, value};
        return;
    }

    std::int64_t high = axis.extent - 1;
    if (axis.kind == AxisKind::SplitInner && environment.count(axis.outerVariable) != 0) {
        const std::int64_t count = axisExtentExpression(axis).eval(environment);
        high = count - 1;
    }
    ranges[axis.name] = {0, high};
}

inline std::vector<VarEnv> enumerateAllLoopEnvironments(const Schedule& schedule) {
    std::vector<VarEnv> environments{VarEnv{}};
    for (const Axis& axis : schedule.axes) {
        std::vector<VarEnv> next;
        for (const VarEnv& base : environments) {
            std::int64_t count = axis.extent;
            if (axis.kind == AxisKind::SplitInner) {
                try {
                    count = axisExtentExpression(axis).eval(base);
                } catch (const ScheduleError&) {
                    count = axis.extent;
                }
            }
            for (std::int64_t value = 0; value < count; ++value) {
                VarEnv environment = base;
                environment[axis.name] = value;
                for (const AliasSpec& alias : axis.aliases) {
                    environment[alias.name] = alias.value.eval(environment);
                }
                next.push_back(std::move(environment));
            }
        }
        environments.swap(next);
    }
    return environments;
}

} // namespace bounds_detail

class BoundsInference {
public:
    static BoundsReport infer(const Graph& graph) {
        BoundsReport report;

        // Reverse topological order: consumers are analyzed before their producers.
        const std::vector<std::size_t> topological_order = graph.topologicalOrder();
        for (auto order_it = topological_order.rbegin(); order_it != topological_order.rend();
             ++order_it) {
            const Stage& stage = graph.stages[*order_it];
            if (stage.placement.kind != PlacementKind::ComputeAt) continue;
            inferPlacement(graph, stage, report);
        }

        for (const Stage& stage : graph.stages) {
            if (stage.placement.kind == PlacementKind::ComputeAt) {
                const PlacementBounds& bounds =
                    report.require(stage.id, stage.placement.consumer, stage.placement.loop_level);
                report.stageIntervals[stage.id] = bounds.global;
            } else {
                std::vector<Interval> full;
                for (std::int64_t extent : stage.extent) full.push_back({0, extent - 1});
                report.stageIntervals[stage.id] = std::move(full);
            }
        }

        for (const PlacementBounds& bounds : report.placements) {
            report.errors.insert(report.errors.end(), bounds.diagnostics.begin(),
                                 bounds.diagnostics.end());
        }
        return report;
    }

private:
    static void inferPlacement(const Graph& graph,
                               const Stage& producer,
                               BoundsReport& report) {
        const Stage& consumer = graph.stage(producer.placement.consumer);
        const int level = producer.placement.loop_level;
        PlacementBounds bounds;
        bounds.producer = producer.id;
        bounds.consumer = consumer.id;
        bounds.level = level;
        for (int i = 0; i < level; ++i) bounds.prefixVariables.push_back(consumer.schedule.axes[i].name);

        const std::vector<VarEnv> prefixes =
            bounds_detail::enumeratePrefix(consumer.schedule.axes, level);

        for (const VarEnv& prefix : prefixes) {
            const std::vector<VarEnv> suffix_environments =
                bounds_detail::enumerateSuffixEnvironments(consumer.schedule.axes, level, prefix);

            BoundsSlice slice;
            slice.prefix = prefix;
            bool slice_valid = true;

            for (std::size_t dimension = 0; dimension < producer.extent.size(); ++dimension) {
                bool has_access = false;
                Interval requested;
                for (const Access& access : consumer.reads) {
                    if (access.producer != producer.id) continue;
                    if (dimension >= access.coordinate.size()) {
                        bounds.diagnostics.push_back(
                            consumer.id + " access to " + producer.id + " has wrong rank");
                        slice_valid = false;
                        continue;
                    }
                    AffineExpr composed =
                        bounds_detail::composeAccess(consumer, access.coordinate[dimension]);
                    Interval projected{0, -1};
                    for (const VarEnv& environment : suffix_environments) {
                        const std::int64_t value = composed.eval(environment);
                        projected = uniteIntervals(projected, Interval{value, value});
                    }
                    if (projected.empty()) {
                        bounds.diagnostics.push_back("Empty interval for " + producer.id);
                        slice_valid = false;
                    }
                    requested = has_access ? uniteIntervals(requested, projected) : projected;
                    has_access = true;
                }
                if (!has_access) {
                    bounds.diagnostics.push_back(producer.id + " has no read from " + consumer.id);
                    slice_valid = false;
                    requested = {0, -1};
                }

                slice.dimensions.push_back(requested);
                slice.shape.push_back(requested.size());
                slice.offset.push_back(requested.lo);

                if (!requested.empty()) {
                    if (requested.lo < 0) {
                        bounds.diagnostics.push_back(
                            "Negative index for " + producer.id + " dimension " +
                            std::to_string(dimension) + ": min=" + std::to_string(requested.lo));
                    }
                    if (requested.hi >= producer.extent[dimension]) {
                        bounds.diagnostics.push_back(
                            "Out-of-bounds read for " + producer.id + " dimension " +
                            std::to_string(dimension) + ": max=" + std::to_string(requested.hi) +
                            " extent=" + std::to_string(producer.extent[dimension]));
                    }
                }
            }

            if (slice_valid || !slice.dimensions.empty()) bounds.slices.push_back(std::move(slice));
        }

        for (std::size_t dimension = 0; dimension < producer.extent.size(); ++dimension) {
            Interval global;
            bool has = false;
            for (const BoundsSlice& slice : bounds.slices) {
                if (dimension >= slice.dimensions.size()) continue;
                global = has ? uniteIntervals(global, slice.dimensions[dimension])
                             : slice.dimensions[dimension];
                has = true;
            }
            bounds.global.push_back(has ? global : Interval{0, producer.extent[dimension] - 1});
        }

        // Symbolic endpoint formulas in the enclosing anchor loop variables.
        std::map<std::string, std::pair<Expr, Expr>> symbolic_ranges;
        for (int i = 0; i < level; ++i) {
            const Axis& axis = consumer.schedule.axes[static_cast<std::size_t>(i)];
            if (axis.kind == AxisKind::Fused) {
                symbolic_ranges[axis.name] = {Expr::variable(axis.name), Expr::variable(axis.name)};
                for (const AliasSpec& alias : axis.aliases) {
                    symbolic_ranges[alias.name] = {alias.value, alias.value};
                }
            } else {
                symbolic_ranges[axis.name] = {Expr::variable(axis.name), Expr::variable(axis.name)};
            }
        }
        for (std::size_t i = static_cast<std::size_t>(level); i < consumer.schedule.axes.size(); ++i) {
            const Axis& axis = consumer.schedule.axes[i];
            if (axis.kind == AxisKind::Fused) {
                symbolic_ranges[axis.name] = {Expr::constant(0), Expr::constant(axis.extent - 1)};
                for (const AliasSpec& alias : axis.aliases) {
                    symbolic_ranges[alias.name] = {Expr::constant(alias.domain.lo),
                                                   Expr::constant(alias.domain.hi)};
                }
            } else {
                Expr high = Expr::constant(axis.extent - 1);
                if (axis.kind == AxisKind::SplitInner) {
                    high = axisExtentExpression(axis) - Expr::constant(1);
                }
                symbolic_ranges[axis.name] = {Expr::constant(0), high};
            }
        }

        for (std::size_t dimension = 0; dimension < producer.extent.size(); ++dimension) {
            bool has = false;
            Expr low = Expr::constant(0);
            Expr high = Expr::constant(-1);
            for (const Access& access : consumer.reads) {
                if (access.producer != producer.id || dimension >= access.coordinate.size()) continue;
                AffineExpr composed =
                    bounds_detail::composeAccess(consumer, access.coordinate[dimension]);
                Expr access_low = Expr::constant(composed.constant());
                Expr access_high = access_low;
                for (const auto& [variable, coefficient] : composed.terms()) {
                    auto range_it = symbolic_ranges.find(variable);
                    if (range_it == symbolic_ranges.end()) {
                        throw ScheduleError("Symbolic bounds missing range for " + variable);
                    }
                    const Expr& range_low = range_it->second.first;
                    const Expr& range_high = range_it->second.second;
                    if (coefficient >= 0) {
                        access_low = access_low + Expr::scale(range_low, coefficient);
                        access_high = access_high + Expr::scale(range_high, coefficient);
                    } else {
                        access_low = access_low + Expr::scale(range_high, coefficient);
                        access_high = access_high + Expr::scale(range_low, coefficient);
                    }
                }
                if (!has) {
                    low = access_low;
                    high = access_high;
                    has = true;
                } else {
                    low = Expr::minimum(low, access_low);
                    high = Expr::maximum(high, access_high);
                }
            }
            if (!has) {
                low = Expr::constant(bounds.global[dimension].lo);
                high = Expr::constant(bounds.global[dimension].hi);
            }
            bounds.symbolicLo.push_back(low);
            bounds.symbolicHi.push_back(high);
            const std::vector<std::string> variables = high.variables();
            bool exact = true;
            for (const std::string& variable : variables) {
                if (std::find(bounds.prefixVariables.begin(), bounds.prefixVariables.end(),
                              variable) == bounds.prefixVariables.end()) {
                    exact = false;
                    break;
                }
            }
            bounds.symbolicExact.push_back(exact);
        }

        report.placements.push_back(std::move(bounds));
    }
};

struct StaticIssue {
    std::string stage;
    std::string producer;
    std::size_t dimension;
    std::int64_t minimum;
    std::int64_t maximum;
    std::int64_t extent;
    std::string message;
};

class StaticChecker {
public:
    static std::vector<StaticIssue> check(const Graph& graph) {
        std::vector<StaticIssue> issues;
        for (const Stage& stage : graph.stages) {
            const std::vector<VarEnv> environments =
                bounds_detail::enumerateAllLoopEnvironments(stage.schedule);
            for (std::size_t access_index = 0; access_index < stage.reads.size(); ++access_index) {
                const Access& access = stage.reads[access_index];
                const std::vector<std::int64_t>* shape = producerShape(graph, access.producer);
                if (shape == nullptr) continue;
                for (std::size_t dimension = 0; dimension < access.coordinate.size(); ++dimension) {
                    AffineExpr composed =
                        bounds_detail::composeAccess(stage, access.coordinate[dimension]);
                    std::int64_t minimum = std::numeric_limits<std::int64_t>::max();
                    std::int64_t maximum = std::numeric_limits<std::int64_t>::min();
                    for (const VarEnv& environment : environments) {
                        const std::int64_t value = composed.eval(environment);
                        minimum = std::min(minimum, value);
                        maximum = std::max(maximum, value);
                        if (value < 0 || value >= (*shape)[dimension]) {
                            StaticIssue issue;
                            issue.stage = stage.id;
                            issue.producer = access.producer;
                            issue.dimension = dimension;
                            issue.minimum = minimum;
                            issue.maximum = maximum;
                            issue.extent = (*shape)[dimension];
                            issue.message = "Static access out of bounds";
                            issues.push_back(issue);
                            break;
                        }
                    }
                }
            }
        }
        return issues;
    }

    static const std::vector<std::int64_t>* producerShape(const Graph& graph,
                                                         const std::string& producer) {
        auto input = graph.inputs.find(producer);
        if (input != graph.inputs.end()) return &input->second.shape;
        if (graph.hasStage(producer)) return &graph.stage(producer).extent;
        return nullptr;
    }
};

class GraphValidator {
public:
    static void validate(const Graph& graph) {
        std::map<std::string, std::size_t> unique_ids;
        for (std::size_t i = 0; i < graph.stages.size(); ++i) {
            const Stage& stage = graph.stages[i];
            if (stage.id.empty()) throw ScheduleError("Stage id must not be empty");
            if (!unique_ids.emplace(stage.id, i).second) {
                throw ScheduleError("Duplicate stage id: " + stage.id);
            }
            if (stage.dimensionNames.size() != stage.extent.size() || stage.extent.empty()) {
                throw ScheduleError("Stage " + stage.id + " has inconsistent tensor rank");
            }
            for (std::int64_t extent : stage.extent) {
                if (extent <= 0) throw ScheduleError("Stage " + stage.id + " has non-positive extent");
            }
            if (!stage.kernel) throw ScheduleError("Stage " + stage.id + " has no kernel");

            std::map<std::string, bool> dimension_names;
            for (const std::string& name : stage.dimensionNames) {
                if (!dimension_names.emplace(name, true).second) {
                    throw ScheduleError("Duplicate dimension name in stage " + stage.id);
                }
            }

            for (const Access& access : stage.reads) {
                const std::vector<std::int64_t>* shape = StaticChecker::producerShape(graph, access.producer);
                if (shape == nullptr) {
                    throw ScheduleError("Stage " + stage.id + " reads unknown producer " + access.producer);
                }
                if (access.coordinate.size() != shape->size()) {
                    throw ScheduleError("Access rank mismatch from " + stage.id + " to " + access.producer);
                }
                for (const AffineExpr& coordinate : access.coordinate) {
                    for (const auto& [variable, coefficient] : coordinate.terms()) {
                        if (!dimension_names.count(variable)) {
                            throw ScheduleError("Access in " + stage.id + " uses unknown dimension " + variable);
                        }
                    }
                }
            }

            if (stage.schedule.axes.size() != stage.dimensionNames.size() &&
                !stage.schedule.axes.empty()) {
                // Split/fuse transformations intentionally change axis count.
            }
            for (const Axis& axis : stage.schedule.axes) {
                if (axis.extent <= 0) throw ScheduleError("Stage " + stage.id + " has invalid axis extent");
            }
        }

        graph.topologicalOrder();

        for (const Stage& stage : graph.stages) {
            if (stage.placement.kind == PlacementKind::ComputeAt) {
                if (!graph.hasStage(stage.placement.consumer)) {
                    throw ScheduleError("compute_at consumer does not exist for " + stage.id);
                }
                const Stage& consumer = graph.stage(stage.placement.consumer);
                if (consumer.placement.kind == PlacementKind::Inline) {
                    throw ScheduleError("Cannot compute_at an inlined consumer: " + consumer.id);
                }
                if (stage.placement.loop_level < 0 ||
                    stage.placement.loop_level > static_cast<int>(consumer.schedule.axes.size())) {
                    throw ScheduleError("Invalid compute_at loop level for " + stage.id);
                }
                bool direct = false;
                for (const Access& access : consumer.reads) {
                    if (access.producer == stage.id) direct = true;
                }
                if (!direct) throw ScheduleError("compute_at edge is not a direct read: " + stage.id);
            }
            if (stage.placement.kind == PlacementKind::Inline) {
                bool consumer_exists = false;
                for (const Stage& consumer : graph.stages) {
                    for (const Access& access : consumer.reads) {
                        if (access.producer == stage.id) consumer_exists = true;
                    }
                }
                if (!consumer_exists) throw ScheduleError("Inlined stage has no consumer: " + stage.id);
            }
        }

        for (const std::string& output : graph.outputs) {
            if (!graph.hasStage(output)) throw ScheduleError("Unknown output stage: " + output);
            if (graph.stage(output).placement.kind != PlacementKind::Root) {
                throw ScheduleError("Captured output must be a root stage: " + output);
            }
        }

        std::vector<StaticIssue> issues = StaticChecker::check(graph);
        if (!issues.empty()) {
            const StaticIssue& first = issues.front();
            throw ScheduleError("Static bounds check failed in " + first.stage + " -> " +
                                first.producer + " dim " + std::to_string(first.dimension) +
                                ": interval [" + std::to_string(first.minimum) + ", " +
                                std::to_string(first.maximum) + "] vs extent " +
                                std::to_string(first.extent));
        }
    }
};

// ---------------------------------------------------------------------------
// Lowering to nested-loop AST
// ---------------------------------------------------------------------------

struct Program {
    std::unique_ptr<Stmt> root;
    BoundsReport bounds;
    std::vector<std::string> rootStages;
};

class Compiler {
public:
    static Program compile(Graph& graph) {
        GraphValidator::validate(graph);
        BoundsReport bounds = BoundsInference::infer(graph);
        if (!bounds.ok()) {
            throw ScheduleError("Bounds inference failed: " + bounds.errors.front());
        }

        Compiler compiler(graph, bounds);
        Program program;
        program.root = compiler.buildRoot();
        program.bounds = std::move(bounds);
        program.rootStages = compiler.root_stages_;
        return program;
    }

private:
    Compiler(Graph& graph, const BoundsReport& bounds) : graph_(graph), bounds_(bounds) {
        order_ = graph_.topologicalOrder();
        for (std::size_t i = 0; i < order_.size(); ++i) {
            rank_[graph_.stages[order_[i]].id] = static_cast<int>(i);
        }
    }

    Graph& graph_;
    const BoundsReport& bounds_;
    std::vector<std::size_t> order_;
    std::map<std::string, int> rank_;
    std::vector<std::string> root_stages_;

    const PlacementBounds& findBounds(const std::string& producer,
                                      const std::string& consumer,
                                      int level) const {
        return bounds_.require(producer, consumer, level);
    }

    std::unique_ptr<Stmt> buildRoot() {
        std::vector<std::string> roots;
        for (const Stage& stage : graph_.stages) {
            if (stage.placement.kind == PlacementKind::Root) roots.push_back(stage.id);
        }
        std::sort(roots.begin(), roots.end(), [&](const std::string& left, const std::string& right) {
            return rank_.at(left) < rank_.at(right);
        });
        root_stages_ = roots;

        AllocSpec root_allocations;
        for (const std::string& id : roots) {
            const Stage& stage = graph_.stage(id);
            AllocBinding binding;
            binding.buffer = id;
            for (std::int64_t extent : stage.extent) {
                binding.shape.push_back(Expr::constant(extent));
                binding.offset.push_back(Expr::constant(0));
            }
            root_allocations.bindings.push_back(std::move(binding));
        }

        std::vector<std::unique_ptr<Stmt>> body;
        for (const std::string& id : roots) body.push_back(lowerStage(id));
        for (const std::string& output : graph_.outputs) {
            body.push_back(Stmt::makeCapture(output, output));
        }
        return Stmt::makeAlloc(std::move(root_allocations), std::move(body));
    }

    std::unique_ptr<Stmt> lowerStage(const std::string& stage_id) {
        return lowerDepth(stage_id, 0);
    }

    std::unique_ptr<Stmt> lowerDepth(const std::string& stage_id, int depth) {
        const Stage& stage = graph_.stage(stage_id);
        if (depth == static_cast<int>(stage.schedule.axes.size())) {
            auto compute = Stmt::makeCompute(stage_id, stage_id);
            return attachAnchors(stage_id, depth, std::move(compute));
        }

        const Axis& axis = stage.schedule.axes[static_cast<std::size_t>(depth)];
        LoopSpec loop_spec;
        loop_spec.variable = axis.name;
        loop_spec.extent = axisExtentExpression(axis);
        loop_spec.aliases = axis.aliases;

        auto body = lowerDepth(stage_id, depth + 1);
        auto loop = Stmt::makeLoop(std::move(loop_spec), std::move(body));
        return attachAnchors(stage_id, depth, std::move(loop));
    }

    std::unique_ptr<Stmt> attachAnchors(const std::string& consumer_id,
                                        int level,
                                        std::unique_ptr<Stmt> continuation) {
        std::vector<const Stage*> anchors;
        for (const Stage& candidate : graph_.stages) {
            if (candidate.placement.kind == PlacementKind::ComputeAt &&
                candidate.placement.consumer == consumer_id &&
                candidate.placement.loop_level == level) {
                anchors.push_back(&candidate);
            }
        }
        if (anchors.empty()) return continuation;

        std::sort(anchors.begin(), anchors.end(), [&](const Stage* left, const Stage* right) {
            return rank_.at(left->id) < rank_.at(right->id);
        });

        AllocSpec allocation;
        std::vector<std::unique_ptr<Stmt>> body;
        for (const Stage* producer : anchors) {
            const PlacementBounds& pb =
                findBounds(producer->id, consumer_id, level);
            AllocBinding binding;
            binding.buffer = producer->id;
            for (std::size_t dimension = 0; dimension < producer->extent.size(); ++dimension) {
                auto [low, high] = pb.bindingRange(dimension);
                binding.offset.push_back(low);
                binding.shape.push_back(Expr::add(Expr::subtract(high, low), Expr::constant(1)));
            }
            allocation.bindings.push_back(std::move(binding));
            body.push_back(lowerStage(producer->id));
        }
        body.push_back(std::move(continuation));
        return Stmt::makeAlloc(std::move(allocation), std::move(body));
    }
};

// ---------------------------------------------------------------------------
// Lightweight tensor interpreter
// ---------------------------------------------------------------------------

struct Buffer {
    std::string name;
    std::vector<std::int64_t> shape;
    std::vector<std::int64_t> offset;
    std::vector<double> data;

    std::int64_t elements() const {
        std::int64_t result = 1;
        for (std::int64_t extent : shape) result *= extent;
        return result;
    }

    bool localIndex(const std::vector<std::int64_t>& logical,
                    std::vector<std::int64_t>& local) const {
        local.resize(shape.size());
        for (std::size_t d = 0; d < shape.size(); ++d) {
            local[d] = logical[d] - offset[d];
            if (local[d] < 0 || local[d] >= shape[d]) return false;
        }
        return true;
    }

    std::size_t linearIndex(const std::vector<std::int64_t>& index) const {
        std::size_t result = 0;
        std::size_t stride = 1;
        for (std::size_t d = shape.size(); d-- > 0;) {
            result += static_cast<std::size_t>(index[d]) * stride;
            stride *= static_cast<std::size_t>(shape[d]);
        }
        return result;
    }
};

struct AllocRecord {
    std::int64_t sequence = 0;
    std::string buffer;
    std::vector<std::int64_t> shape;
    std::vector<std::int64_t> offset;
    std::int64_t elements = 0;
};

struct ExecutionResult {
    std::map<std::string, std::vector<double>> outputs;
    std::vector<AllocRecord> allocations;
    std::int64_t peakLiveElements = 0;
};

class ExecutionContext {
public:
    ExecutionContext(const Graph& graph, ExecutionResult& result)
        : graph_(graph), result_(result) {}

    void execute(const Stmt& statement) {
        switch (statement.kind) {
        case Stmt::SEQUENCE:
            executeChildren(statement);
            break;
        case Stmt::LOOP:
            executeLoop(statement);
            break;
        case Stmt::ALLOC:
            executeAlloc(statement);
            break;
        case Stmt::COMPUTE:
            executeCompute(statement);
            break;
        case Stmt::CAPTURE:
            executeCapture(statement);
            break;
        }
    }

    double readProducer(const std::string& producer_id,
                        const std::vector<std::int64_t>& coordinates) {
        auto input = graph_.inputs.find(producer_id);
        if (input != graph_.inputs.end()) return readTensor(input->second, coordinates);

        const Stage& producer = graph_.stage(producer_id);
        if (producer.placement.kind == PlacementKind::Inline) {
            return evaluateInline(producer, coordinates);
        }

        auto buffer_it = buffers_.find(producer_id);
        if (buffer_it == buffers_.end()) {
            throw ScheduleError("Producer buffer is not alive: " + producer_id);
        }
        const Buffer& buffer = *buffer_it->second;
        std::vector<std::int64_t> local;
        if (!buffer.localIndex(coordinates, local)) {
            throw ScheduleError("Runtime out-of-bounds read from " + producer_id);
        }
        return buffer.data[buffer.linearIndex(local)];
    }

private:
    const Graph& graph_;
    ExecutionResult& result_;
    VarEnv variables_;
    std::unordered_map<std::string, std::shared_ptr<Buffer>> buffers_;
    std::int64_t live_elements_ = 0;

    void executeChildren(const Stmt& statement) {
        for (const std::unique_ptr<Stmt>& child : statement.children) execute(*child);
    }

    void executeLoop(const Stmt& statement) {
        const std::int64_t extent = statement.loop.extent.eval(variables_);
        if (extent < 0) throw ScheduleError("Loop extent is negative for " + statement.loop.variable);

        struct SavedVariable {
            std::string name;
            bool exists;
            std::int64_t value;
        };
        std::vector<SavedVariable> saved;
        auto save_variable = [&](const std::string& name) {
            auto it = variables_.find(name);
            if (it == variables_.end()) saved.push_back({name, false, 0});
            else saved.push_back({name, true, it->second});
        };
        save_variable(statement.loop.variable);
        for (const AliasSpec& alias : statement.loop.aliases) save_variable(alias.name);
        auto restore_variables = [&]() {
            for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
                if (it->exists) variables_[it->name] = it->value;
                else variables_.erase(it->name);
            }
        };

        try {
            for (std::int64_t value = 0; value < extent; ++value) {
                variables_[statement.loop.variable] = value;
                for (const AliasSpec& alias : statement.loop.aliases) {
                    variables_[alias.name] = alias.value.eval(variables_);
                }
                execute(*statement.children.front());
            }
        } catch (...) {
            restore_variables();
            throw;
        }
        restore_variables();
    }

    void executeAlloc(const Stmt& statement) {
        std::vector<std::shared_ptr<Buffer>> created;
        for (const AllocBinding& binding : statement.alloc.bindings) {
            auto buffer = std::make_shared<Buffer>();
            buffer->name = binding.buffer;
            std::int64_t elements = 1;
            for (const Expr& shape_expression : binding.shape) {
                const std::int64_t extent = shape_expression.eval(variables_);
                if (extent <= 0) {
                    throw ScheduleError("Invalid allocation shape for " + binding.buffer);
                }
                buffer->shape.push_back(extent);
                elements *= extent;
            }
            for (const Expr& offset_expression : binding.offset) {
                buffer->offset.push_back(offset_expression.eval(variables_));
            }
            buffer->data.assign(static_cast<std::size_t>(elements), 0.0);
            buffers_[binding.buffer] = buffer;
            created.push_back(buffer);

            AllocRecord record;
            record.sequence = static_cast<std::int64_t>(result_.allocations.size()) + 1;
            record.buffer = binding.buffer;
            record.shape = buffer->shape;
            record.offset = buffer->offset;
            record.elements = elements;
            result_.allocations.push_back(std::move(record));

            live_elements_ += elements;
            result_.peakLiveElements = std::max(result_.peakLiveElements, live_elements_);
        }

        try {
            executeChildren(statement);
        } catch (...) {
            cleanupAllocations(created);
            throw;
        }
        cleanupAllocations(created);
    }

    void cleanupAllocations(const std::vector<std::shared_ptr<Buffer>>& created) {
        for (const std::shared_ptr<Buffer>& buffer : created) {
            live_elements_ -= buffer->elements();
            buffers_.erase(buffer->name);
        }
    }

    void executeCompute(const Stmt& statement) {
        const Stage& stage = graph_.stage(statement.stage);
        std::vector<std::int64_t> output_coordinates(stage.dimensionNames.size());
        for (std::size_t d = 0; d < stage.dimensionNames.size(); ++d) {
            output_coordinates[d] = stage.schedule.logicalMap[d].eval(variables_);
        }

        KernelContext context;
        context.readAccess = [&, this](std::size_t access_index) -> double {
            if (access_index >= stage.reads.size()) {
                throw ScheduleError("Invalid access index in stage " + stage.id);
            }
            const Access& access = stage.reads[access_index];
            VarEnv coordinate_environment;
            for (std::size_t d = 0; d < stage.dimensionNames.size(); ++d) {
                coordinate_environment[stage.dimensionNames[d]] = output_coordinates[d];
            }
            std::vector<std::int64_t> coordinates;
            coordinates.reserve(access.coordinate.size());
            for (const AffineExpr& expression : access.coordinate) {
                coordinates.push_back(expression.eval(coordinate_environment));
            }
            return readProducer(access.producer, coordinates);
        };
        context.readProducer = [this](const std::string& id,
                                     const std::vector<std::int64_t>& coordinates) {
            return readProducer(id, coordinates);
        };

        const double value = stage.kernel(output_coordinates, context);

        auto buffer_it = buffers_.find(statement.buffer);
        if (buffer_it == buffers_.end()) {
            throw ScheduleError("Compute target buffer is not alive: " + statement.buffer);
        }
        Buffer& buffer = *buffer_it->second;
        std::vector<std::int64_t> local;
        if (buffer.localIndex(output_coordinates, local)) {
            buffer.data[buffer.linearIndex(local)] = value;
        }
    }

    void executeCapture(const Stmt& statement) {
        auto buffer_it = buffers_.find(statement.buffer);
        if (buffer_it == buffers_.end()) {
            throw ScheduleError("Capture buffer is not alive: " + statement.buffer);
        }
        result_.outputs[statement.stage] = buffer_it->second->data;
    }

    double evaluateInline(const Stage& stage,
                          const std::vector<std::int64_t>& coordinates) {
        VarEnv coordinate_environment;
        for (std::size_t d = 0; d < stage.dimensionNames.size(); ++d) {
            coordinate_environment[stage.dimensionNames[d]] = coordinates[d];
        }

        KernelContext context;
        context.readAccess = [&, this](std::size_t access_index) -> double {
            const Access& access = stage.reads.at(access_index);
            std::vector<std::int64_t> access_coordinates;
            for (const AffineExpr& expression : access.coordinate) {
                access_coordinates.push_back(expression.eval(coordinate_environment));
            }
            return readProducer(access.producer, access_coordinates);
        };
        context.readProducer = [this](const std::string& id,
                                     const std::vector<std::int64_t>& coords) {
            return readProducer(id, coords);
        };
        return stage.kernel(coordinates, context);
    }

    static double readTensor(const TensorData& tensor,
                             const std::vector<std::int64_t>& coordinates) {
        if (coordinates.size() != tensor.shape.size()) {
            throw ScheduleError("Tensor coordinate rank mismatch for " + tensor.id);
        }
        std::vector<std::size_t> strides(tensor.shape.size(), 1);
        std::size_t stride = 1;
        for (std::size_t d = tensor.shape.size(); d-- > 0;) {
            strides[d] = stride;
            stride *= static_cast<std::size_t>(tensor.shape[d]);
        }
        std::size_t index = 0;
        for (std::size_t d = 0; d < coordinates.size(); ++d) {
            if (coordinates[d] < 0 || coordinates[d] >= tensor.shape[d]) {
                throw ScheduleError("Out-of-bounds access to input tensor " + tensor.id);
            }
            index += static_cast<std::size_t>(coordinates[d]) * strides[d];
        }
        return tensor.data.at(index);
    }
};

class Interpreter {
public:
    ExecutionResult run(const Program& program, const Graph& graph) {
        ExecutionResult result;
        ExecutionContext context(graph, result);
        context.execute(*program.root);
        return result;
    }
};

} // namespace tsched
