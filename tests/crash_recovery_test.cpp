#include "gpi/graph_property_index.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace gpi;

namespace {

int g_failures = 0;

#define CRASH_CHECK(condition)                                                           \
    do {                                                                                 \
        if (!(condition)) {                                                              \
            std::cerr << "CRASH CHECK failed: " << __FILE__ << ':' << __LINE__ << ' '    \
                      << #condition << '\n';                                             \
            ++g_failures;                                                                \
        }                                                                                \
    } while (false)

struct TemporaryDirectory {
    fs::path path;

    explicit TemporaryDirectory(const std::string& name)
        : path(fs::current_path() / "gpi-test-runtime" /
               (name + '-' + std::to_string(::getpid()))) {
        std::error_code error;
        fs::remove_all(path, error);
        fs::create_directories(path, error);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }

    std::string string() const { return path.string(); }
};

Config workerConfig(const std::string& directory) {
    Config config;
    config.directory = directory;
    config.fsync_on_commit = false;
    config.fsync_on_checkpoint = false;
    config.checkpoint_bytes_threshold = 8U * 1024U;
    return config;
}

int runWorker(const std::string& directory, std::uint64_t seed, int max_operations) {
    try {
        std::unique_ptr<Index> db = Index::open(workerConfig(directory));
        std::mt19937_64 rng(seed);
        const std::vector<std::string> keys = {"name", "team", "score", "tag", "mode"};

        for (int operation = 0; operation < max_operations; ++operation) {
            const VertexId vertex = rng() % 64;
            const std::string key = keys[rng() % keys.size()];
            const int action = static_cast<int>(rng() % 100);

            if (action < 68) {
                Value value;
                switch (rng() % 4) {
                    case 0:
                        value = Value("crash-value-" + std::to_string(rng() % 128));
                        break;
                    case 1:
                        value = Value(static_cast<std::int64_t>(rng() % 100000));
                        break;
                    case 2:
                        value = Value(rng() % 2 == 0);
                        break;
                    default:
                        value = Value(static_cast<double>(rng() % 100000) / 7.0);
                        break;
                }
                db->put(vertex, key, std::move(value));
            } else if (action < 88) {
                db->eraseProperty(vertex, key);
            } else {
                db->eraseVertex(vertex);
            }

            if ((operation % 2000) == 0) db->checkpoint();
        }

        db->close();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "worker failed: " << error.what() << '\n';
        return 2;
    }
}

bool verifyRecoveredDirectory(const std::string& directory, int cycle) {
    Config config;
    config.directory = directory;
    config.fsync_on_commit = false;
    config.fsync_on_checkpoint = false;
    config.checkpoint_bytes_threshold = 0;

    try {
        std::unique_ptr<Index> db = Index::open(config);

        const std::vector<VertexId> vertices = db->vertices();
        std::size_t property_count = 0;
        std::size_t posting_count = 0;

        for (VertexId vertex : vertices) {
            const PropertyMap properties = db->properties(vertex);
            for (const auto& [key, value] : properties) {
                Value stored;
                CRASH_CHECK(db->get(vertex, key, stored));
                CRASH_CHECK(stored == value);

                std::vector<VertexId> hits = db->find(key, value);
                CRASH_CHECK(std::binary_search(hits.begin(), hits.end(), vertex));
                ++property_count;
            }
        }

        const std::vector<IndexEntry> entries = db->indexEntries();
        CRASH_CHECK(entries.size() == db->stats().index_keys);
        for (const IndexEntry& entry : entries) {
            const std::vector<VertexId> hits = db->find(entry.key, entry.value);
            CRASH_CHECK(hits == entry.vertices);
            for (VertexId vertex : entry.vertices) {
                Value stored;
                CRASH_CHECK(db->get(vertex, entry.key, stored));
                CRASH_CHECK(stored == entry.value);
                ++posting_count;
            }
        }

        const Stats stats = db->stats();
        CRASH_CHECK(stats.properties == property_count);
        CRASH_CHECK(stats.index_postings == posting_count);
        CRASH_CHECK(stats.index_postings == stats.properties);

        // Appending after recovery exercises torn-tail truncation and sequence
        // continuation across snapshots and WAL resets.
        CRASH_CHECK(db->put(900000ULL + static_cast<VertexId>(cycle),
                            "recovery-marker",
                            Value("recovered-cycle-" + std::to_string(cycle))));
        db->close();
        return g_failures == 0;
    } catch (const std::exception& error) {
        std::cerr << "recovery verification failed in cycle " << cycle << ": "
                  << error.what() << '\n';
        return false;
    }
}

}  // namespace

int main() {
    TemporaryDirectory directory("crash-recovery");
    std::mt19937_64 timing_rng(0xc0ffee);

    constexpr int crash_cycles = 8;
    for (int cycle = 0; cycle < crash_cycles; ++cycle) {
        const pid_t child = ::fork();
        if (child == 0) {
            const int result = runWorker(directory.string(), 1000ULL + cycle * 1009ULL,
                                         300000);
            ::_exit(result);
        }
        if (child < 0) {
            std::cerr << "fork failed: " << std::strerror(errno) << '\n';
            return 1;
        }

        const auto delay = std::chrono::milliseconds(15 + static_cast<int>(timing_rng() % 145));
        std::this_thread::sleep_for(delay);

        if (::kill(child, SIGKILL) != 0 && errno != ESRCH) {
            std::cerr << "SIGKILL failed: " << std::strerror(errno) << '\n';
            return 1;
        }

        int status = 0;
        const pid_t waited = ::waitpid(child, &status, 0);
        if (waited != child) {
            std::cerr << "waitpid failed\n";
            return 1;
        }

        const bool killed_by_signal = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
        const bool exited_cleanly = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (!killed_by_signal && !exited_cleanly) {
            std::cerr << "worker ended unexpectedly status=" << status << '\n';
            return 1;
        }

        if (!verifyRecoveredDirectory(directory.string(), cycle)) {
            std::cerr << "Crash cycle " << cycle << " consistency verification failed.\n";
            return 1;
        }
        std::cout << "Crash cycle " << cycle << " recovered ("
                  << (killed_by_signal ? "SIGKILL" : "graceful completion") << ").\n";
    }

    // A final bounded worker is allowed to finish and close normally.
    const pid_t child = ::fork();
    if (child == 0) {
        ::_exit(runWorker(directory.string(), 777, 50000));
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::cerr << "final worker failed status=" << status << '\n';
        return 1;
    }
    if (!verifyRecoveredDirectory(directory.string(), crash_cycles)) return 1;

    if (g_failures != 0) {
        std::cerr << g_failures << " crash consistency checks failed.\n";
        return 1;
    }
    std::cout << "All crash-recovery tests passed.\n";
    return 0;
}
