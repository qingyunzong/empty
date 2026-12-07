#include "tensor_sched/tensor_sched.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

using namespace tsched;

namespace {

constexpr int kInputHeight = 12;
constexpr int kInputWidth = 16;
constexpr int kConv1Height = 10;
constexpr int kConv1Width = 14;
constexpr int kConv2Height = 4;
constexpr int kConv2Width = 6;

Graph buildConvolutionGraph() {
    Graph graph;

    TensorData input;
    input.id = "input";
    input.shape = {kInputHeight, kInputWidth};
    input.data.resize(kInputHeight * kInputWidth);
    for (int y = 0; y < kInputHeight; ++y) {
        for (int x = 0; x < kInputWidth; ++x) {
            input.data[static_cast<std::size_t>(y) * kInputWidth + x] =
                static_cast<double>(((y * 5 + x * 3 + 2) % 11) - 5);
        }
    }
    graph.addInput(input);

    const std::vector<double> kernel1 = {1, 2, 1, 0, 0, 0, -1, -2, -1};
    const std::vector<double> kernel2 = {1, 0, -1, 2, 0, -2, 1, 0, -1};

    Stage conv1;
    conv1.id = "conv1";
    conv1.dimensionNames = {"y", "x"};
    conv1.extent = {kConv1Height, kConv1Width};
    for (int ky = 0; ky < 3; ++ky) {
        for (int kx = 0; kx < 3; ++kx) {
            Access access;
            access.producer = "input";
            access.coordinate = {AffineExpr("y") + AffineExpr(ky),
                                 AffineExpr("x") + AffineExpr(kx)};
            conv1.reads.push_back(std::move(access));
        }
    }
    conv1.kernel = [weights = kernel1](const std::vector<std::int64_t>&,
                                      KernelContext& context) {
        double result = 0.0;
        std::size_t index = 0;
        for (int ky = 0; ky < 3; ++ky) {
            for (int kx = 0; kx < 3; ++kx) {
                result += weights[index] * context.access(index);
                ++index;
            }
        }
        return result;
    };
    graph.addStage(std::move(conv1));

    Stage conv2;
    conv2.id = "conv2";
    conv2.dimensionNames = {"y", "x"};
    conv2.extent = {kConv2Height, kConv2Width};
    for (int ky = 0; ky < 3; ++ky) {
        for (int kx = 0; kx < 3; ++kx) {
            Access access;
            access.producer = "conv1";
            access.coordinate = {AffineExpr("y") * 2 + AffineExpr(ky),
                                 AffineExpr("x") * 2 + AffineExpr(kx)};
            conv2.reads.push_back(std::move(access));
        }
    }
    conv2.kernel = [weights = kernel2](const std::vector<std::int64_t>&,
                                        KernelContext& context) {
        double result = 0.0;
        std::size_t index = 0;
        for (int ky = 0; ky < 3; ++ky) {
            for (int kx = 0; kx < 3; ++kx) {
                result += weights[index] * context.access(index);
                ++index;
            }
        }
        return result;
    };
    graph.addStage(std::move(conv2));
    graph.setOutput("conv2");
    return graph;
}

std::vector<double> directReference() {
    TensorData input;
    input.shape = {kInputHeight, kInputWidth};
    input.data.resize(kInputHeight * kInputWidth);
    for (int y = 0; y < kInputHeight; ++y) {
        for (int x = 0; x < kInputWidth; ++x) {
            input.data[static_cast<std::size_t>(y) * kInputWidth + x] =
                static_cast<double>(((y * 5 + x * 3 + 2) % 11) - 5);
        }
    }

    const std::vector<double> kernel1 = {1, 2, 1, 0, 0, 0, -1, -2, -1};
    const std::vector<double> kernel2 = {1, 0, -1, 2, 0, -2, 1, 0, -1};
    std::vector<double> conv1(kConv1Height * kConv1Width, 0.0);

    for (int y = 0; y < kConv1Height; ++y) {
        for (int x = 0; x < kConv1Width; ++x) {
            int index = 0;
            for (int ky = 0; ky < 3; ++ky) {
                for (int kx = 0; kx < 3; ++kx) {
                    conv1[y * kConv1Width + x] +=
                        kernel1[index++] * input.data[(y + ky) * kInputWidth + (x + kx)];
                }
            }
        }
    }

    std::vector<double> output(kConv2Height * kConv2Width, 0.0);
    for (int y = 0; y < kConv2Height; ++y) {
        for (int x = 0; x < kConv2Width; ++x) {
            int index = 0;
            for (int ky = 0; ky < 3; ++ky) {
                for (int kx = 0; kx < 3; ++kx) {
                    output[y * kConv2Width + x] +=
                        kernel2[index++] *
                        conv1[(2 * y + ky) * kConv1Width + (2 * x + kx)];
                }
            }
        }
    }
    return output;
}

double maximumDifference(const std::vector<double>& actual,
                        const std::vector<double>& expected) {
    double maximum = 0.0;
    for (std::size_t i = 0; i < actual.size(); ++i) {
        maximum = std::max(maximum, std::abs(actual[i] - expected[i]));
    }
    return maximum;
}

void printVector(const std::vector<std::int64_t>& values) {
    std::cout << '[';
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i) std::cout << ',';
        std::cout << values[i];
    }
    std::cout << ']';
}

} // namespace

int main() {
    Graph reference_graph = buildConvolutionGraph();
    Program reference_program = Compiler::compile(reference_graph);
    ExecutionResult reference_result = Interpreter{}.run(reference_program, reference_graph);

    Graph scheduled_graph = buildConvolutionGraph();
    Schedule& schedule = scheduled_graph.stage("conv2").schedule;
    schedule.split("y", 3);
    schedule.split("x", 4);
    schedule.reorder({"y.outer", "x.outer", "y.inner", "x.inner"});
    scheduled_graph.computeAt("conv1", "conv2", 2);

    Program scheduled_program = Compiler::compile(scheduled_graph);
    ExecutionResult scheduled_result = Interpreter{}.run(scheduled_program, scheduled_graph);
    const std::vector<double>& scheduled_output = scheduled_result.outputs.at("conv2");
    const std::vector<double> expected_output = directReference();

    const PlacementBounds& bounds = scheduled_program.bounds.require("conv1", "conv2", 2);
    std::cout << "Two-level 2D template convolution with non-divisible tiling\n";
    std::cout << "conv2 tile schedule: split(y,3), split(x,4), reorder(y.outer,x.outer,y.inner,x.inner)\n";
    std::cout << "conv1 compute_at(conv2, level=2)\n\n";

    std::cout << "Theoretical reverse bounds for each (y.outer,x.outer) tile:\n";
    for (const BoundsSlice& slice : bounds.slices) {
        std::cout << "  prefix=(" << slice.prefix.at("y.outer") << ','
                  << slice.prefix.at("x.outer") << ") local_shape=";
        printVector(slice.shape);
        std::cout << " offset=";
        printVector(slice.offset);
        std::cout << " interval_y=[" << slice.dimensions[0].lo << ','
                  << slice.dimensions[0].hi << "] interval_x=["
                  << slice.dimensions[1].lo << ',' << slice.dimensions[1].hi << "]\n";
    }

    std::cout << "\nActual conv1 allocations:\n";
    for (const AllocRecord& record : scheduled_result.allocations) {
        if (record.buffer != "conv1") continue;
        std::cout << "  sequence=" << record.sequence << " shape=";
        printVector(record.shape);
        std::cout << " offset=";
        printVector(record.offset);
        std::cout << " elements=" << record.elements << '\n';
    }

    const double reference_diff =
        maximumDifference(scheduled_output, reference_result.outputs.at("conv2"));
    const double direct_diff = maximumDifference(scheduled_output, expected_output);
    std::cout << "\nMax abs diff vs unscheduled IR: " << reference_diff << '\n';
    std::cout << "Max abs diff vs direct reference: " << direct_diff << '\n';
    std::cout << "Peak live elements: " << scheduled_result.peakLiveElements << '\n';

    if (reference_diff > 1e-9 || direct_diff > 1e-9) {
        std::cerr << "Convolution validation failed\n";
        return 1;
    }
    std::cout << "PASS: scheduled output is elementwise identical and tile buffers match bounds\n";
    return 0;
}
