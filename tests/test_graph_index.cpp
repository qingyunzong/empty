#include "gpi/graph_property_index.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace gpi;

namespace {

int g_failures = 0;

#define GPI_CHECK(...)                                                                       \
    do {                                                                                     \
        if (!(__VA_ARGS__)) {                                                                \
            std::cerr << "CHECK failed: " << __FILE__ << ':' << __LINE__ << " " #__VA_ARGS__ \
                      << '\n';                                                               \
            ++g_failures;                                                                    \
        }                                                                                    \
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

Config testConfig(const std::string& directory, std::uint64_t checkpoint_bytes = 0) {
    Config config;
    config.directory = directory;
    config.fsync_on_commit = false;
    config.fsync_on_checkpoint = false;
    config.checkpoint_bytes_threshold = checkpoint_bytes;
    return config;
}

void verifyConsistency(const Index& index) {
    const std::vector<VertexId> vertices = index.vertices();
    GPI_CHECK(vertices.size() == index.stats().vertices);

    std::size_t property_count = 0;
    for (VertexId vertex : vertices) {
        const PropertyMap properties = index.properties(vertex);
        GPI_CHECK(index.hasVertex(vertex));
        for (const auto& [key, value] : properties) {
            Value stored;
            GPI_CHECK(index.get(vertex, key, stored));
            GPI_CHECK(stored == value);

            std::vector<VertexId> hits = index.find(key, value);
            GPI_CHECK(std::binary_search(hits.begin(), hits.end(), vertex));
            ++property_count;
        }
    }

    const std::vector<IndexEntry> entries = index.indexEntries();
    std::size_t posting_count = 0;
    for (const IndexEntry& entry : entries) {
        const std::vector<VertexId> hits = index.find(entry.key, entry.value);
        GPI_CHECK(hits == entry.vertices);
        for (VertexId vertex : entry.vertices) {
            Value stored;
            GPI_CHECK(index.get(vertex, entry.key, stored));
            GPI_CHECK(stored == entry.value);
            ++posting_count;
        }
    }

    const Stats stats = index.stats();
    GPI_CHECK(stats.properties == property_count);
    GPI_CHECK(stats.index_keys == entries.size());
    GPI_CHECK(stats.index_postings == posting_count);
    GPI_CHECK(stats.index_postings == stats.properties);
}

void testBasicCrudAndRestart() {
    TemporaryDirectory directory("basic");
    const Config config = testConfig(directory.string(), 0);

    {
        std::unique_ptr<Index> db = Index::open(config);
        GPI_CHECK(db->put(1, "name", Value("alice")));
        GPI_CHECK(db->put(2, "name", Value("alice")));
        GPI_CHECK(db->put(1, "age", Value(static_cast<std::int64_t>(30))));
        GPI_CHECK(db->put(1, "active", Value(true)));

        Value age;
        GPI_CHECK(db->get(1, "age", age));
        GPI_CHECK(age.asInt64() == 30);
        Value active;
        GPI_CHECK(db->get(1, "active", active));
        GPI_CHECK(active.asBool());

        GPI_CHECK(db->find("name", Value("alice")) == std::vector<VertexId>{1, 2});
        GPI_CHECK(db->find("name", Value("bob")).empty());
        GPI_CHECK(db->find("age", Value(static_cast<std::int64_t>(30))) ==
                  std::vector<VertexId>{1});

        GPI_CHECK(db->eraseProperty(1, "age"));
        GPI_CHECK(!db->get(1, "age", age));
        GPI_CHECK(db->find("age", Value(static_cast<std::int64_t>(30))).empty());
        GPI_CHECK(!db->eraseProperty(1, "age"));
        GPI_CHECK(!db->eraseProperty(999999, "missing"));

        GPI_CHECK(db->eraseVertex(2));
        GPI_CHECK(!db->hasVertex(2));
        GPI_CHECK(db->find("name", Value("alice")) == std::vector<VertexId>{1});
        GPI_CHECK(!db->eraseVertex(2));
        GPI_CHECK(!db->eraseVertex(999999));

        GPI_CHECK(db->put(1, "name", "bob"));
        GPI_CHECK(db->find("name", "alice").empty());
        GPI_CHECK(db->find("name", "bob") == std::vector<VertexId>{1});

        verifyConsistency(*db);
        db->checkpoint();
        verifyConsistency(*db);
        db->close();
    }

    {
        std::unique_ptr<Index> db = Index::open(config);
        verifyConsistency(*db);
        Value name;
        GPI_CHECK(db->get(1, "name", name));
        GPI_CHECK(name.asString() == "bob");
        GPI_CHECK(db->find("name", "bob") == std::vector<VertexId>{1});
        GPI_CHECK(!db->hasVertex(2));

        GPI_CHECK(db->put(3, "name", "carol"));
        db->checkpoint();
    }

    {
        std::unique_ptr<Index> db = Index::open(config);
        verifyConsistency(*db);
        GPI_CHECK(db->find("name", "bob") == std::vector<VertexId>{1});
        GPI_CHECK(db->find("name", "carol") == std::vector<VertexId>{3});
    }
}

void testWriteBatchAtomicity() {
    TemporaryDirectory directory("batch");
    const Config config = testConfig(directory.string(), 0);

    {
        std::unique_ptr<Index> db = Index::open(config);
        WriteBatch batch;
        batch.put(1, "name", "alice");
        batch.put(1, "team", "core");
        batch.put(2, "name", "alice");
        GPI_CHECK(db->commit(batch) == 3);

        batch.clear();
        batch.put(1, "name", "bob");
        batch.eraseProperty(1, "team");
        batch.eraseVertex(2);
        GPI_CHECK(db->commit(batch) == 3);

        Value name;
        GPI_CHECK(db->get(1, "name", name));
        GPI_CHECK(name.asString() == "bob");
        GPI_CHECK(!db->get(1, "team", name));
        GPI_CHECK(!db->hasVertex(2));
        GPI_CHECK(db->find("name", "bob") == std::vector<VertexId>{1});

        WriteBatch ordering;
        ordering.eraseVertex(99);
        ordering.put(99, "name", "new");
        GPI_CHECK(db->commit(ordering) == 2);
        GPI_CHECK(db->hasVertex(99));
        GPI_CHECK(db->find("name", "new") == std::vector<VertexId>{99});

        WriteBatch eraseAfterPut;
        eraseAfterPut.put(100, "name", "temporary");
        eraseAfterPut.eraseVertex(100);
        GPI_CHECK(db->commit(eraseAfterPut) == 2);
        GPI_CHECK(!db->hasVertex(100));
        GPI_CHECK(db->find("name", "temporary").empty());

        verifyConsistency(*db);
    }

    std::unique_ptr<Index> reopened = Index::open(config);
    verifyConsistency(*reopened);
    GPI_CHECK(reopened->find("name", "bob") == std::vector<VertexId>{1});
    GPI_CHECK(reopened->find("name", "new") == std::vector<VertexId>{99});
}

Value makeRandomValue(std::mt19937_64& rng) {
    switch (rng() % 4) {
        case 0:
            return Value(std::string("str-") + std::to_string(rng() % 32));
        case 1:
            return Value(static_cast<std::int64_t>(static_cast<std::int64_t>(rng() % 1000) - 500));
        case 2:
            return Value(rng() % 2 == 0);
        default:
            return Value(static_cast<double>(rng() % 10000) / 10.0);
    }
}

void verifyAgainstModel(const Index& db,
                        const std::map<std::pair<VertexId, std::string>, Value>& model) {
    verifyConsistency(db);

    std::map<VertexId, PropertyMap> expected;
    for (const auto& [key_pair, value] : model) {
        expected[key_pair.first].emplace(key_pair.second, value);
    }

    const std::vector<VertexId> actual_vertices = db.vertices();
    GPI_CHECK(actual_vertices.size() == expected.size());

    for (const auto& [vertex, expected_properties] : expected) {
        const PropertyMap actual = db.properties(vertex);
        GPI_CHECK(actual.size() == expected_properties.size());
        for (const auto& [key, expected_value] : expected_properties) {
            const auto actual_it = actual.find(key);
            GPI_CHECK(actual_it != actual.end());
            if (actual_it != actual.end()) {
                GPI_CHECK(actual_it->second == expected_value);
                const std::vector<VertexId> hits = db.find(key, expected_value);
                GPI_CHECK(std::binary_search(hits.begin(), hits.end(), vertex));
            }
        }
    }
}

void testRandomModelWithFrequentCheckpoints() {
    TemporaryDirectory directory("random-model");
    Config config = testConfig(directory.string(), 16U * 1024U);
    const std::vector<std::string> keys = {"name", "team", "score", "tag"};

    std::map<std::pair<VertexId, std::string>, Value> model;

    for (int phase = 0; phase < 2; ++phase) {
        std::mt19937_64 rng(0x123456789abcdef0ULL + static_cast<std::uint64_t>(phase) * 97);
        std::unique_ptr<Index> db = Index::open(config);

        const int operations = phase == 0 ? 30000 : 12000;
        for (int operation = 0; operation < operations; ++operation) {
            const VertexId vertex = rng() % 24;
            const std::string key = keys[rng() % keys.size()];
            const int action = static_cast<int>(rng() % 100);

            if (action < 62) {
                Value value = makeRandomValue(rng);
                db->put(vertex, key, value);
                model[{vertex, key}] = value;
            } else if (action < 84) {
                db->eraseProperty(vertex, key);
                model.erase({vertex, key});
            } else {
                db->eraseVertex(vertex);
                for (const std::string& model_key : keys) {
                    model.erase({vertex, model_key});
                }
            }
        }

        verifyAgainstModel(*db, model);
        db->close();

        std::unique_ptr<Index> reopened = Index::open(config);
        verifyAgainstModel(*reopened, model);
        if (phase == 0) {
            reopened->close();
        }
    }
}

void testConcurrentDisjointUpdates() {
    TemporaryDirectory directory("concurrent-disjoint");
    const Config config = testConfig(directory.string(), 0);
    std::unique_ptr<Index> db = Index::open(config);

    constexpr int thread_count = 8;
    constexpr int operations_per_thread = 5000;
    std::vector<std::thread> threads;
    threads.reserve(thread_count);

    for (int thread = 0; thread < thread_count; ++thread) {
        threads.emplace_back([&, thread]() {
            for (int i = 0; i < operations_per_thread; ++i) {
                const VertexId vertex =
                    static_cast<VertexId>(thread) * operations_per_thread + i;
                const std::string value =
                    "value-" + std::to_string(thread) + '-' + std::to_string(i);
                db->put(vertex, "property", Value(value));
            }
        });
    }
    for (std::thread& thread : threads) thread.join();

    verifyConsistency(*db);
    GPI_CHECK(db->stats().committed_mutations ==
              static_cast<std::uint64_t>(thread_count * operations_per_thread));
    db->close();

    std::unique_ptr<Index> reopened = Index::open(config);
    verifyConsistency(*reopened);
    for (int thread = 0; thread < thread_count; ++thread) {
        for (int i = 0; i < operations_per_thread; i += 37) {
            const VertexId vertex =
                static_cast<VertexId>(thread) * operations_per_thread + i;
            const std::string value =
                "value-" + std::to_string(thread) + '-' + std::to_string(i);
            Value stored;
            GPI_CHECK(reopened->get(vertex, "property", stored));
            GPI_CHECK(stored.asString() == value);
            GPI_CHECK(reopened->find("property", value) == std::vector<VertexId>{vertex});
        }
    }
}

void testConcurrentMixedWritersAndReaders() {
    TemporaryDirectory directory("concurrent-mixed");
    Config config = testConfig(directory.string(), 64U * 1024U);
    std::unique_ptr<Index> db = Index::open(config);

    constexpr int writer_count = 8;
    constexpr int writer_operations = 12000;
    constexpr int reader_count = 4;
    constexpr int reader_operations = 20000;
    const std::vector<std::string> keys = {"k0", "k1", "k2", "k3"};

    std::vector<std::thread> writers;
    std::vector<std::thread> readers;
    writers.reserve(writer_count);
    readers.reserve(reader_count);

    for (int reader = 0; reader < reader_count; ++reader) {
        readers.emplace_back([&, reader]() {
            std::mt19937_64 rng(0x7000 + reader);
            for (int i = 0; i < reader_operations; ++i) {
                const std::string key = keys[rng() % keys.size()];
                if (rng() % 2 == 0) {
                    const Value value = makeRandomValue(rng);
                    (void)db->find(key, value);
                } else {
                    Value output;
                    (void)db->get(rng() % 32, key, output);
                }
                if (i % 5000 == 0) (void)db->indexEntries();
            }
        });
    }

    for (int writer = 0; writer < writer_count; ++writer) {
        writers.emplace_back([&, writer]() {
            std::mt19937_64 rng(0x9000 + writer);
            for (int i = 0; i < writer_operations; ++i) {
                const VertexId vertex = rng() % 32;
                const std::string key = keys[rng() % keys.size()];
                const int action = static_cast<int>(rng() % 10);
                if (action < 6) {
                    const std::string value =
                        "w" + std::to_string(writer) + "-" + std::to_string(i) + "-" +
                        std::to_string(rng() % 8);
                    db->put(vertex, key, Value(value));
                } else if (action < 8) {
                    db->eraseProperty(vertex, key);
                } else {
                    db->eraseVertex(vertex);
                }
            }
        });
    }

    for (std::thread& thread : writers) thread.join();
    for (std::thread& thread : readers) thread.join();

    verifyConsistency(*db);
    db->close();

    std::unique_ptr<Index> reopened = Index::open(config);
    verifyConsistency(*reopened);
}

void testSingleProcessLock() {
    TemporaryDirectory directory("lock");
    const Config config = testConfig(directory.string(), 0);
    std::unique_ptr<Index> first = Index::open(config);

    bool lock_rejected = false;
    try {
        std::unique_ptr<Index> second = Index::open(config);
        (void)second;
    } catch (const GpiError&) {
        lock_rejected = true;
    }
    GPI_CHECK(lock_rejected);

    first->close();
    std::unique_ptr<Index> reopened = Index::open(config);
    GPI_CHECK(reopened != nullptr);
}

void writeFileBytes(const std::string& path, const void* data, std::size_t size) {
    int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
    GPI_CHECK(fd >= 0);
    if (fd < 0) return;

    const auto* pointer = static_cast<const unsigned char*>(data);
    while (size > 0) {
        ssize_t written = ::write(fd, pointer, size);
        if (written < 0) {
            GPI_CHECK(false);
            break;
        }
        pointer += static_cast<std::size_t>(written);
        size -= static_cast<std::size_t>(written);
    }
    GPI_CHECK(::close(fd) == 0);
}

void corruptLastByte(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    GPI_CHECK(fd >= 0);
    if (fd < 0) return;

    if (::lseek(fd, -1, SEEK_END) == -1) {
        GPI_CHECK(false);
        ::close(fd);
        return;
    }
    char byte = 0;
    GPI_CHECK(::read(fd, &byte, 1) == 1);
    byte = static_cast<char>(static_cast<unsigned char>(byte) ^ 0xffU);
    GPI_CHECK(::lseek(fd, -1, SEEK_CUR) != -1);
    GPI_CHECK(::write(fd, &byte, 1) == 1);
    GPI_CHECK(::close(fd) == 0);
}

void testCorruptAndTornWalTail() {
    {
        TemporaryDirectory directory("torn-wal");
        const Config config = testConfig(directory.string(), 0);
        {
            std::unique_ptr<Index> db = Index::open(config);
            GPI_CHECK(db->put(1, "key", Value("good")));
            db->close();
        }

        const unsigned char garbage[24] = {
            'X', 'G', 'P', 'I', 0x01, 0x00, 0x01, 0x00, 0xff, 0xff,
            0xff, 0xff, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
            0x09, 0x0a, 0x0b, 0x0c};
        writeFileBytes(directory.string() + "/gpi.wal", garbage, sizeof(garbage));

        {
            std::unique_ptr<Index> db = Index::open(config);
            Value value;
            GPI_CHECK(db->get(1, "key", value));
            GPI_CHECK(value.asString() == "good");
            GPI_CHECK(db->find("key", "good") == std::vector<VertexId>{1});
            GPI_CHECK(db->put(2, "key", Value("after-torn")));
            verifyConsistency(*db);
        }
        {
            std::unique_ptr<Index> db = Index::open(config);
            verifyConsistency(*db);
            GPI_CHECK(db->find("key", "good") == std::vector<VertexId>{1});
            GPI_CHECK(db->find("key", "after-torn") == std::vector<VertexId>{2});
        }
    }

    {
        TemporaryDirectory directory("corrupt-wal");
        const Config config = testConfig(directory.string(), 0);
        {
            std::unique_ptr<Index> db = Index::open(config);
            GPI_CHECK(db->put(1, "key", Value("first")));
            GPI_CHECK(db->put(2, "key", Value("second")));
            db->close();
        }

        corruptLastByte(directory.string() + "/gpi.wal");
        {
            std::unique_ptr<Index> db = Index::open(config);
            Value value;
            GPI_CHECK(db->get(1, "key", value));
            GPI_CHECK(value.asString() == "first");
            GPI_CHECK(!db->get(2, "key", value));
            GPI_CHECK(db->find("key", "first") == std::vector<VertexId>{1});
            GPI_CHECK(db->find("key", "second").empty());
            verifyConsistency(*db);
            GPI_CHECK(db->put(3, "key", Value("recovered")));
        }
        {
            std::unique_ptr<Index> db = Index::open(config);
            verifyConsistency(*db);
            GPI_CHECK(db->find("key", "first") == std::vector<VertexId>{1});
            GPI_CHECK(db->find("key", "recovered") == std::vector<VertexId>{3});
            GPI_CHECK(db->find("key", "second").empty());
        }
    }
}

}  // namespace

int main() {
    testBasicCrudAndRestart();
    testWriteBatchAtomicity();
    testRandomModelWithFrequentCheckpoints();
    testConcurrentDisjointUpdates();
    testConcurrentMixedWritersAndReaders();
    testSingleProcessLock();
    testCorruptAndTornWalTail();

    if (g_failures == 0) {
        std::cout << "All GPI unit tests passed.\n";
        return 0;
    }
    std::cerr << g_failures << " GPI unit test checks failed.\n";
    return 1;
}
