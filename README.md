# TopoComm

TopoComm 是一个仅依赖 C++17 标准库的可嵌入硬件拓扑与集合通信通道搜索库。它面向 NVLink/NVSwitch、PCIe Switch、NUMA Socket 和 RDMA NIC 混合拓扑，输出高带宽 Ring、Double Binary Tree 以及多机拼接方案。

## 模块

- `include/topo_comm/topology.hpp`：异构节点、双向物理边、故障开关、最优路径和 NIC 亲和分配。
- `include/topo_comm/planner.hpp`：哈密顿 Ring、Double Binary Tree、共享边配额和最大最小公平带宽分配。
- `include/topo_comm/distributed.hpp`：多主机 entry/exit NIC 选择、跨机 Ring、主机链 Tree 和全局覆盖/无环校验。

## 快速使用

```cpp
#include <topo_comm/distributed.hpp>

topo_comm::Topology topology;
size_t gpu0 = topology.addNode(topo_comm::NodeType::GPU, "gpu0");
size_t gpu1 = topology.addNode(topo_comm::NodeType::GPU, "gpu1");
topology.addLink(gpu0, gpu1, 180.0, 0.08, topo_comm::LinkType::NVL);

topo_comm::PathResult path = topology.findPath(gpu0, gpu1);
topo_comm::SearchOptions options;
options.nchannels = 2;
options.minBandwidthGbps = 50.0;
topo_comm::RingPlan ring = topo_comm::RingPlanner(topology).search(options);
topo_comm::TreePlan tree = topo_comm::TreePlanner(topology).search(options);
topo_comm::GlobalRingPlan globalRing =
    topo_comm::DistributedPlanner(topology).buildGlobalRing(options);
```

路径按瓶颈带宽、跳数、延迟、`SYS` 边数量和非 NVLink 边数量的字典序选择。NIC 绑定使用最小费用最大流，保证每张 GPU 选择可达的最佳路径，同时每个 NIC 最多承载 `ceil(GPU / NIC)` 张 GPU。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

测试目标使用 `-Wall -Wextra -Wconversion -Werror`，覆盖：

- 8 卡 Hybrid Cube Mesh 的 NVSwitch/NVLink Ring、多 NIC 均衡和共享带宽配额。
- 双 Socket PCIe 拓扑的本 Socket 优先与受限 `SYS` 跨越。
- 单 NVLink 降级禁用后的 NVSwitch 自动绕行。
- Double Binary Tree 内部/叶子节点互补、二叉度约束和通道带宽。
- 双机 RDMA `NET` 拓扑的全局 Ring、entry/exit NIC、主机链 Tree、全覆盖和无环校验。
