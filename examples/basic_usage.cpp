#include "coda/coda_cml.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace coda;

namespace {

std::vector<std::uint8_t> bytes(const std::string& value) {
    std::vector<std::uint8_t> result;
    result.reserve(value.size());
    for (char item : value) {
        result.push_back(static_cast<std::uint8_t>(item));
    }
    return result;
}

std::string text(const std::vector<std::uint8_t>& value) {
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

fs::path journalPath() {
    if (const char* temporaryDirectory = std::getenv("TMPDIR");
        temporaryDirectory != nullptr && temporaryDirectory[0] != '\0') {
        return fs::path(temporaryDirectory) / "coda-cml-basic-example.cml";
    }
    return fs::path("coda-cml-basic-example.cml");
}

} // namespace

int main() {
    const fs::path path = journalPath();
    std::error_code error;
    fs::remove(path, error);

    {
        CmlJournal journal(path);

        CmlRecord firstStore;
        firstStore.op = OpType::Store;
        firstStore.object_fid = 42;
        firstStore.name = "document.txt";
        firstStore.client_id = "client-a";
        firstStore.precondition_vv = VersionVector{{"server", 1U}};
        firstStore.mutation_vv = VersionVector{{"server", 1U}, {"client-a", 1U}};
        firstStore.data = bytes("first draft");
        journal.append(firstStore);

        CmlRecord secondStore;
        secondStore.op = OpType::Store;
        secondStore.object_fid = 42;
        secondStore.name = "document.txt";
        secondStore.client_id = "client-a";
        secondStore.precondition_vv = VersionVector{{"server", 1U}, {"client-a", 1U}};
        secondStore.mutation_vv = VersionVector{{"server", 1U}, {"client-a", 2U}};
        secondStore.data = bytes("final draft");
        journal.append(secondStore);

        journal.close();
    }

    const std::vector<CmlRecord> recovered = CmlJournal::recover(path);
    const OptimizationResult optimized = optimizeCml(recovered);

    std::cout << "raw CML records: " << recovered.size() << '\n';
    std::cout << "optimized records: " << optimized.records.size() << '\n';
    std::cout << "canceled records: " << optimized.report.canceledCount() << '\n';

    ReplicaFileSystem server;
    server.seedFile(42U, kRootFid, "document.txt", bytes("server baseline"),
                     kDefaultFileMode, VersionVector{{"server", 1U}});

    ReintegrationReport report = reintegrateAtomically(server, optimized.records);
    std::cout << "reintegration state: " << reintegrationStateName(report.state) << '\n';
    if (report.state == ReintegrationState::Completed && server.find(42U) != nullptr) {
        std::cout << "server content: " << text(server.find(42U)->data) << '\n';
    }

    fs::remove(path, error);
    return report.state == ReintegrationState::Completed ? 0 : 1;
}
