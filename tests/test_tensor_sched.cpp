#include "tensor_sched/tensor_sched.hpp"

#include <cmath>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

using namespace tsched;

namespace {

int g_failures = 0;

#define EXPECT_TRUE(condition)                                                                       \
    do {                                                                                            \
        if (!(condition)) {                                                                        \
            std::cerr << "EXPECT_TRUE failed at " << __FILE__ << ":" << __LINE__ << " : " << #condition \
                      << '\n';                                                                       \
            ++g_failures;                                                                           \
        }                                                                                           \
    } while (0)

#define EXPECT_EQ(actual, expected)                                                                  \
    do {                                                                                            \
        auto actual_value_ = (actual);                                                              \
        auto expected_value_ = (expected);                                                         \
        if (!(actual_value_ == expected_value_)) {                                                   \
            std::cerr << "EXPECT_EQ failed at " << __FILE__ << ":" << __LINE__                                       \
                      << " : " << #actual << " != " << #expected << '\n';                            \
            ++g_failures;                                                                           \
        }                                                                                           \
    } while (0)

template <typename Function>
bool throwsScheduleError(Function function) {
    try {
        function();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

bool closeDouble(double actual, double expected) {
    return std::abs(actual - expected) <= 1e-9;
}

void expectCloseVector(const std::vector<double>& actual,
                      const std::vector<double>& expected,
                      const std::string& label) {
    EXPECT_EQ(actual.size(), expected.size());
    const std::size_t count = std::min(actual.size(), expected.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (!closeDouble(actual[i], expected[i])) {
            std::cerr << "Mismatch in " << label << " at element " << i << ": actual=" << actual[i]
                      << " expected=" << expected[i] << '\n';
            ++g_failures;
            return;
        }
    }
}

struct ConvFixture {
    Graph graph;
    TensorData input;
    std::vector<double> kernel1;
    std::vector<double> kernel2;
};

ConvFixture makeConvFixture(bool add_relu_output) {
    ConvFixture fixture;
    fixture.input.id = "input";
    fixture.input.shape = {12, 16};
    fixture.input.data.resize(12 * 16);
    for (int y = 0; y < 12; ++y) {
        for (int x = 0; x < 16; ++x) {
            fixture.input.data[static_cast<std::size_t>(y) * 16 + x] =
                static_cast<double>(((y * 5 + x * 3 + 2) % 11) - 5);
        }
    }

    fixture.kernel1 = {1.0, 2.0, 1.0, 0.0, 0.0, 0.0, -1.0, -2.0, -1.0};
    fixture.kernel2 = {1.0, 0.0, -1.0, 2.0, 0.0, -2.0, 1.0, 0.0, -1.0};
    fixture.graph.addInput(fixture.input);

    Stage conv1;
    conv1.id = "conv1";
    conv1.dimensionNames = {"y", "x"};
    conv1.extent = {10, 14};
    for (int ky = 0; ky < 3; ++ky) {
        for (int kx = 0; kx < 3; ++kx) {
            Access access;
            access.producer = "input";
            access.coordinate = {AffineExpr("y") + AffineExpr(ky),
                                 AffineExpr("x") + AffineExpr(kx)};
            conv1.reads.push_back(std::move(access));
        }
    }
    conv1.kernel = [weights = fixture.kernel1](const std::vector<std::int64_t>&,
                                               KernelContext& context) {
        double sum = 0.0;
        std::size_t access_index = 0;
        for (int ky = 0; ky < 3; ++ky) {
            for (int kx = 0; kx < 3; ++kx) {
                sum += weights[access_index] * context.access(access_index);
                ++access_index;
            }
        }
        return sum;
    };
    fixture.graph.addStage(std::move(conv1));

    Stage conv2;
    conv2.id = "conv2";
    conv2.dimensionNames = {"y", "x"};
    conv2.extent = {4, 6};
    for (int ky = 0; ky < 3; ++ky) {
        for (int kx = 0; kx < 3; ++kx) {
            Access access;
            access.producer = "conv1";
            access.coordinate = {AffineExpr("y") * 2 + AffineExpr(ky),
                                 AffineExpr("x") * 2 + AffineExpr(kx)};
            conv2.reads.push_back(std::move(access));
        }
    }
    conv2.kernel = [weights = fixture.kernel2](const std::vector<std::int64_t>&,
                                                KernelContext& context) {
        double sum = 0.0;
        std::size_t access_index = 0;
        for (int ky = 0; ky < 3; ++ky) {
            for (int kx = 0; kx < 3; ++kx) {
                sum += weights[access_index] * context.access(access_index);
                ++access_index;
            }
        }
        return sum;
    };
    fixture.graph.addStage(std::move(conv2));

    if (add_relu_output) {
        Stage output;
        output.id = "out";
        output.dimensionNames = {"y", "x"};
        output.extent = {4, 6};
        Access identity;
        identity.producer = "conv2";
        identity.coordinate = {AffineExpr("y"), AffineExpr("x")};
        output.reads.push_back(std::move(identity));
        output.kernel = [](const std::vector<std::int64_t>&, KernelContext& context) {
            return std::max(0.0, context.access(0));
        };
        fixture.graph.addStage(std::move(output));
        fixture.graph.setOutput("out");
    } else {
        fixture.graph.setOutput("conv2");
    }

    return fixture;
}

std::vector<double> referenceConv1(const TensorData& input,
                                   const std::vector<double>& weights) {
    std::vector<double> conv1(10 * 14, 0.0);
    for (int y = 0; y < 10; ++y) {
        for (int x = 0; x < 14; ++x) {
            double sum = 0.0;
            int index = 0;
            for (int ky = 0; ky < 3; ++ky) {
                for (int kx = 0; kx < 3; ++kx) {
                    const int input_y = y + ky;
                    const int input_x = x + kx;
                    sum += weights[index++] * input.data[input_y * 16 + input_x];
                }
            }
            conv1[y * 14 + x] = sum;
        }
    }
    return conv1;
}

std::vector<double> referenceConv2(const TensorData& input,
                                   const std::vector<double>& kernel1,
                                   const std::vector<double>& kernel2) {
    const std::vector<double> conv1 = referenceConv1(input, kernel1);
    std::vector<double> conv2(4 * 6, 0.0);
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 6; ++x) {
            double sum = 0.0;
            int index = 0;
            for (int ky = 0; ky < 3; ++ky) {
                for (int kx = 0; kx < 3; ++kx) {
                    const int producer_y = 2 * y + ky;
                    const int producer_x = 2 * x + kx;
                    sum += kernel2[index++] * conv1[producer_y * 14 + producer_x];
                }
            }
            conv2[y * 6 + x] = sum;
        }
    }
    return conv2;
}

ExecutionResult runCompiled(Graph& graph) {
    Program program = Compiler::compile(graph);
    Interpreter interpreter;
    return interpreter.run(program, graph);
}

std::vector<const AllocRecord*> allocationsNamed(const ExecutionResult& result,
                                                const std::string& name) {
    std::vector<const AllocRecord*> records;
    for (const AllocRecord& record : result.allocations) {
        if (record.buffer == name) records.push_back(&record);
    }
    return records;
}

void testIntervalProjection() {
    AffineExpr expression = AffineExpr("a", 2) - AffineExpr("b", 3) + AffineExpr(1);
    std::map<std::string, Interval> ranges = {
        {"a", Interval{0, 4}},
        {"b", Interval{1, 5}},
    };
    const Interval projected = projectAffine(expression, ranges);
    EXPECT_EQ(projected.lo, static_cast<std::int64_t>(-14));
    EXPECT_EQ(projected.hi, static_cast<std::int64_t>(6));
}

void testSchedulePrimitivesAndValidation() {
    Schedule schedule;
    schedule.dimensionNames = {"y", "x"};
    schedule.shape = {10, 10};
    schedule.initialize();

    schedule.split("y", 3);
    EXPECT_EQ(schedule.axes.size(), 3u);
    EXPECT_EQ(schedule.axes[0].name, std::string("y.outer"));
    EXPECT_EQ(schedule.axes[0].extent, static_cast<std::int64_t>(4));
    EXPECT_EQ(schedule.axes[1].name, std::string("y.inner"));
    EXPECT_EQ(schedule.axes[1].extent, static_cast<std::int64_t>(3));
    EXPECT_EQ(schedule.axes[2].name, std::string("x"));

    VarEnv environment = {{"y.outer", 2}, {"y.inner", 1}};
    EXPECT_EQ(schedule.logicalMap[0].eval(environment), static_cast<std::int64_t>(7));

    schedule.reorder({"x", "y.inner", "y.outer"});
    EXPECT_EQ(schedule.axes[0].name, std::string("x"));
    EXPECT_EQ(schedule.axes[1].name, std::string("y.inner"));
    EXPECT_EQ(schedule.axes[2].name, std::string("y.outer"));

    Schedule fused;
    fused.dimensionNames = {"y", "x"};
    fused.shape = {6, 8};
    fused.initialize();
    fused.fuse("y", "x");
    EXPECT_EQ(fused.axes.size(), 1u);
    EXPECT_EQ(fused.axes[0].kind, AxisKind::Fused);
    EXPECT_EQ(fused.axes[0].extent, static_cast<std::int64_t>(48));

    EXPECT_TRUE(throwsScheduleError([&] { schedule.split("missing", 2); }));
    EXPECT_TRUE(throwsScheduleError([&] { schedule.split("x", 0); }));
    EXPECT_TRUE(throwsScheduleError([&] { schedule.reorder({"x", "y.outer"}); }));

    Schedule bad_fuse;
    bad_fuse.dimensionNames = {"y", "x", "z"};
    bad_fuse.shape = {4, 4, 4};
    bad_fuse.initialize();
    bad_fuse.split("y", 2);
    EXPECT_TRUE(throwsScheduleError([&] { bad_fuse.fuse("y.inner", "z"); }));
}

void testFusedAndTailExecution() {
    Graph graph;
    TensorData input;
    input.id = "input";
    input.shape = {6, 8};
    input.data.resize(48);
    for (std::size_t i = 0; i < input.data.size(); ++i) input.data[i] = static_cast<double>(i % 7);
    graph.addInput(input);

    Stage scale;
    scale.id = "scale";
    scale.dimensionNames = {"y", "x"};
    scale.extent = {6, 8};
    Access identity;
    identity.producer = "input";
    identity.coordinate = {AffineExpr("y"), AffineExpr("x")};
    scale.reads.push_back(identity);
    scale.kernel = [](const std::vector<std::int64_t>&, KernelContext& context) {
        return 2.0 * context.access(0);
    };
    graph.addStage(std::move(scale));
    graph.setOutput("scale");
    graph.stage("scale").schedule.fuse("y", "x");

    ExecutionResult result = runCompiled(graph);
    const std::vector<double>& output = result.outputs.at("scale");
    EXPECT_EQ(output.size(), 48u);
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 8; ++x) {
            const double expected = 2.0 * static_cast<double>((y * 8 + x) % 7);
            EXPECT_TRUE(closeDouble(output[y * 8 + x], expected));
        }
    }
    EXPECT_EQ(result.allocations.size(), 1u);
    EXPECT_EQ(result.allocations[0].shape, (std::vector<std::int64_t>{6, 8}));
}

void testNonDivisibleSplitExecution() {
    Graph graph;
    TensorData input;
    input.id = "input";
    input.shape = {5, 7};
    input.data.resize(35);
    for (std::size_t i = 0; i < input.data.size(); ++i) input.data[i] = static_cast<double>(i + 1);
    graph.addInput(input);

    Stage copy;
    copy.id = "copy";
    copy.dimensionNames = {"y", "x"};
    copy.extent = {5, 7};
    Access identity;
    identity.producer = "input";
    identity.coordinate = {AffineExpr("y"), AffineExpr("x")};
    copy.reads.push_back(identity);
    copy.kernel = [](const std::vector<std::int64_t>& coordinates, KernelContext& context) {
        if (coordinates[0] < 0 || coordinates[1] < 0) throw std::runtime_error("negative coordinate");
        return context.access(0);
    };
    graph.addStage(std::move(copy));
    graph.setOutput("copy");

    Schedule& schedule = graph.stage("copy").schedule;
    schedule.split("y", 2);
    schedule.split("x", 3);
    schedule.reorder({"y.outer", "x.outer", "y.inner", "x.inner"});

    ExecutionResult result = runCompiled(graph);
    const std::vector<double>& output = result.outputs.at("copy");
    EXPECT_EQ(output.size(), 35u);
    for (std::size_t i = 0; i < 35; ++i) {
        EXPECT_TRUE(closeDouble(output[i], static_cast<double>(i + 1)));
    }
}

void testTwoLevelTilingBoundsAndCorrectness() {
    ConvFixture reference_fixture = makeConvFixture(false);
    ExecutionResult reference_result = runCompiled(reference_fixture.graph);
    const std::vector<double> direct_reference =
        referenceConv2(reference_fixture.input, reference_fixture.kernel1,
                      reference_fixture.kernel2);
    expectCloseVector(reference_result.outputs.at("conv2"), direct_reference,
                      "unscheduled interpreter vs direct convolution");

    ConvFixture scheduled = makeConvFixture(false);
    Graph& graph = scheduled.graph;
    Schedule& conv2_schedule = graph.stage("conv2").schedule;
    conv2_schedule.split("y", 3);
    conv2_schedule.split("x", 4);
    conv2_schedule.reorder({"y.outer", "x.outer", "y.inner", "x.inner"});
    graph.computeAt("conv1", "conv2", 2);

    Program program = Compiler::compile(graph);
    Interpreter interpreter;
    ExecutionResult result = interpreter.run(program, graph);

    expectCloseVector(result.outputs.at("conv2"), reference_result.outputs.at("conv2"),
                      "tiled compute_at schedule vs unscheduled");
    expectCloseVector(result.outputs.at("conv2"), direct_reference,
                      "tiled compute_at schedule vs direct");

    const PlacementBounds& bounds = program.bounds.require("conv1", "conv2", 2);
    EXPECT_EQ(bounds.slices.size(), 4u);

    struct ExpectedSlice {
        std::vector<std::int64_t> shape;
        std::vector<std::int64_t> offset;
    };
    const std::vector<ExpectedSlice> expected = {
        {{7, 9}, {0, 0}},
        {{7, 5}, {0, 8}},
        {{3, 9}, {6, 0}},
        {{3, 5}, {6, 8}},
    };

    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(bounds.slices[i].shape, expected[i].shape);
        EXPECT_EQ(bounds.slices[i].offset, expected[i].offset);
        EXPECT_EQ(bounds.slices[i].dimensions[0].lo, expected[i].offset[0]);
        EXPECT_EQ(bounds.slices[i].dimensions[1].lo, expected[i].offset[1]);
    }

    const std::vector<const AllocRecord*> conv1_records =
        allocationsNamed(result, "conv1");
    EXPECT_EQ(conv1_records.size(), 4u);
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(conv1_records[i]->shape, expected[i].shape);
        EXPECT_EQ(conv1_records[i]->offset, expected[i].offset);
        EXPECT_EQ(conv1_records[i]->elements,
                  expected[i].shape[0] * expected[i].shape[1]);
    }

    const std::vector<const AllocRecord*> conv2_records =
        allocationsNamed(result, "conv2");
    EXPECT_EQ(conv2_records.size(), 1u);
    EXPECT_EQ(conv2_records[0]->shape, (std::vector<std::int64_t>{4, 6}));
    EXPECT_EQ(result.peakLiveElements, static_cast<std::int64_t>(24 + 7 * 9));
}

void testComputeInlineFusion() {
    ConvFixture fixture = makeConvFixture(false);
    fixture.graph.computeInline("conv1");

    ExecutionResult result = runCompiled(fixture.graph);
    const std::vector<double> expected =
        referenceConv2(fixture.input, fixture.kernel1, fixture.kernel2);
    expectCloseVector(result.outputs.at("conv2"), expected, "compute_inline");

    EXPECT_TRUE(allocationsNamed(result, "conv1").empty());
    EXPECT_EQ(result.allocations.size(), 1u);
    EXPECT_EQ(result.allocations[0].buffer, std::string("conv2"));
}

void testMultiLevelComputeAtChain() {
    ConvFixture fixture = makeConvFixture(true);
    Graph& graph = fixture.graph;

    Schedule& output_schedule = graph.stage("out").schedule;
    output_schedule.split("y", 3);
    output_schedule.split("x", 4);
    output_schedule.reorder({"y.outer", "x.outer", "y.inner", "x.inner"});
    graph.computeAt("conv2", "out", 2);

    Schedule& conv2_schedule = graph.stage("conv2").schedule;
    conv2_schedule.split("y", 3);
    conv2_schedule.split("x", 4);
    conv2_schedule.reorder({"y.outer", "x.outer", "y.inner", "x.inner"});
    graph.computeAt("conv1", "conv2", 2);

    Program program = Compiler::compile(graph);
    ExecutionResult result = Interpreter{}.run(program, graph);

    const std::vector<double> conv2_reference =
        referenceConv2(fixture.input, fixture.kernel1, fixture.kernel2);
    std::vector<double> expected_output(conv2_reference.size());
    for (std::size_t i = 0; i < conv2_reference.size(); ++i) {
        expected_output[i] = std::max(0.0, conv2_reference[i]);
    }
    expectCloseVector(result.outputs.at("out"), expected_output, "nested compute_at chain");

    const PlacementBounds& conv2_bounds = program.bounds.require("conv2", "out", 2);
    const std::vector<std::vector<std::int64_t>> expected_conv2_shapes = {
        {3, 4}, {3, 2}, {1, 4}, {1, 2}};
    const std::vector<std::vector<std::int64_t>> expected_conv2_offsets = {
        {0, 0}, {0, 4}, {3, 0}, {3, 4}};
    EXPECT_EQ(conv2_bounds.slices.size(), 4u);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(conv2_bounds.slices[i].shape, expected_conv2_shapes[i]);
        EXPECT_EQ(conv2_bounds.slices[i].offset, expected_conv2_offsets[i]);
    }

    const PlacementBounds& conv1_bounds = program.bounds.require("conv1", "conv2", 2);
    const std::vector<std::vector<std::int64_t>> expected_conv1_shapes = {
        {7, 9}, {7, 5}, {3, 9}, {3, 5}};
    EXPECT_EQ(conv1_bounds.slices.size(), 4u);

    const std::vector<const AllocRecord*> out_records = allocationsNamed(result, "out");
    const std::vector<const AllocRecord*> conv2_records = allocationsNamed(result, "conv2");
    const std::vector<const AllocRecord*> conv1_records = allocationsNamed(result, "conv1");
    EXPECT_EQ(out_records.size(), 1u);
    EXPECT_EQ(conv2_records.size(), 4u);
    EXPECT_EQ(conv1_records.size(), 16u);

    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(conv2_records[i]->shape, expected_conv2_shapes[i]);
        EXPECT_EQ(conv2_records[i]->offset, expected_conv2_offsets[i]);
    }
    for (std::size_t i = 0; i < 16; ++i) {
        const std::size_t cycle = i % 4;
        EXPECT_EQ(conv1_records[i]->shape, expected_conv1_shapes[cycle]);
        EXPECT_EQ(conv1_records[i]->elements,
                  expected_conv1_shapes[cycle][0] * expected_conv1_shapes[cycle][1]);
    }
    EXPECT_EQ(result.peakLiveElements, static_cast<std::int64_t>(24 + 12 + 63));
}

void testComputeAtAllLevels() {
    for (int level = 0; level <= 4; ++level) {
        ConvFixture fixture = makeConvFixture(false);
        Graph& graph = fixture.graph;
        Schedule& schedule = graph.stage("conv2").schedule;
        schedule.split("y", 3);
        schedule.split("x", 4);
        schedule.reorder({"y.outer", "x.outer", "y.inner", "x.inner"});
        graph.computeAt("conv1", "conv2", level);

        Program program = Compiler::compile(graph);
        ExecutionResult result = Interpreter{}.run(program, graph);
        const std::vector<double> expected =
            referenceConv2(fixture.input, fixture.kernel1, fixture.kernel2);
        expectCloseVector(result.outputs.at("conv2"), expected,
                          "compute_at level " + std::to_string(level));

        const PlacementBounds& bounds = program.bounds.require("conv1", "conv2", level);
        const std::vector<const AllocRecord*> records = allocationsNamed(result, "conv1");
        EXPECT_EQ(records.size(), bounds.slices.size());
        for (std::size_t i = 0; i < bounds.slices.size(); ++i) {
            if (i < records.size()) {
                EXPECT_EQ(records[i]->shape, bounds.slices[i].shape);
                EXPECT_EQ(records[i]->offset, bounds.slices[i].offset);
                EXPECT_EQ(records[i]->elements,
                          bounds.slices[i].shape[0] * bounds.slices[i].shape[1]);
            }
        }
    }
}

void testInvalidSchedulesAndBounds() {
    ConvFixture fixture = makeConvFixture(false);
    Graph& graph = fixture.graph;

    EXPECT_TRUE(throwsScheduleError([&] { graph.computeAt("conv1", "input", 0); }));
    EXPECT_TRUE(throwsScheduleError([&] { graph.computeAt("conv1", "conv2", 99); }));
    EXPECT_TRUE(throwsScheduleError([&] { graph.computeAt("conv2", "conv1", 0); }));

    Graph bad_graph;
    TensorData small_input;
    small_input.id = "input";
    small_input.shape = {2};
    small_input.data = {1.0, 2.0};
    bad_graph.addInput(small_input);

    Stage bad_stage;
    bad_stage.id = "bad";
    bad_stage.dimensionNames = {"y"};
    bad_stage.extent = {2};
    Access out_of_bounds;
    out_of_bounds.producer = "input";
    out_of_bounds.coordinate = {AffineExpr("y") + AffineExpr(10)};
    bad_stage.reads.push_back(out_of_bounds);
    bad_stage.kernel = [](const std::vector<std::int64_t>&, KernelContext& context) {
        return context.access(0);
    };
    bad_graph.addStage(std::move(bad_stage));
    bad_graph.setOutput("bad");

    EXPECT_TRUE(throwsScheduleError([&] { runCompiled(bad_graph); }));
}

} // namespace

int main() {
    testIntervalProjection();
    testSchedulePrimitivesAndValidation();
    testFusedAndTailExecution();
    testNonDivisibleSplitExecution();
    testTwoLevelTilingBoundsAndCorrectness();
    testComputeInlineFusion();
    testMultiLevelComputeAtChain();
    testComputeAtAllLevels();
    testInvalidSchedulesAndBounds();

    if (g_failures == 0) {
        std::cout << "All tensor_sched tests passed\n";
        return 0;
    }
    std::cerr << g_failures << " test assertion(s) failed\n";
    return 1;
}
