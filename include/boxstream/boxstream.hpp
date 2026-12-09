#pragma once

// boxstream: 可嵌入的 C++20 迭代式 ISO BMFF 分层盒结构解析库。
//
// 典型用法：
//
//   #include <boxstream/boxstream.hpp>
//
//   boxstream::ParseOptions opts;
//   opts.limits.max_depth = 32;
//   boxstream::CountingObserver observer; // 可选
//   opts.observer = &observer;
//
//   boxstream::ChunkSpanReader reader(chunks); // chunks 为任意边界切分
//   auto report = boxstream::parse_stream(reader, opts);
//   if (!report.ok()) {
//     log(report.error.offset, boxstream::to_string(report.error.code));
//   }
//
// 设计要点见 include/boxstream/parser.hpp 与 README.md。

#include "boxstream/checked.hpp"
#include "boxstream/error.hpp"
#include "boxstream/parser.hpp"
#include "boxstream/reader.hpp"
#include "boxstream/types.hpp"
