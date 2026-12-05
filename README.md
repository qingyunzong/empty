# fat32core — 嵌入式 C++17 FAT32/VFAT 读写与修复核心库

仅依赖 C++17 标准库的 FAT32 + VFAT(LFN) 镜像读写、长文件名编解码与一致性
校验/修复库，面向 UEFI ESP、工业存储卡等掉电易损场景。编译选项固定为
`-Wall -Wextra -Wconversion -Werror`，无任何第三方依赖。

## 目录结构

```
include/fat32/lfn.hpp    LFN 槽位编解码、8.3 短名生成、UTF-8/UTF-16 转换
include/fat32/fat32.hpp   BPB/FSInfo/FAT/目录/文件 API 与修复引擎接口
src/lfn.cpp               校验和、短名碰撞算法、LFN 逆序槽位编码/解码
src/fat32.cpp             小端 BPB/FSInfo、双 FAT、目录槽位、路径与文件 IO
src/repair.cpp            一致性检查与修复引擎
tests/test_fat32.cpp      16 个测试 / 340+ 断言（微型注册式框架，无依赖）
app/fat32_cli.cpp         命令行工具：format/info/ls/cat/mkdir/write/rm/rename/repair
CMakeLists.txt            静态库 fat32core、测试 fat32_tests、CLI fat32_cli
```

## 构建与测试

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
# 或直接运行：./build/fat32_tests
```

也可绕过 CMake 直接编译：

```bash
g++ -std=c++17 -O2 -Wall -Wextra -Wconversion -Werror \
    -Iinclude src/lfn.cpp src/fat32.cpp src/repair.cpp \
    tests/test_fat32.cpp -o fat32_tests
```

## 核心能力

- **BPB/FSInfo 严格小端编解码**：BPB 全部字段、`0xAA55` 引导签名、备份引导扇区；
  FSInfo 的 `0x41615252` 引导签名、`0x61417272` 结构签名、`0xAA55` 尾签名、
  空闲簇计数与下一空闲提示。
- **双 FAT32 表**：所有链路值只使用低 28 位；`fatWrite()` 采用读-改-写，
  保留条目高 4 位；精确识别 `0x0FFFFFF8..0x0FFFFFFF` 结束标记与
  `0x0FFFFFF7` 坏簇标记；`fatSyncMirrors()` 以 FAT0 为准重同步其余副本。
- **VFAT 长短名配对**：
  - 短名按 VFAT 规则规范化（非法字符剔除、大写、基名 ≤8、扩展名 ≤3）；
  - 不满足 8.3 或存在目录内碰撞时生成 `<前缀>~<n>` 数值尾缀
    （`VERYLO~1.TXT`、`LFN~2.TXT` …），并按尾缀位数正确截断前缀；
  - 短名 11 字节 8 位右旋累加校验和；
  - LFN 槽位每槽 13 个 UTF-16LE 单元，按逻辑序号 1..N 编码、物理逆序写入，
    最高序号槽置 `0x40`；支持 BMP 外字符的代理对。
  - 删除/重命名将组内全部 LFN 槽与短槽首字节置 `0xE5`（FAT 标准删除标记，
    保证后续目录项仍可被扫描）；重命名先写新组再清旧组。
- **修复引擎 `fat32::checkAndRepair()`**：
  - 自环/断链簇链：在首个重复簇处截断并把文件大小修正为前缀字节数；
  - 交叉链接：按目录遍历顺序保留最早属主，其余共享链整体复制到全新簇
    （复制分离，当前可达内容无损）并重写目录项首簇；
  - 孤儿已分配链：`OrphanPolicy::Reclaim` 回收为空闲，或
    `OrphanPolicy::LostDir` 转入 `/LOST.DIR/FILEnnnn.CHK`（复用原链）；
  - LFN 校验和不匹配：按短名重算并回写全部槽位校验字节；
    序号残缺/结构非法或无短名配对的孤立 LFN 运行置 `0xE5` 清除；
  - 最后重同步双 FAT 并按扫描结果重算 FSInfo；返回带动作清单的 `RepairReport`。

## 快速使用

```cpp
#include "fat32/fat32.hpp"

using namespace fat32;

FatImage img = FatImage::format(4096 /*sectors*/, 512, 1 /*spc*/, 32 /*reserved*/);
img.createDirectory("/嵌入式引导");
img.writeFile("/嵌入式引导/很长的文件名_2026报告.txt", std::vector<uint8_t>{...});

for (const DirEntry& e : img.listDirectory("/嵌入式引导")) {
    // e.name 为 UTF-8 长名（含 Unicode），e.shortName 为生成的 8.3 别名
}

RepairReport report = checkAndRepair(img, RepairOptions{OrphanPolicy::LostDir});
img.saveFile("card.img");
```

镜像也可 `FatImage::openFile()` / `fromBytes()` 载入，或直接通过
`imageBytes()` 做底层扇区/表项故障注入。

## 命令行

```bash
fat32_cli format  card.img [sectors]
fat32_cli info    card.img
fat32_cli ls      card.img [path]
fat32_cli cat     card.img <fat-path>
fat32_cli mkdir   card.img <path>
fat32_cli write   card.img <fat-path> <host-file>
fat32_cli rm      card.img <path>
fat32_cli rename  card.img <old> <new>
fat32_cli repair  card.img [--lost-dir|--reclaim]   # 就地写回
```

## 测试覆盖

`tests/test_fat32.cpp` 覆盖任务要求的全部关键场景：

- BPB/FSInfo/双 FAT 布局与签名、几何派生；
- LFN 校验和已知向量、1/13/200 字符与 emoji 代理对编解码往返；
- 长 Unicode 与同前缀文件名碰撞生成 `~1/~2/~3` 短名、嵌套 Unicode 路径；
- 文件/目录生命周期、重命名槽位清除、覆写不泄漏簇、目录链跨簇扩展；
- 注入 LFN 校验和损坏并修复、孤立残缺 LFN 槽清除；
- 交叉链接复制分离（LostDir 与 Reclaim 两种策略）与环路截断+尺寸修正的
  无损断言；
- 双 FAT 分歧 + FSInfo 陈旧修复及二次运行幂等；
- FAT 条目高 4 保留位在 RMW、镜像同步、存盘重载与修复过程中的保持；
- 镜像存盘/重载 Unicode 树往返。

测试同时在 `-fsanitize=address,undefined` 下运行无报告。
