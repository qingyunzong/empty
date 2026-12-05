多租户大模型推理平台（Punica / S-LoRA 架构）在单一共享基座模型上同时服务数百个租户各自微调的 LoRA 低秩适配器（`rank r` 可异构取值如 `4, 8, 16, 32`），每个解码批次的请求可能指向不同适配器，而 GPU 显存槽位有限无法同时常驻全部适配器。请为多租户推理引擎实现一套可嵌入的 C++17 LoRA 适配器内存池管理与异构秩分段矩阵乘（SGMV）批调度库（零第三方依赖，`-Wall -Wextra -Wconversion -Werror`）。实现要点：1）分级适配器缓存池（GPU 显存槽位 + 主机内存 + 磁盘按需加载）：以固定页面或按秩切片管理显存池，使用引用计数（Pin）锁定当前正在执行批次所需的全部适配器防止在计算中途被逐出，空闲槽位采用带访问热度与加载代价权重的 LRU/LFU 策略驱逐；2）冲突感知批组包调度器：当待处理请求队列引用的唯一适配器总显存超过池容量上限时，调度器必须将请求划分为若干可容纳子批并尽量按适配器 ID 聚批提升复用率，同时通过等待老化权重防止冷门小租户请求永久饥饿；3）异构秩分段矩阵乘（Segmented Gather Matrix-Vector Multiplication, SGMV）计算核：给定基础层输出 `Y_base`、混合批次输入张量 `X` 及每条样本对应的 `(adapter_id, rank, scaling alpha/r)`，对未启用 LoRA 的样本原样直通，对启用不同秩 LoRA 的样本按适配器分组执行 `Y_i = Y_base_i + (alpha/r) * (X_i * A_id) * B_id` 累加，并与逐样本独立计算结果比特/浮点级核对一致。测试须覆盖异构秩混合批计算精度、显存池高压换入换出与 Pin 防误逐、以及冷门租户防饥饿调度验证。

## lora_sgmv：可嵌入的多租户 LoRA 池化与 SGMV 库

零第三方依赖的 C++17 静态/头文件库，代码全部位于 `include/lora_sgmv/`，
可整体嵌入推理引擎的翻译单元。GPU 显存以受控的设备槽位缓冲模拟，接口与
真实设备分配器一一对应，便于替换为 CUDA/HIP 实现。

### 模块

- `types.hpp`：`AdapterSpec` / `AdapterWeights`（行主序 A=[in,r]、B=[r,out]）。
- `disk_store.hpp`：磁盘层（模拟），持有适配器规范副本并计量按需加载传输量。
- `adapter_pool.hpp`：三级缓存池。
  - 设备层按秩切片，每个秩独立固定槽位池；主机层为字节预算 LRU 缓存；磁盘按需加载。
  - `PinGuard` 提供 RAII 引用计数，计算期间被 Pin 的适配器绝不参与驱逐。
  - 驱逐键融合最近性（LRU）、访问热度（LFU）与加载代价：
    `w_r*log1p(age) + w_c*log1p(cost) - w_f*log1p(hits)`，并提供纯 LRU / 纯 LFU 模式。
  - `tryPinBatch` 对去重后的适配器集合做 all-or-nothing 钉选，容量判定把
    “空槽 + 已占用但未 Pin 的可回收槽”都计入。
- `scheduler.hpp`：冲突感知批组包。
  - 请求按适配器聚批，按各秩驻留槽位与批大小切分为可容纳子批。
  - 选择评分 = 复用权重×组大小 + 老化权重×等待时长；另设 `max_wait_guarantee`
    硬老化守卫，保证冷门小租户在有界等待内被调度。
  - `max_sub_batches_per_round` 限制每轮子批数，未调度请求留待下一轮。
  - LoRA 直通请求（`kNoAdapter`）只占请求槽、不占设备槽。
- `sgmv.hpp`：异构秩 SGMV 核。
  - `sgmvSegmented` 把批次切成同适配器最大连续段分组计算，未启用 LoRA 行原样直通。
  - `sgmvPerSampleReference` 逐样本独立执行；两者共享同一行内核
    `detail::computeLoraRow`，浮点操作序列完全一致，结果逐位（bit-exact）相同。

### 构建与测试

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

编译选项含 `-Wall -Wextra -Wconversion -Wsign-conversion -Wpedantic -Werror`。
测试覆盖：异构秩（4/8/16/32）混合批精度与逐位一致性、三级池高压换入换出、
Pin 防误逐与 all-or-nothing、LRU/LFU/加权驱逐、主机缓存抖动、未知/不支持秩拒绝、
子批切分与适配器聚批、老化防饥饿及无老化对照、以及调度→池→SGMV 端到端集成。
