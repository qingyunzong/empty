# gpt-core：可嵌入的 C++17 UEFI GPT 编解码 / 校验 / 双表自愈库

面向裸金属与云盘编排代理的 GPT（GUID Partition Table）核心库。仅使用 C++17 标准库
（`<cstdio>` 等 C 标准库除外，无任何第三方依赖），以
`-Wall -Wextra -Wconversion -Werror` 零警告构建。

实现严格遵循 UEFI 规范的小端二进制布局，并提供加载期校验、主/备表互愈、在线扩容
备表重定位，以及“先写备表、再写主表”的崩溃安全提交序。

## 目录结构

- `include/gpt/gpt.hpp`：公共 API（唯一需要嵌入的头文件；`include/gpt.hpp` 为便利转发头）。
- `src/gpt.cpp`：CRC32、混合字节序 GUID、UTF-16LE 名称、MBR/Header/Entry 编解码、
  校验、探测与自愈状态机、分区增删改、内存/文件块设备。
- `tests/test_gpt.cpp`：无第三方框架的断言测试，450+ 检查，覆盖全部规定场景。
- `tests/cli_smoke.sh`：`gpttool` 端到端冒烟（由 CTest 调用）。
- `tools/gpt_tool.cpp`：命令行工具 `gpttool`（create / info / add / rm / rename / resize-image）。
- `CMakeLists.txt`：构建 `gptcore` 静态库、`gpt_tests`、`gpttool` 并注册 CTest。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/gpt_tests          # 直接运行详细测试输出
./build/gpttool help
```

也可以不使用 CMake 直接编译库与测试：

```bash
g++ -std=c++17 -Wall -Wextra -Wconversion -Werror -Iinclude -c src/gpt.cpp -o gpt.o
g++ -std=c++17 -Wall -Wextra -Wconversion -Werror -Iinclude tests/test_gpt.cpp gpt.o -o gpt_tests
```

## 快速上手

```cpp
#include "gpt/gpt.hpp"
using namespace gpt;

MemoryBlockDevice disk(64ULL * 1024 * 1024);   // 测试/内存盘；生产可换 FileBlockDevice
auto gpt = GptDisk::create(disk, kSectorSize512,
                           CreateOptions{Guid::parse("11111111-2222-3333-4444-555555555555")});

PartitionRequest req;
req.name = "系统分区";                         // UTF-8，内部编为 UTF-16LE
req.typeGuid = Guid::efiSystemPartition();     // 混合字节序 GUID
req.sizeBytes = 1ULL * 1024 * 1024 * 1024;     // 1 GiB
req.alignmentBytes = kDefaultAlignmentBytes;   // 1 MiB 对齐（512B/4096B 扇区均成立）
PartitionInfo part = gpt->addPartition(req);   // 校验 + 崩溃安全提交

LoadReport report;
auto restored = GptDisk::load(disk, kSectorSize512, &report); // 校验并自动自愈
```

接入真实块设备时，实现 `gpt::BlockDevice`（`byteSize/readAt/writeAt/flush`）即可；
库自带 `FileBlockDevice`（基于 `FILE*` 的镜像/设备文件）与 `MemoryBlockDevice`
（测试与内存盘）。扇区大小由集成方按设备逻辑扇区（如 Linux `BLKSSZGET`）传入，
支持任意 2 的幂且 ≥ 512（完整测试覆盖 512 与 4096）。

## 规范布局与编解码要点

- **Protective MBR（LBA 0）**：偏移 510 的 `0x55AA` 签名；偏移 446 的首个分区记录
  OS 类型 `0xEE`，起始 LBA = 1，覆盖扇区数取 `min(总扇区-1, 0xFFFFFFFF)`，
  大盘使用 `0xFFFFFFFF` 封顶。
- **GPT Header（LBA 1 主 / 末 LBA 备，92 字节）**：`EFI PART` 魔数、修订 `1.0`、
  `HeaderSize=92`；Header CRC32 在 CRC 字段置零时按 92 字节计算（IEEE 802.3 多项式，
  与 zlib/UEFI 一致，`"123456789"` → `0xCBF43926`）；`MyLBA/AlternateLBA/
  FirstUsableLBA/LastUsableLBA`、`DiskGUID`、`PartitionEntryLBA`、
  `NumberOfPartitionEntries`（≥128）、`SizeOfPartitionEntry`（≥128 且为 2 的幂）、
  `PartitionEntryArrayCRC32`。
- **分区项（默认每条 128 字节）**：类型 GUID / 唯一 GUID、起始/结束 LBA（闭区间）、
  64 位属性位（bit0 必需、bit1 无 Block IO、bit2 Legacy BIOS 可启动；
  Microsoft 类型专属 bit60/62/63 等常量）、偏移 56 起 72 字节 UTF-16LE 名称
  （最多 35 个 UTF-16 码元 + NUL，支持代理对与中文）。
- **GUID 混合字节序**：线格式中 Data1（u32）、Data2（u16）、Data3（u16）为小端，
  Data4 为 8 字节按显示顺序；`Guid::parse/toString` 处理标准字符串、`{...}`、
  `urn:uuid:` 前缀与大小写；内置 EFI System、Microsoft Basic/Reserved/Recovery、
  Linux FS/Swap/LVM/RAID 等常用类型常量与名称。

## 校验与双表自愈

`GptDisk::load` 对主表（LBA 1）、新末尾 LBA 的备表、以及主表 `AlternateLBA`
指向的旧备表（扩容残留位置）分别探测，每项检查：

- Header 魔数/修订/长度、Header CRC32（置零重算）；
- `MyLBA` 与实际所在 LBA 自指一致；
- 头参数合法性（条目数、条目大小幂等约束、数组不越界、几何 ordering）；
- Partition Entry Array 全量 CRC32；
- 有效分区区间满足 `FirstUsableLBA <= first <= last <= LastUsableLBA` 且两两不重叠。

恢复决策：

1. 主/备均有效、字节一致且交叉指针规范 → 直接采用，不写盘（仅在 MBR 失效时重写 MBR）。
2. 仅一侧完好 → 以完好侧原始条目数组**逐字节无损**重建另一侧（主坏→备重建主；备坏→主重建备）。
3. 扩容导致备表不在新末尾 → 从主表或旧备表迁移备表到新 `Last LBA`，按
   `LastUsableLBA = 新LastLBA - 条目数组扇区数 - 1` 扩展可用区间，并同步更新主头几何。
4. 两侧均 CRC 有效但内容分叉（本库提交协议下备表为更新代）→ 以规范位置的备表为准
   对账重建主表。
5. 两侧均不可用（含双表语义同时非法）→ 抛出 `GptError`，不做臆造恢复。

所有修复按崩溃安全顺序落盘：**MBR → 备条目数组 → 备 Header → 主条目数组 → 主 Header**
（分区提交 `GptDisk::commit` 同样是备表先于主表，且每个 Header 在其条目数组之后写入，
保证 Header CRC 有效时其数组已耐久）。修复后重新探测双表确认，失败则抛错。
`LoadReport` 暴露修复前各 CRC/自指/语义状态、问题列表与 `RepairAction` 序列。

## 分区操作

- `addPartition(PartitionRequest)`：支持自动对齐分配（默认 1 MiB，可设任意扇区整数倍
  粒度或 0=扇区粒度）与显式 `[startLba,endLba]` / `sizeBytes`；写入前做越界、重叠、
  表满、名称长度、GUID 合法性校验，失败不改动已提交表。
- `removePartition(index)`、`updatePartition(index, request)`、`renamePartition`、
  `setPartitionAttributes`、`resizePartition`；每次变更立即按备→主顺序提交。
- 相邻区间允许（`end+1 == next.start` 不算重叠）；分配器在首个可用间隙、分区间隙、
  末尾间隙中寻找满足对齐与容量的最早位置。

## 测试覆盖（`tests/test_gpt.cpp`）

- CRC32 标准向量、GUID 混合字节序线格式精确字节与解析错误、UTF-16LE 中文/代理对/长度边界；
- Protective MBR 512 与 `0xFFFFFFFF` 封顶编解码、92 字节 Header 字段偏移与 CRC 置零重算；
- 512B/4096B 建盘几何与主/备原始 CRC、数组一致性、重载健康；
- 增删改、1 MiB 对齐落点、中文名与属性持久化、128 槽表满；
- 重叠/越界/零 GUID/空请求/超大尺寸拦截；
- **位翻转矩阵**：512/4096 × 主头/主 CRC 字段/主条目数组/备头/备 CRC 字段/备条目数组
  共 12 个场景，断言自动修复、动作类型、分区无损、翻转字节被还原、二次加载干净；
- **在线扩容**：32 MiB→64 MiB（512 与 4096），断言备表重定位到新 Last LBA、
  `LastUsableLBA` 扩展、原分区不变、扩容后可继续加分区；
- 语义重叠表（CRC 合法但区间重叠）驱动单表修复；双表同时语义非法时拒绝加载；
- MBR 签名损坏修复；空设备/非法选项拒绝；
- **崩溃注入** `FaultDevice` 在 4 个提交写点后注入故障，验证任意崩溃窗口后重载均
  收敛到一致双表（旧态回滚或新态由备表对账）；
- `FileBlockDevice` 真实文件往返（含中文名称）；
- `tests/cli_smoke.sh` 经 CTest 验证 CLI 建盘/加分区/注错自愈/4K。

生成的镜像已用系统 `gdisk`/`fdisk` 交叉验证：保护性 MBR、GPT 识别、DiskGUID、
分区类型代码（EF00/0700 等）、中文分区名与几何均被正确解析。
