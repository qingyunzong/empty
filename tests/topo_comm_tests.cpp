#include <topo_comm/distributed.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace topo_comm;

namespace {

int g_failures = 0;

void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++g_failures;
    }
}

void checkClose(double actual, double expected, const std::string& message) {
    if (std::fabs(actual - expected) >
        1e-9 * std::max(1.0, std::max(actual, expected))) {
        std::cerr << "FAIL: " << message << " actual=" << actual
                  << " expected=" << expected << '\n';
        ++g_failures;
    }
}

bool containsLinkType(const PathResult& path, LinkType type,
                      const Topology& topology) {
    for (size_t linkId : path.linkIds) {
        if (topology.link(linkId).type == type)
            return true;
    }
    return false;
}

bool allGpusCovered(const std::vector<size_t>& order,
                    const std::vector<size_t>& gpus) {
    std::set<size_t> seen(order.begin(), order.end());
    return seen.size() == gpus.size() && seen == std::set<size_t>(
        gpus.begin(), gpus.end());
}

void validateRing(const RingChannel& ring,
                  const std::vector<size_t>& gpus,
                  const Topology& topology) {
    check(allGpusCovered(ring.gpuOrder, gpus),
          "ring covers every GPU exactly once");
    check(ring.gpuOrder.size() == ring.legs.size(),
          "ring has a closing leg for every GPU");
    check(ring.bottleneckGbps > 0.0, "ring has positive bottleneck");
    size_t sysLinks = 0;
    for (const PathResult& leg : ring.legs) {
        check(leg.reachable, "ring leg is reachable");
        check(leg.bottleneckGbps >= ring.bottleneckGbps - 1e-12,
              "ring bottleneck is the minimum leg bottleneck");
        sysLinks += leg.sysLinkCount;
        for (size_t linkId : leg.linkIds)
            check(topology.link(linkId).enabled,
                  "ring uses only enabled physical links");
    }
    check(sysLinks == ring.sysLinkCount,
          "ring system-link accounting is correct");
}

void validateBinaryTree(const BinaryTree& tree,
                        const std::vector<size_t>& gpus,
                        const Topology& topology) {
    std::set<size_t> covered;
    std::map<size_t, size_t> childCount;
    covered.insert(tree.rootGpu);
    for (const TreeEdge& edge : tree.edges) {
        check(edge.path.reachable, "tree edge path is reachable");
        check(covered.insert(edge.childGpu).second,
              "tree is acyclic and has no duplicate child");
        ++childCount[edge.parentGpu];
        for (size_t linkId : edge.path.linkIds)
            check(topology.link(linkId).enabled,
                  "tree uses only enabled physical links");
    }
    check(covered == std::set<size_t>(gpus.begin(), gpus.end()),
          "tree covers all GPUs");
    for (const auto& count : childCount)
        check(count.second <= 2, "tree is binary");
    check(tree.internalGpus.size() * 2 == gpus.size(),
          "tree has balanced internal/leaf partitions");
}

} // namespace

namespace {

struct HybridMesh {
    Topology topology;
    std::vector<size_t> gpus;
    std::vector<size_t> nics;
    std::vector<size_t> nvlEdges;
};

HybridMesh buildHybridCubeMesh() {
    HybridMesh mesh;
    Topology& topology = mesh.topology;
    for (size_t index = 0; index < 8; ++index) {
        mesh.gpus.push_back(topology.addNode(
            NodeType::GPU, "gpu" + std::to_string(index)));
    }
    size_t switch0 =
        topology.addNode(NodeType::NVSWITCH, "nvswitch0");
    size_t switch1 =
        topology.addNode(NodeType::NVSWITCH, "nvswitch1");
    size_t pcieSwitch =
        topology.addNode(NodeType::PCIE_SWITCH, "pcie_switch");
    size_t cpu0 = topology.addNode(NodeType::CPU_NUMA, "cpu0");
    size_t cpu1 = topology.addNode(NodeType::CPU_NUMA, "cpu1");
    mesh.nics.push_back(topology.addNode(NodeType::NIC, "nic0"));
    mesh.nics.push_back(topology.addNode(NodeType::NIC, "nic1"));

    for (size_t index = 0; index < 8; ++index) {
        size_t localSwitch = index < 4 ? switch0 : switch1;
        mesh.nvlEdges.push_back(topology.addLink(
            mesh.gpus[index], localSwitch, 180.0, 0.08, LinkType::NVL));
        LinkType pcieType = index < 4 ? LinkType::PXB : LinkType::PHB;
        topology.addLink(mesh.gpus[index], pcieSwitch, 64.0, 0.25,
                         pcieType);
    }
    for (size_t index = 0; index < 4; ++index) {
        mesh.nvlEdges.push_back(topology.addLink(
            mesh.gpus[index], mesh.gpus[index + 4], 120.0, 0.10,
            LinkType::NVL));
    }
    topology.addLink(switch0, switch1, 180.0, 0.08, LinkType::NVL);
    topology.addLink(pcieSwitch, cpu0, 56.0, 0.35, LinkType::PHB);
    topology.addLink(pcieSwitch, cpu1, 56.0, 0.35, LinkType::PHB);
    topology.addLink(cpu0, cpu1, 24.0, 0.80, LinkType::SYS);
    topology.addLink(cpu0, mesh.nics[0], 50.0, 0.40, LinkType::PHB);
    topology.addLink(cpu1, mesh.nics[1], 50.0, 0.40, LinkType::PHB);
    return mesh;
}

void testHybridCubeMesh() {
    HybridMesh mesh = buildHybridCubeMesh();
    const Topology& topology = mesh.topology;

    PathResult gpuPath = topology.findPath(mesh.gpus[0], mesh.gpus[7]);
    check(gpuPath.reachable, "hybrid GPU path is reachable");
    checkClose(gpuPath.bottleneckGbps, 180.0,
               "hybrid GPU path keeps NVSwitch bandwidth");
    check(gpuPath.sysLinkCount == 0,
          "hybrid GPU path avoids socket SYS links");

    std::vector<NicAffinity> affinities =
        topology.assignNicAffinities();
    check(affinities.size() == 8, "all hybrid GPUs receive NIC affinity");
    std::map<size_t, size_t> nicLoad;
    for (const NicAffinity& affinity : affinities)
        ++nicLoad[affinity.nicId];
    check(nicLoad.size() == 2, "both hybrid NICs are used");
    for (const auto& load : nicLoad)
        check(load.second == 4, "hybrid NIC load is evenly balanced");

    SearchOptions options;
    options.nchannels = 2;
    options.minBandwidthGbps = 50.0;
    RingPlan ringPlan = RingPlanner(topology).search(options);
    check(ringPlan.channels.size() == 2, "hybrid creates two ring channels");
    check(ringPlan.aggregateBandwidthGbps >= 100.0,
          "hybrid ring aggregation maximizes constrained shared bandwidth");
    for (const RingChannel& ring : ringPlan.channels) {
        validateRing(ring, mesh.gpus, topology);
        bool onlyNvLink = !ring.legs.empty();
        for (const PathResult& leg : ring.legs)
            for (size_t linkId : leg.linkIds)
                if (topology.link(linkId).type != LinkType::NVL)
                    onlyNvLink = false;
        check(onlyNvLink,
              "hybrid rings stay on high-bandwidth NVLink paths");
        check(ring.bottleneckGbps >= 120.0,
              "hybrid residual ring bottleneck remains high");
        check(ring.sysLinkCount == 0,
              "hybrid rings avoid SYS links");
    }
}

} // namespace

namespace {

struct DualSocketTopology {
    Topology topology;
    std::vector<size_t> gpus;
    std::vector<size_t> nics;
};

DualSocketTopology buildDualSocketPcieTopology() {
    DualSocketTopology built;
    Topology& topology = built.topology;
    size_t cpu0 = topology.addNode(NodeType::CPU_NUMA, "cpu0");
    size_t cpu1 = topology.addNode(NodeType::CPU_NUMA, "cpu1");
    size_t switch0 =
        topology.addNode(NodeType::PCIE_SWITCH, "pcie0");
    size_t switch1 =
        topology.addNode(NodeType::PCIE_SWITCH, "pcie1");
    for (size_t index = 0; index < 8; ++index)
        built.gpus.push_back(topology.addNode(
            NodeType::GPU, "gpu" + std::to_string(index)));
    built.nics.push_back(topology.addNode(NodeType::NIC, "nic0"));
    built.nics.push_back(topology.addNode(NodeType::NIC, "nic1"));

    topology.addLink(cpu0, switch0, 56.0, 0.25, LinkType::PHB);
    topology.addLink(cpu1, switch1, 56.0, 0.25, LinkType::PHB);
    topology.addLink(cpu0, cpu1, 20.0, 0.90, LinkType::SYS);
    topology.addLink(cpu0, built.nics[0], 50.0, 0.35, LinkType::PHB);
    topology.addLink(cpu1, built.nics[1], 50.0, 0.35, LinkType::PHB);

    for (size_t index = 0; index < 4; ++index) {
        topology.addLink(switch0, built.gpus[index], 48.0, 0.20,
                         LinkType::PXB);
        topology.addLink(switch1, built.gpus[index + 4], 48.0, 0.20,
                         LinkType::PXB);
    }
    topology.addLink(switch0, built.gpus[1], 64.0, 0.15,
                     LinkType::PIX);
    topology.addLink(switch1, built.gpus[5], 64.0, 0.15,
                     LinkType::PIX);
    return built;
}

void testDualSocketPcieTopology() {
    DualSocketTopology built = buildDualSocketPcieTopology();
    const Topology& topology = built.topology;

    PathResult localPath =
        topology.findPath(built.gpus[0], built.gpus[2]);
    check(localPath.sysLinkCount == 0,
          "same-socket PCIe path does not cross QPI/UPI");
    PathResult remotePath =
        topology.findPath(built.gpus[0], built.gpus[4]);
    check(remotePath.sysLinkCount == 1,
          "cross-socket path uses one SYS crossing");
    checkClose(remotePath.bottleneckGbps, 20.0,
               "cross-socket bottleneck is the SYS link");

    SearchOptions options;
    options.nchannels = 1;
    options.minBandwidthGbps = 1.0;
    RingPlan ringPlan = RingPlanner(topology).search(options);
    const RingChannel& ring = ringPlan.channels.front();
    validateRing(ring, built.gpus, topology);
    check(ring.sysLinkCount <= 2,
          "dual-socket ring limits repeated QPI/UPI crossings");

    TreePlan treePlan = TreePlanner(topology).search(options);
    check(treePlan.channels.size() == 1,
          "dual-socket topology creates a double-tree channel");
    const DoubleTreeChannel& channel = treePlan.channels.front();
    validateBinaryTree(channel.treeA, built.gpus, topology);
    validateBinaryTree(channel.treeB, built.gpus, topology);

    std::set<size_t> internalA(channel.treeA.internalGpus.begin(),
                               channel.treeA.internalGpus.end());
    std::set<size_t> internalB(channel.treeB.internalGpus.begin(),
                               channel.treeB.internalGpus.end());
    std::vector<size_t> intersection;
    std::set_intersection(internalA.begin(), internalA.end(),
                          internalB.begin(), internalB.end(),
                          std::back_inserter(intersection));
    check(intersection.empty(),
          "double-tree internal node sets are complementary");
    check(internalA.size() == 4 && internalB.size() == 4,
          "double-tree internal/leaf work is balanced");
}

} // namespace

namespace {

struct DegradedMesh {
    Topology topology;
    std::vector<size_t> gpus;
    size_t failedDirectLink = 0;
};

DegradedMesh buildDegradedNvLinkTopology() {
    DegradedMesh built;
    Topology& topology = built.topology;
    for (size_t index = 0; index < 8; ++index)
        built.gpus.push_back(topology.addNode(
            NodeType::GPU, "gpu" + std::to_string(index)));
    size_t nvSwitch = topology.addNode(NodeType::NVSWITCH, "nvswitch");
    size_t pcieSwitch =
        topology.addNode(NodeType::PCIE_SWITCH, "pcie");
    size_t cpu = topology.addNode(NodeType::CPU_NUMA, "cpu");

    for (size_t index = 0; index < 8; ++index) {
        topology.addLink(built.gpus[index], nvSwitch, 180.0, 0.08,
                         LinkType::NVL);
        topology.addLink(built.gpus[index], pcieSwitch, 64.0, 0.25,
                         index % 2 == 0 ? LinkType::PIX
                                       : LinkType::PXB);
    }
    topology.addLink(pcieSwitch, cpu, 56.0, 0.35, LinkType::PHB);
    built.failedDirectLink = topology.addLink(
        built.gpus[0], built.gpus[1], 200.0, 0.09, LinkType::NVL);
    return built;
}

void testDegradedNvLinkReroute() {
    DegradedMesh built = buildDegradedNvLinkTopology();
    Topology& topology = built.topology;
    PathResult before =
        topology.findPath(built.gpus[0], built.gpus[1]);
    check(before.bottleneckGbps == 200.0,
          "healthy high-bandwidth direct NVLink is preferred");

    topology.setLinkEnabled(built.failedDirectLink, false);
    PathResult after = topology.findPath(built.gpus[0], built.gpus[1]);
    check(after.reachable, "degraded GPU pair remains reachable");
    check(after.bottleneckGbps == 180.0,
          "degraded direct NVLink reroutes through NVSwitch");
    check(!containsLinkType(after, LinkType::SYS, topology),
          "reroute does not cross socket fabric");

    SearchOptions options;
    options.nchannels = 1;
    options.minBandwidthGbps = 64.0;
    RingPlan ringPlan = RingPlanner(topology).search(options);
    validateRing(ringPlan.channels.front(), built.gpus, topology);
    check(ringPlan.channels.front().bottleneckGbps >= 180.0,
          "degraded topology still builds an NVSwitch ring");
}

} // namespace

namespace {

void testDoubleTreeComplementaryLoad() {
    HybridMesh mesh = buildHybridCubeMesh();
    const Topology& topology = mesh.topology;
    SearchOptions options;
    options.nchannels = 2;
    options.minBandwidthGbps = 20.0;

    TreePlan plan = TreePlanner(topology).search(options);
    check(plan.channels.size() == 2,
          "double-tree planner creates requested channels");

    for (const DoubleTreeChannel& channel : plan.channels) {
        validateBinaryTree(channel.treeA, mesh.gpus, topology);
        validateBinaryTree(channel.treeB, mesh.gpus, topology);
        std::map<size_t, char> internalA;
        std::map<size_t, char> internalB;
        for (size_t gpu : channel.treeA.internalGpus)
            internalA[gpu] = true;
        for (size_t gpu : channel.treeB.internalGpus)
            internalB[gpu] = true;

        for (size_t gpu : mesh.gpus) {
            check(internalA.count(gpu) != internalB.count(gpu),
                  "each GPU is internal in exactly one tree");
            bool leafInA =
                std::find(channel.treeA.leafGpus.begin(),
                          channel.treeA.leafGpus.end(), gpu) !=
                channel.treeA.leafGpus.end();
            bool leafInB =
                std::find(channel.treeB.leafGpus.begin(),
                          channel.treeB.leafGpus.end(), gpu) !=
                channel.treeB.leafGpus.end();
            check(leafInA != leafInB,
                  "each GPU is a leaf in exactly one tree");
        }

        std::map<size_t, size_t> childLoad;
        for (const TreeEdge& edge : channel.treeA.edges)
            ++childLoad[edge.parentGpu];
        for (const TreeEdge& edge : channel.treeB.edges)
            ++childLoad[edge.parentGpu];
        for (size_t gpu : mesh.gpus)
            check(childLoad[gpu] <= 3,
                  "complementary double-tree forwarding load is bounded");
        check(channel.treeA.internalGpus.size() == 4 &&
                  channel.treeB.internalGpus.size() == 4,
              "internal and leaf partitions contain four GPUs each");
        check(channel.allocatedRateGbps >= options.minBandwidthGbps,
              "tree channel receives minimum fair-share bandwidth");
    }
}

} // namespace

namespace {

struct MultiHostTopology {
    Topology topology;
    std::vector<size_t> gpus;
    std::vector<size_t> nics;
};

MultiHostTopology buildTwoHostTopology() {
    MultiHostTopology built;
    Topology& topology = built.topology;
    std::vector<size_t> cpus;
    std::vector<size_t> switches;

    for (size_t host = 0; host < 2; ++host) {
        cpus.push_back(topology.addNode(
            NodeType::CPU_NUMA, "cpu" + std::to_string(host), host));
        switches.push_back(topology.addNode(
            NodeType::PCIE_SWITCH, "pcie" + std::to_string(host), host));
        for (size_t index = 0; index < 4; ++index) {
            size_t gpu = topology.addNode(
                NodeType::GPU,
                "gpu" + std::to_string(host) + "_" +
                    std::to_string(index),
                host);
            built.gpus.push_back(gpu);
            topology.addLink(switches.back(), gpu, 64.0, 0.20,
                             LinkType::PXB);
        }
        for (size_t index = 0; index < 2; ++index) {
            size_t nic = topology.addNode(
                NodeType::NIC,
                "nic" + std::to_string(host) + "_" +
                    std::to_string(index),
                host);
            built.nics.push_back(nic);
            topology.addLink(cpus.back(), nic, 50.0, 0.35,
                             LinkType::PHB);
        }
        topology.addLink(cpus.back(), switches.back(), 56.0, 0.30,
                         LinkType::PHB);
    }

    topology.addLink(built.nics[0], built.nics[2], 100.0, 1.0,
                     LinkType::NET);
    topology.addLink(built.nics[1], built.nics[3], 100.0, 1.0,
                     LinkType::NET);
    return built;
}

void testDistributedStitching() {
    MultiHostTopology built = buildTwoHostTopology();
    const Topology& topology = built.topology;
    DistributedPlanner planner(topology);

    SearchOptions options;
    options.minBandwidthGbps = 1.0;
    GlobalRingPlan ring = planner.buildGlobalRing(options);
    check(ring.segments.size() == 2,
          "global ring contains one segment per host");
    check(ring.crossLinks.size() == 2,
          "global ring closes with two directional cross-host links");
    check(allGpusCovered(ring.gpuOrder, built.gpus),
          "global ring covers all GPUs once");
    for (const CrossHostLink& link : ring.crossLinks)
        check(containsLinkType(link.path, LinkType::NET, topology),
              "global ring uses RDMA NET links");
    check(ring.bottleneckGbps >= 50.0,
          "global ring bottleneck includes selected NIC paths");

    GlobalTreePlan tree = planner.buildGlobalDoubleTrees(options);
    check(tree.segments.size() == 2,
          "global double trees contain one local pair per host");
    check(tree.crossLinksA.size() == 1 &&
              tree.crossLinksB.size() == 1,
          "both global trees stitch hosts with an acyclic chain");
    for (const LocalTreeSegment& segment : tree.segments) {
        validateBinaryTree(segment.treeA,
                           topology.gpus(segment.hostId), topology);
        validateBinaryTree(segment.treeB,
                           topology.gpus(segment.hostId), topology);
        check(segment.rootNicId < topology.nodes().size(),
              "each host selects a root-affine NIC");
    }
    check(containsLinkType(tree.crossLinksA.front().path, LinkType::NET,
                           topology) &&
              containsLinkType(tree.crossLinksB.front().path,
                               LinkType::NET, topology),
          "global double trees use RDMA NET chains");
}

} // namespace

int main() {
    testHybridCubeMesh();
    testDualSocketPcieTopology();
    testDegradedNvLinkReroute();
    testDoubleTreeComplementaryLoad();
    testDistributedStitching();
    if (g_failures != 0) {
        std::cerr << g_failures << " topology test(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "all topology tests passed\n";
    return EXIT_SUCCESS;
}
