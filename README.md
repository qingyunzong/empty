# diraudit

可嵌入的 C++20 头文件库，用于在后段解码器接触外部提交的紧凑二进制资源目录之前完成前置审计：

- **目录标签严格单调审核**：四字节表标签必须严格升序（重复标签一并拒绝），支持二分查找。
- **区间不相交碰撞检查**：按物理偏移排序后验证所有 `[offset, offset+length)` 载荷区间两两不相交。
- **回绕安全边界核验**：`num_tables * 记录大小` 与 `offset + length` 全部在 64 位域内计算，加法永不回绕越过载荷边界。
- **增量分段校验和**：CRC-32 可按任意分段增量喂入，末尾按 4 字节零填充对齐后比对目录中存储的校验和。

库不拷贝被审计缓冲区、不抛出异常，所有失败通过 `diraudit::AuditStatus` 即时上报。

## 二进制布局（大端）

```
[0,4)  magic（默认 "VCO1"）
[4,8)  num_tables (u32)
[8,.)  num_tables 条记录，每条 16 字节：
         tag[4] | checksum u32 | offset u32 | length u32
```

## 用法

```cpp
#include <diraudit/diraudit.hpp>

diraudit::AuditStatus st;
auto dir = diraudit::Directory::audit(bytes, st);
if (!dir) { /* st.code / st.record_index 指明拒绝原因 */ }
else if (auto* rec = dir->find("GLYF")) {
  auto payload = dir->payload(*rec);   // 边界已被审计证明
}
```

## 构建与测试（ASan + UBSan）

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

测试包含畸形用例（乱序/重复标签、区间交叉、偏移回绕、越界区间、校验和不符、截断头）与随机模糊，全部在 `-fsanitize=address,undefined -fno-sanitize-recover=all` 下运行。
