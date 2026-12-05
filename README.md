分层多设备文件系统（类似 Bcachefs 架构）允许单个存储池混合高速 NVMe、普通 SATA SSD 与大容量 HDD，并为每个设备赋予不同耐久度权重（`durability`，例如 RAID 卡后设备为 2、单盘为 1、纯缓存盘为 0）及前后台目标策略（`foreground_target` / `background_target` / `promote_target`）。请供分布式存储节点调度器调用，以 C++17 构建一个可嵌入的多设备复制与降级分配决策库（零第三方依赖，`-Wall -Wextra -Wconversion -Werror`）。要求实现：1）副本/纠删码耐久度约束求解：写入请求指定所需副本数 `replicas` 或纠删码 `(K, M)`，分配器须优先在 `foreground_target` 内按剩余空间加权轮询挑选互不重叠的故障域设备，累计 `durability` 满足要求；当高速层容量告急或离线设备导致无法满足目标耐久度时，按配置决定降级回落到池内其他健康设备或显式拒绝并报告缺口，绝不把同一条带的两个分片落入同一设备或以 `durability=0` 设备充数；2）后台分层迁移（Rebalance）与读热点提升（Promote）：追踪冷数据区段将其从高速层迁移至 `background_target` 并维护迁移期间的双写/引用一致性，热点读命中低速层时异步生成高速层非耐久副本（不计入主耐久度配额）；3）设备标记 `evacuate`（只读排空）或 `failed` 后，自动计算受影响条带的修复计划并保证修复完成后全池满足目标耐久度。测试需覆盖异构耐久度权重累加、高速层满载降级回落、故障排空重平衡与零数据降级误判。

## mdpool：可嵌入的多设备复制/降级分配决策库

纯 C++17、仅依赖标准库，编译为静态库 `libmdpool.a`，公开 API 见
`include/mdpool/mdpool.hpp`，Pimpl 封装便于嵌入节点调度器。

### 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

库与测试均以 `-Wall -Wextra -Wconversion -Werror` 编译。

### 决策模型

- **设备**：`DeviceConfig` 声明容量、`durability` 权重（0 为纯缓存）、
  `foreground/background/promote_target` 与故障域；空故障域按单设备独立处理。
- **写入分配**：`WriteRequest::replicated` / `erasureCoded` 给出副本数或
  `(K, M)`。分配器先在 `foreground_target` 内按剩余空间做加权轮询，强制
  故障域互不重叠；`AllowFallback` 时回落到池内其他健康耐久设备，否则
  `RejectOnGap` 并在 `AllocationOutcome` 中返回 `durability_gap`。
  预留失败会整体回滚，绝不产生半分配；`durability=0` 设备永不承载耐久分片。
- **Rebalance**：`plan_rebalance` 依据冷读空闲时间为高速层分片生成迁移
  任务，目标设备必须保持条带耐久度不下降且故障域不重叠；迁移经过
  `Planned -> DualWriting -> Completed/Aborted` 状态机，中止时仅释放目标
  预留，源分片始终有效。
- **Promote**：热点条带在 `promote_target`（或高速层中的 0 权重设备）上
  生成非耐久缓存副本，独立计入空间但不参与耐久度；`evict_cache` 按 LRU
  回收，缓存盘故障只清理缓存、不触发数据降级。
- **修复计划**：`mark_device` 标记 `Evacuating`（只读排空，生成 Drain）
  或 `Failed`（生成 Rebuild）。`build_repair_plan` 逐条带挑选不与现存分片
  共故障域的健康耐久设备，并校验修复后权重达标；无可行目标时任务
  `feasible=false`，`execute_repair` 拒绝执行而非伪造覆盖。

### 测试覆盖

`tests/mdpool_tests.cpp` 含六组场景：异构权重累加与缺口报告、高速层满载
回落/显式拒绝、故障重建与排空重平衡（含共故障域互斥）、零数据降级误判
（缓存丢失/只读排空）、迁移双写-完成-中止与热点提升/LRU 淘汰、修复不可行
时的诚实降级。
