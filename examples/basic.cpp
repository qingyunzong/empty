#include "gpi/graph_property_index.hpp"

#include <iostream>
#include <string>

using namespace gpi;

int main(int argc, char** argv) {
    const std::string directory = argc > 1 ? argv[1] : "gpi-example-data";

    Config config;
    config.directory = directory;

    std::unique_ptr<Index> db = Index::open(config);

    db->put(1, "name", Value("alice"));
    db->put(2, "name", Value("alice"));
    db->put(1, "age", Value(static_cast<std::int64_t>(31)));

    const std::vector<VertexId> alice = db->find("name", Value("alice"));
    std::cout << "Vertices named alice:";
    for (VertexId vertex : alice) std::cout << ' ' << vertex;
    std::cout << '\n';

    Value age;
    if (db->get(1, "age", age)) {
        std::cout << "Vertex 1 age=" << age.asInt64() << '\n';
    }

    WriteBatch batch;
    batch.put(1, "city", "Shanghai");
    batch.eraseProperty(1, "age");
    db->commit(batch);

    db->checkpoint();
    db->close();

    std::unique_ptr<Index> reopened = Index::open(config);
    std::cout << "After restart, vertex 1 properties:\n";
    for (const auto& [key, value] : reopened->properties(1)) {
        std::cout << "  " << key << " = " << value.payload() << '\n';
    }
    return 0;
}
