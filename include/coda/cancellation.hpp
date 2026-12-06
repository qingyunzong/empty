#pragma once

#include "coda/cml_record.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace coda {

struct CancellationOptions {
    bool coalesce_data_writes = true;
    bool coalesce_mode_writes = true;
    bool cancel_closed_lifecycle = true;
    bool enforce_rename_dependency_barrier = true;
};

struct CancellationTraceEntry {
    std::size_t index = 0;
    OpType op = OpType::Store;
    std::string reason;
    std::size_t canceled_by = static_cast<std::size_t>(-1);
};

struct CancellationReport {
    std::size_t input_count = 0;
    std::size_t output_count = 0;
    std::vector<std::size_t> canceled_indices;
    std::vector<CancellationTraceEntry> trace;
    std::vector<std::size_t> barrier_indices;

    double compressionRatio() const {
        if (input_count == 0) {
            return 0.0;
        }
        return static_cast<double>(canceled_indices.size()) / static_cast<double>(input_count);
    }

    std::size_t canceledCount() const {
        return canceled_indices.size();
    }
};

struct OptimizationResult {
    std::vector<CmlRecord> records;
    CancellationReport report;
};

class CmlDependencyGraph {
public:
    std::vector<std::vector<std::size_t>> predecessors;
    std::map<Fid, std::size_t> creator;
    std::set<Fid> rename_objects;
    std::set<Fid> rename_target_victims;

    static CmlDependencyGraph build(const std::vector<CmlRecord>& records) {
        CmlDependencyGraph graph;
        const std::size_t count = records.size();
        graph.predecessors.assign(count, {});

        for (std::size_t i = 0; i < count; ++i) {
            const CmlRecord& record = records[i];
            if (record.op == OpType::Create || record.op == OpType::Mkdir) {
                graph.creator.emplace(record.object_fid, i);
            }
        }

        auto addEdge = [&](std::size_t from, std::size_t to) {
            if (from == to) {
                return;
            }
            auto& edges = graph.predecessors[from];
            if (std::find(edges.begin(), edges.end(), to) == edges.end()) {
                edges.push_back(to);
            }
        };

        for (std::size_t i = 0; i < count; ++i) {
            const CmlRecord& record = records[i];

            const auto creatorIt = graph.creator.find(record.object_fid);
            if (creatorIt != graph.creator.end() && creatorIt->second < i &&
                record.op != OpType::Create && record.op != OpType::Mkdir) {
                addEdge(i, creatorIt->second);
            }

            const Fid sourceParent = record.parent_fid == 0 ? kRootFid : record.parent_fid;
            const auto sourceParentIt = graph.creator.find(sourceParent);
            if (sourceParentIt != graph.creator.end() && sourceParentIt->second < i) {
                addEdge(i, sourceParentIt->second);
            }

            if (record.op == OpType::Rename) {
                graph.rename_objects.insert(record.object_fid);
                const Fid targetParent = record.target_parent_fid == 0 ? kRootFid
                                                                      : record.target_parent_fid;
                const auto targetParentIt = graph.creator.find(targetParent);
                if (targetParentIt != graph.creator.end() && targetParentIt->second < i) {
                    addEdge(i, targetParentIt->second);
                }
                if (record.target_object_fid != 0) {
                    graph.rename_target_victims.insert(record.target_object_fid);
                    const auto victimIt = graph.creator.find(record.target_object_fid);
                    if (victimIt != graph.creator.end() && victimIt->second < i) {
                        addEdge(i, victimIt->second);
                    }
                }
            }
        }

        return graph;
    }
};

class CmlCancellationOptimizer {
public:
    explicit CmlCancellationOptimizer(CancellationOptions options = {}) : options_(options) {}

    OptimizationResult optimize(const std::vector<CmlRecord>& records) const {
        OptimizationResult result;
        CancellationReport& report = result.report;
        report.input_count = records.size();

        const std::size_t count = records.size();
        std::vector<bool> canceled(count, false);
        std::vector<bool> barrier(count, false);
        std::vector<std::size_t> canceled_by(count, static_cast<std::size_t>(-1));
        std::vector<CancellationTraceEntry> traces;

        const CmlDependencyGraph graph = CmlDependencyGraph::build(records);

        auto markCanceled = [&](std::size_t index, std::size_t canceledBy, const std::string& reason) {
            if (canceled[index]) {
                return;
            }
            canceled[index] = true;
            canceled_by[index] = canceledBy;
            traces.push_back({index, records[index].op, reason, canceledBy});
        };

        for (std::size_t i = 0; i < count; ++i) {
            if (records[i].op == OpType::Rename) {
                barrier[i] = true;
            }
        }

        if (options_.coalesce_data_writes) {
            for (std::size_t later = 0; later < count; ++later) {
                const CmlRecord& current = records[later];
                if (current.op == OpType::Store) {
                    for (std::size_t earlier = 0; earlier < later; ++earlier) {
                        if (records[earlier].object_fid != current.object_fid) {
                            continue;
                        }
                        if (records[earlier].op == OpType::Store ||
                            records[earlier].op == OpType::Truncate) {
                            markCanceled(earlier, later,
                                         "later STORE replaces complete object data");
                        }
                    }
                }
            }
        }

        if (options_.coalesce_mode_writes) {
            for (std::size_t later = 0; later < count; ++later) {
                if (records[later].op != OpType::Chmod) {
                    continue;
                }
                for (std::size_t earlier = 0; earlier < later; ++earlier) {
                    if (records[earlier].object_fid == records[later].object_fid &&
                        records[earlier].op == OpType::Chmod) {
                        markCanceled(earlier, later, "later CHMOD replaces the prior mode");
                    }
                }
            }
        }

        if (options_.cancel_closed_lifecycle) {
            for (std::size_t deletion = 0; deletion < count; ++deletion) {
                const CmlRecord& deletionRecord = records[deletion];
                if (deletionRecord.op != OpType::Unlink && deletionRecord.op != OpType::Rmdir) {
                    continue;
                }

                const Fid fid = deletionRecord.object_fid;
                for (std::size_t earlier = 0; earlier < deletion; ++earlier) {
                    if (records[earlier].object_fid != fid) {
                        continue;
                    }
                    if (records[earlier].op == OpType::Store ||
                        records[earlier].op == OpType::Chmod ||
                        records[earlier].op == OpType::Truncate) {
                        markCanceled(earlier, deletion,
                                     "terminal deletion makes earlier mutation redundant");
                    }
                }

                const auto creatorIt = graph.creator.find(fid);
                if (creatorIt == graph.creator.end() || creatorIt->second >= deletion) {
                    continue;
                }

                const std::size_t creator = creatorIt->second;
                const OpType creatorOp = records[creator].op;
                if ((deletionRecord.op == OpType::Unlink && creatorOp != OpType::Create) ||
                    (deletionRecord.op == OpType::Rmdir && creatorOp != OpType::Mkdir)) {
                    continue;
                }

                bool crossesRename = false;
                for (std::size_t middle = creator + 1; middle < deletion; ++middle) {
                    if (records[middle].op == OpType::Rename &&
                        records[middle].object_fid == fid) {
                        crossesRename = true;
                        barrier[middle] = true;
                    }
                }

                const bool crossFileDependency =
                    options_.enforce_rename_dependency_barrier &&
                    (crossesRename || graph.rename_target_victims.count(fid) != 0);
                if (crossFileDependency) {
                    continue;
                }

                if (deletionRecord.op == OpType::Rmdir &&
                    directoryHasChildrenBefore(records, deletion, fid)) {
                    barrier[creator] = true;
                    barrier[deletion] = true;
                    continue;
                }

                std::set<std::size_t> candidate;
                candidate.insert(creator);
                candidate.insert(deletion);
                for (std::size_t middle = creator + 1; middle < deletion; ++middle) {
                    if (records[middle].object_fid == fid &&
                        (records[middle].op == OpType::Store ||
                         records[middle].op == OpType::Chmod ||
                         records[middle].op == OpType::Truncate)) {
                        candidate.insert(middle);
                    }
                }

                bool graphSafe = true;
                for (std::size_t dependent = 0; dependent < count && graphSafe; ++dependent) {
                    if (candidate.count(dependent) != 0 || canceled[dependent]) {
                        continue;
                    }
                    for (std::size_t prerequisite : graph.predecessors[dependent]) {
                        if (candidate.count(prerequisite) != 0) {
                            graphSafe = false;
                            break;
                        }
                    }
                }

                if (!graphSafe) {
                    barrier[creator] = true;
                    barrier[deletion] = true;
                    continue;
                }

                for (std::size_t index : candidate) {
                    if (index == creator) {
                        markCanceled(index, deletion, "closed create-delete lifecycle cancels creation");
                    } else if (index == deletion) {
                        markCanceled(index, creator, "closed create-delete lifecycle cancels deletion");
                    } else {
                        markCanceled(index, deletion, "closed lifecycle removes redundant mutation");
                    }
                }
            }
        }

        for (std::size_t i = 0; i < count; ++i) {
            if (canceled[i]) {
                report.canceled_indices.push_back(i);
            } else {
                result.records.push_back(records[i]);
            }
            if (barrier[i]) {
                report.barrier_indices.push_back(i);
            }
        }
        report.output_count = result.records.size();

        std::sort(traces.begin(), traces.end(),
                  [](const CancellationTraceEntry& left, const CancellationTraceEntry& right) {
                      return left.index < right.index;
                  });
        report.trace = std::move(traces);
        return result;
    }

private:
    struct LightweightNode {
        Fid parent_fid = kRootFid;
        std::string name;
        NodeKind kind = NodeKind::File;
    };

    static bool directoryHasChildrenBefore(const std::vector<CmlRecord>& records,
                                           std::size_t deletionIndex, Fid directoryFid) {
        std::map<Fid, LightweightNode> nodes;
        std::map<std::pair<Fid, std::string>, Fid> bindings;
        nodes.emplace(kRootFid, LightweightNode{kRootFid, "", NodeKind::Directory});
        bindings.emplace(std::make_pair(kRootFid, std::string{}), kRootFid);

        auto parentOf = [](const CmlRecord& record) {
            return record.parent_fid == 0 ? kRootFid : record.parent_fid;
        };
        auto targetParentOf = [](const CmlRecord& record) {
            return record.target_parent_fid == 0 ? kRootFid : record.target_parent_fid;
        };

        for (std::size_t i = 0; i < deletionIndex; ++i) {
            const CmlRecord& record = records[i];
            switch (record.op) {
            case OpType::Create:
            case OpType::Mkdir: {
                const Fid parent = parentOf(record);
                nodes.emplace(record.object_fid,
                              LightweightNode{parent, record.name,
                                              record.op == OpType::Mkdir
                                                  ? NodeKind::Directory
                                                  : NodeKind::File});
                bindings[{parent, record.name}] = record.object_fid;
                break;
            }
            case OpType::Unlink:
            case OpType::Rmdir: {
                nodes.erase(record.object_fid);
                bindings.erase({parentOf(record), record.name});
                for (auto it = bindings.begin(); it != bindings.end();) {
                    if (it->second == record.object_fid) {
                        it = bindings.erase(it);
                    } else {
                        ++it;
                    }
                }
                break;
            }
            case OpType::Rename: {
                bindings.erase({parentOf(record), record.name});
                const Fid targetParent = targetParentOf(record);
                bindings.erase({targetParent, record.target_name});
                if (record.target_object_fid != 0) {
                    nodes.erase(record.target_object_fid);
                }
                auto nodeIt = nodes.find(record.object_fid);
                if (nodeIt != nodes.end()) {
                    nodeIt->second.parent_fid = targetParent;
                    nodeIt->second.name = record.target_name;
                }
                bindings[{targetParent, record.target_name}] = record.object_fid;
                break;
            }
            case OpType::Store:
            case OpType::Chmod:
            case OpType::Truncate:
                break;
            }
        }

        for (const auto& entry : nodes) {
            if (entry.first != directoryFid && entry.second.parent_fid == directoryFid) {
                return true;
            }
        }
        return false;
    }

    CancellationOptions options_;
};

inline OptimizationResult optimizeCml(const std::vector<CmlRecord>& records,
                                      CancellationOptions options = {}) {
    return CmlCancellationOptimizer(options).optimize(records);
}

class LiveCmlOptimizer {
public:
    explicit LiveCmlOptimizer(CancellationOptions options = {}) : optimizer_(options) {}

    void append(const CmlRecord& record) {
        raw_records_.push_back(record);
        latest_ = optimizer_.optimize(raw_records_);
    }

    const std::vector<CmlRecord>& optimizedRecords() const {
        return latest_.records;
    }

    const CancellationReport& report() const {
        return latest_.report;
    }

    const std::vector<CmlRecord>& rawRecords() const {
        return raw_records_;
    }

private:
    CancellationOptions options_;
    CmlCancellationOptimizer optimizer_;
    std::vector<CmlRecord> raw_records_;
    OptimizationResult latest_;
};

} // namespace coda
