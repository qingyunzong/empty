#pragma once

#include <span>

#include "boxstream/checked.hpp"
#include "boxstream/reader.hpp"
#include "boxstream/types.hpp"

namespace boxstream {

// 内置 ISO BMFF 常见容器类型表。返回的 extra_header 是该容器箱头之后、
// 第一个子箱之前的固定字段长度：
//   meta: version(1)+flags(3) = 4
//   stsd: version(1)+flags(3)+entry_count(4) = 8
// 其余纯容器无附加头。未登记类型默认按叶箱跳过；调用方可通过
// ParseOptions::resolve_container 注入自定义分类（例如测试中的随机容器
// 标签或私有扩展容器）。
[[nodiscard]] ContainerSpec default_resolve_container(FourCC type, void* user_data) noexcept;

// 迭代式（显式栈、无递归）解析引擎。
//
// 不变量（由实现强制，任何畸形输入都不能破坏）：
//   1. 游标绝对位置单调不减，每次跳转长度均来自经过溢出检查的声明值；
//   2. 每个箱的 [offset, end) 必须落在其直接父容器的子区域内，根箱落在
//      reader 逻辑流 [0, total_size) 内；
//   3. 嵌套栈深度 <= Limits::max_depth，箱数与累计配额均有上限；
//   4. 解析过程只持有 O(max_depth) 的栈帧与调用方提供的 observer，
//      不会按箱数/载荷大小分配内存，因此不存在栈溢出或内存耗尽路径。
//
// 成功返回 report.error.code == Ok 且 completed == true；失败时 report
// 携带首个拒绝点的错误码与偏移。该函数不抛异常（noexcept 由实现保证
// 内部不向越界/算术陷阱让步；调用方仍应保证 reader 实现的 noexcept 契约）。
[[nodiscard]] ParseReport parse_stream(IByteReader& reader, const ParseOptions& options) noexcept;

// 便捷入口：解析单个连续缓冲。
[[nodiscard]] ParseReport parse_buffer(std::span<const std::byte> data,
                                       const ParseOptions& options) noexcept;

// 便捷入口：解析任意切分的缓冲区链（跨边界读取由 ChunkSpanReader 完成）。
[[nodiscard]] ParseReport parse_chunks(
    std::span<const std::span<const std::byte>> chunks,
    const ParseOptions& options) noexcept;

}  // namespace boxstream
