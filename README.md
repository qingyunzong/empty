# Bochs Redolog 只读解析库

供虚拟化镜像巡检模块嵌入调用的 C++20 只读解析库，用于读取 Bochs Redolog
（`EDOLOG` 魔数）增量快照磁盘。库只做解析与读取，不做任何写回。

## 目标与保证

- 严密校验通用头几何不变量：魔数、版本、grain、extent 大小、头长度，以及
  capacity / catalog / bitmap / extent 数量之间的相互一致性。
- 所有几何乘法与加法均做 64 位溢出检查，杜绝位图尺寸回绕、catalog 尺寸回绕
  导致的地址错乱。
- 目录项逐条校验：必须落在数据区内、整个 2 MiB extent 完全处于文件范围内；
  再以排序区间方式证明任意两个目录项不重叠，杜绝同一物理偏移的双别名映射。
- 截断的尾块 / 元数据区在 `open` 阶段即被拒收，不产生悬空映射。
- 读取全程使用 `pread`，不修改文件描述符偏移，天然支持多线程并发读取；
  每个读取调用仅使用栈上 512 字节位图缓冲，读路径零堆分配。
- 额外工作内存有硬上限：catalog 缓冲最多 8 MiB，别名区间向量至多再 8 MiB，
  合计严格小于 16 MiB；超出上限的镜像以 `NoMemory` 快速拒收。
- 损坏镜像在读取 header 与 catalog 后立即判定，常规镜像打开为亚毫秒级。

## 公共接口

头文件 `include/redolog/redolog.h`，命名空间 `redolog`：

- `Image::open_path(path, &err)`：以 `O_RDONLY | O_CLOEXEC` 打开并完成全部校验。
- `Image::open_fd(fd, &err)`：包装已打开的只读描述符（转移所有权）。
- `read(byte_offset, dst, byte_count)`：读取虚拟磁盘字节，未写扇区返回零。
- `sector_allocated(sector, &allocated)`：查询某 512 字节扇区是否有数据支撑。
- `info()`：返回容量、extent 数、catalog/bitmap 几何、文件大小等信息。
- 错误以 `Error` 枚举返回，`error_message()` 提供可读说明；库不抛异常
  （内存不足返回错误码）。

## 布局约定

```
header(1024B) | catalog(8B/extent, 向上填充到扇区) | bitmap(1 扇区/extent) | data extents(2MiB)
```

所有多字节字段为小端，库通过 `memcpy` 取值，不依赖结构体内存布局或宿主字节序。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

测试包含：合规镜像读取与零洞回填、头部/几何/位图回绕/别名/截断等拒收用例、
8 线程并发随机读、稀疏大镜像快速打开、16 MiB 内存上限以及 300 轮随机变异
fuzz。已在 `-fsanitize=address,undefined` 与 `-fsanitize=thread` 下通过。
