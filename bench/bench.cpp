#include "gpi/graph_property_index.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace gpi;

namespace {

double secondsNow() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

fs::path benchmarkDirectory() {
    const char* temporary = std::getenv("TMPDIR");
    fs::path root;
    if (temporary != nullptr && *temporary != '\0') {
        root = fs::path(temporary);
    } else {
        root = fs::current_path() / "gpi-bench-runtime";
    }
    return root / ("gpi-bench-" + std::to_string(::getpid()));
}

Config benchmarkConfig(const fs::path& directory) {
    Config config;
    config.directory = directory.string();
    config.fsync_on_commit = false;
    config.fsync_on_checkpoint = false;
    config.checkpoint_bytes_threshold = kDefaultCheckpointBytes;
    return config;
}

void report(const std::string& name, std::uint64_t operations, double elapsed) {
    const double throughput = static_cast<double>(operations) / elapsed;
    std::cout << name << ": operations=" << operations
              << " elapsed_s=" << elapsed << " throughput_ops_s=" << throughput
              << " ns_per_op=" << elapsed * 1'000'000'000.0 / static_cast<double>(operations)
              << '\n';
}

void benchmarkExistingPropertyUpdates(std::uint64_t operations) {
    const fs::path directory = benchmarkDirectory() / "existing";
    std::error_code error;
    fs::remove_all(directory, error);
    fs::create_directories(directory, error);

    auto db = Index::open(benchmarkConfig(directory));
    constexpr std::uint64_t existing_vertices = 10'000;
    for (std::uint64_t vertex = 0; vertex < existing_vertices; ++vertex) {
        Value value("initial-" + std::to_string(vertex));
        db->put(static_cast<VertexId>(vertex), "property", std::move(value));
    }

    const double start = secondsNow();
    for (std::uint64_t i = 0; i < operations; ++i) {
        Value value("value-" + std::to_string(i));
        const VertexId vertex = static_cast<VertexId>(i % existing_vertices);
        db->put(vertex, "property", std::move(value));
    }
    const double finish = secondsNow();

    const Stats stats = db->stats();
    const std::uint64_t last_index = operations == 0 ? 0 : operations - 1;
    const VertexId last_vertex = static_cast<VertexId>(last_index % existing_vertices);
    const std::string final_value = "value-" + std::to_string(last_index);
    const std::vector<VertexId> probe = db->find("property", Value(final_value));
    std::cout << "  existing verify: properties=" << stats.properties
              << " final_vertex=" << last_vertex << " final_postings=" << probe.size()
              << '\n';
    report("put_existing_vertex_index_update", operations, finish - start);
    db->close();
    fs::remove_all(directory, error);
}

void benchmarkHotKeyUpdates(std::uint64_t operations) {
    const fs::path directory = benchmarkDirectory() / "hot";
    std::error_code error;
    fs::remove_all(directory, error);
    fs::create_directories(directory, error);

    auto db = Index::open(benchmarkConfig(directory));
    constexpr std::uint64_t warmup = 20'000;
    for (std::uint64_t i = 0; i < warmup; ++i) {
        Value value("hot-value-" + std::to_string(i % 256));
        db->put(1, "hot", std::move(value));
    }

    const double start = secondsNow();
    for (std::uint64_t i = 0; i < operations; ++i) {
        Value value("hot-value-" + std::to_string(i % 256));
        db->put(1, "hot", std::move(value));
    }
    const double finish = secondsNow();

    const std::string final_value = "hot-value-" + std::to_string(operations % 256);
    const std::vector<VertexId> probe = db->find("hot", Value(final_value));
    std::cout << "  hot verify: final=" << final_value
              << " postings=" << probe.size() << '\n';
    report("put_hot_index_maintenance", operations, finish - start);
    db->close();
    fs::remove_all(directory, error);
}

void benchmarkMixedWorkload(std::uint64_t operations) {
    const fs::path directory = benchmarkDirectory() / "mixed";
    std::error_code error;
    fs::remove_all(directory, error);
    fs::create_directories(directory, error);

    auto db = Index::open(benchmarkConfig(directory));
    const std::vector<std::string> keys = {"k0", "k1", "k2", "k3", "k4", "k5", "k6", "k7"};

    const double start = secondsNow();
    for (std::uint64_t i = 0; i < operations; ++i) {
        const int action = static_cast<int>(i % 100);
        const VertexId vertex = static_cast<VertexId>((i * 37U) % 1024U);
        const std::string& key = keys[(i * 17U) % keys.size()];
        if (action < 70) {
            Value value("mixed-" + std::to_string(i));
            db->put(vertex, key, std::move(value));
        } else if (action < 85) {
            db->eraseProperty(vertex, key);
        } else {
            db->eraseVertex(vertex);
        }
    }
    const double finish = secondsNow();

    const Stats stats = db->stats();
    std::cout << "  mixed verify: vertices=" << stats.vertices
              << " properties=" << stats.properties
              << " index_keys=" << stats.index_keys << '\n';
    report("mixed_put_erase", operations, finish - start);
    db->close();
    fs::remove_all(directory, error);
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t operations = 1'000'000;
    if (argc > 1) operations = static_cast<std::uint64_t>(std::strtoull(argv[1], nullptr, 10));
    const std::string mode = argc > 2 ? argv[2] : "all";

    std::cout << "GPI single-thread benchmark, operations=" << operations
              << ", durability=write(2)+page-cache (fsync_on_commit=false)\n";
    if (mode == "all" || mode == "existing") benchmarkExistingPropertyUpdates(operations);
    if (mode == "all" || mode == "hot") benchmarkHotKeyUpdates(operations);
    if (mode == "all" || mode == "mixed") benchmarkMixedWorkload(operations);
    if (mode != "all" && mode != "existing" && mode != "hot" && mode != "mixed") {
        std::cerr << "Unknown mode: " << mode << " (expected all|existing|hot|mixed)\n";
        return 2;
    }
    return 0;
}
