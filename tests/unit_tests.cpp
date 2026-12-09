// 确定性单元测试：合法嵌套树、任意切点跨块读取、整数回绕/越界/深度/配额
// 等攻击向量，以及读取器原语与观察者中止。

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "box_builder.hpp"

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                                  \
  do {                                                                               \
    ++g_checks;                                                                      \
    if (!(cond)) {                                                                   \
      ++g_failures;                                                                 \
      std::fprintf(stderr, "  CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond);\
    }                                                                                \
  } while (0)

#define RUN_TEST(fn)                                                                 \
  do {                                                                               \
    const int before = g_failures;                                                   \
    std::printf("[ RUN  ] %s\n", #fn);                                               \
    fn();                                                                            \
    if (g_failures == before) {                                                      \
      std::printf("[  OK  ] %s\n", #fn);                                            \
    } else {                                                                         \
      std::printf("[ FAIL ] %s (%d failure(s) so far)\n", #fn,                      \
                   g_failures - before);                                             \
    }                                                                                \
  } while (0)

using namespace boxtest;
using boxstream::ErrorCode;

void print_error(const boxstream::ParseReport& report) {
  std::fprintf(stderr, "    unexpected error: code=%s(%d) offset=%llu depth=%u\n",
               boxstream::to_string(report.error.code),
               static_cast<int>(report.error.code),
               static_cast<unsigned long long>(report.error.offset),
               report.error.depth);
}

// 构造一棵覆盖内置容器表与 meta/stsd/dref 附加头的合法嵌套树。
Bytes build_valid_tree() {
  Bytes mvhd = make_leaf("mvhd", 100);
  Bytes tkhd = make_leaf("tkhd", 80);
  Bytes mdhd = make_leaf("mdhd", 32);
  Bytes hdlr = make_leaf("hdlr", 24);
  Bytes vmhd = make_leaf("vmhd", 12);
  Bytes url_entry = make_box("url ", Bytes(12, static_cast<std::byte>(0)));
  Bytes dref = make_container("dref", {url_entry}, 8);
  Bytes dinf = make_container("dinf", {dref});

  Bytes stts = make_leaf("stts", 16);
  Bytes stsc = make_leaf("stsc", 20);
  Bytes stsz = make_leaf("stsz", 24);
  Bytes stco = make_leaf("stco", 16);

  Bytes avcC = make_leaf("avcC", 32);
  Bytes avc1_payload(78, static_cast<std::byte>(0));
  Bytes avc1 = make_box("avc1", concat({avc1_payload, avcC}));
  Bytes stsd = make_container("stsd", {avc1}, 8);

  Bytes stbl = make_container("stbl", {stsd, stts, stsc, stsz, stco});
  Bytes minf = make_container("minf", {vmhd, dinf, stbl});
  Bytes mdia = make_container("mdia", {mdhd, hdlr, minf});
  Bytes trak = make_container("trak", {tkhd, mdia});
  Bytes moov = make_container("moov", {trak});
  Bytes udta = make_container("udta", {make_leaf("name", 40)});
  Bytes free_box = make_leaf("free", 16);

  return concat({moov, udta, free_box});
}

void test_valid_nested_tree() {
  const Bytes root = build_valid_tree();
  CountingObserver observer;
  boxstream::ParseOptions options;
  options.observer = &observer;

  boxstream::ParseReport report = boxstream::parse_buffer(root, options);
  if (!report.ok()) {
    print_error(report);
  }
  CHECK(report.ok());
  CHECK(report.completed);
  CHECK(report.boxes_seen == observer.enters);
  CHECK(observer.exits == observer.enters);
  CHECK(report.bytes_consumed == root.size());
  CHECK(report.max_depth_reached == 7);

  const boxstream::BoxInfo* stsd = nullptr;
  const boxstream::BoxInfo* moov = nullptr;
  const boxstream::BoxInfo* dref = nullptr;
  for (const auto& info : observer.boxes) {
    if (info.type == boxstream::FourCC("stsd")) stsd = &info;
    if (info.type == boxstream::FourCC("moov")) moov = &info;
    if (info.type == boxstream::FourCC("dref")) dref = &info;
  }
  CHECK(stsd != nullptr);
  CHECK(moov != nullptr);
  CHECK(dref != nullptr);
  if (stsd != nullptr) {
    CHECK(stsd->depth == 6);
    CHECK(stsd->header_size == 8);
    CHECK(stsd->content_offset == stsd->payload_offset + 8);
    CHECK(stsd->end_offset == stsd->offset + stsd->declared_size);
    CHECK(stsd->is_container);
  }
  if (moov != nullptr) {
    CHECK(moov->offset == 0);
    CHECK(moov->depth == 1);
    CHECK(moov->end_offset == moov->declared_size);
  }
  if (dref != nullptr) {
    CHECK(dref->content_offset == dref->payload_offset + 8);
  }
}

void test_cross_boundary_splits() {
  const Bytes root = build_valid_tree();
  const std::uint64_t expected_count =
      boxstream::parse_buffer(root, boxstream::ParseOptions{}).boxes_seen;
  CHECK(expected_count > 10);

  // 穷举所有两段切分点：每个箱头/整数都必然在某个切分点被截断。
  for (std::size_t cut = 0; cut <= root.size(); ++cut) {
    auto chunks = split_two(root, cut);
    CountingObserver observer;
    boxstream::ParseOptions options;
    options.observer = &observer;
    boxstream::ParseReport report = boxstream::parse_chunks(chunks, options);
    if (!report.ok()) {
      std::fprintf(stderr, "    split at %zu failed: ", cut);
      print_error(report);
    }
    CHECK(report.ok());
    CHECK(report.boxes_seen == expected_count);
    CHECK(observer.exits == observer.enters);
  }

  // 每字节一个 chunk 的极端切块。
  auto byte_chunks = split_fixed(root, 1);
  CountingObserver byte_observer;
  boxstream::ParseOptions byte_options;
  byte_options.observer = &byte_observer;
  boxstream::ParseReport byte_report =
      boxstream::parse_chunks(byte_chunks, byte_options);
  if (!byte_report.ok()) print_error(byte_report);
  CHECK(byte_report.ok());
  CHECK(byte_report.boxes_seen == expected_count);
  CHECK(byte_observer.exits == byte_observer.enters);

  // 若干固定块大小。
  for (std::size_t block : {2UL, 3UL, 7UL, 13UL, 64UL, 257UL}) {
    auto chunks = split_fixed(root, block);
    boxstream::ParseReport report = boxstream::parse_chunks(
        chunks, boxstream::ParseOptions{});
    CHECK(report.ok());
    CHECK(report.boxes_seen == expected_count);
  }
}

// 用连续缓冲与逐字节切块两种方式解析攻击载荷，要求错误码一致。
void expect_rejected(const Bytes& blob, ErrorCode expected,
                     const boxstream::Limits& limits = boxstream::Limits{}) {
  boxstream::ParseOptions options;
  options.limits = limits;
  options.resolve_container = &test_resolve_container;

  boxstream::ParseReport contiguous = boxstream::parse_buffer(blob, options);
  if (contiguous.error.code != expected) {
    std::fprintf(stderr, "    contiguous: expected %s, got ",
                 boxstream::to_string(expected));
    print_error(contiguous);
  }
  CHECK(!contiguous.ok());
  CHECK(contiguous.error.code == expected);
  CHECK(contiguous.error.offset <= blob.size());

  auto chunks = split_fixed(blob, 1);
  boxstream::ParseReport chunked = boxstream::parse_chunks(chunks, options);
  if (chunked.error.code != expected) {
    std::fprintf(stderr, "    byte-chunked: expected %s, got ",
                 boxstream::to_string(expected));
    print_error(chunked);
  }
  CHECK(!chunked.ok());
  CHECK(chunked.error.code == expected);
}

void test_integer_overflow_attacks() {
  // 子箱位于偏移 8；largesize = 2^64-8 使 8 + largesize 恰好回绕。
  Bytes wrap_child = make_large_box("evil", UINT64_MAX - 7U);
  Bytes wrap_parent = make_container("cntr", {wrap_child});
  expect_rejected(wrap_parent, ErrorCode::IntegerOverflow);

  // largesize = UINT64_MAX：8 + 它回绕到 7。
  Bytes max_child = make_large_box("evil", UINT64_MAX);
  Bytes max_parent = make_container("cntr", {max_child});
  expect_rejected(max_parent, ErrorCode::IntegerOverflow);

  // 根级超大 u32 长度（含最高位，形似负 int32）超出 8 字节根边界。
  Bytes huge_u32 = make_raw_box(0x80000000U, "big!", {});
  expect_rejected(huge_u32, ErrorCode::BoxExceedsParent);

  // 0xFFFFFFF0 作为无符号长度同样越界。
  Bytes neg_like = make_raw_box(0xFFFFFFF0U, "neg!", {});
  expect_rejected(neg_like, ErrorCode::BoxExceedsParent);
}

void test_size_and_boundary_attacks() {
  expect_rejected(make_raw_box(4U, "tiny", {}), ErrorCode::InvalidBoxSize);
  expect_rejected(make_raw_box(7U, "tiny", {}), ErrorCode::InvalidBoxSize);
  expect_rejected(make_large_box("lg1", 15), ErrorCode::InvalidBoxSize);

  // 父容器仅 16 字节，子箱声明 100：声明结束位置超出父边界。
  Bytes over_child = make_raw_box(100U, "chld", {});
  Bytes over_parent = make_container("cntr", {over_child});
  expect_rejected(over_parent, ErrorCode::BoxExceedsParent);

  expect_rejected(Bytes(3, static_cast<std::byte>(0)),
                  ErrorCode::TruncatedHeader);
  expect_rejected(make_raw_box(1U, "lgx", {}), ErrorCode::TruncatedHeader);

  // 合法箱后残留 3 字节不足一个箱头。
  Bytes trailing = concat({make_leaf("free", 4),
                          Bytes(3, static_cast<std::byte>(0))});
  expect_rejected(trailing, ErrorCode::TruncatedHeader);
}

void test_zero_size_handling() {
  Bytes zero_root = make_raw_box(0U, "zbox", {});
  boxstream::ParseReport report = boxstream::parse_buffer(zero_root, {});
  CHECK(report.ok());
  CHECK(report.boxes_seen == 1);
  CHECK(report.bytes_consumed == 8);
  CHECK(report.error.code == ErrorCode::Ok);

  Bytes zero_child = make_raw_box(0U, "zbox", {});
  Bytes parent = make_container("cntr", {zero_child});
  boxstream::ParseOptions options;
  options.resolve_container = &test_resolve_container;
  boxstream::ParseReport nested = boxstream::parse_buffer(parent, options);
  if (!nested.ok()) print_error(nested);
  CHECK(nested.ok());
  CHECK(nested.boxes_seen == 2);
  CHECK(nested.max_depth_reached == 2);

  boxstream::Limits strict_limits;
  strict_limits.zero_size_extends_to_boundary = false;
  expect_rejected(zero_root, ErrorCode::InvalidBoxSize, strict_limits);
}

Bytes build_chain(std::size_t containers, const Bytes& innermost) {
  Bytes current = innermost;
  for (std::size_t i = 0; i < containers; ++i) {
    current = make_container("cntr", {current});
  }
  return current;
}

void test_depth_and_count_limits() {
  const Bytes chain = build_chain(12, make_leaf("leaf", 0));

  boxstream::Limits tight_depth;
  tight_depth.max_depth = 4;
  boxstream::ParseOptions tight_options;
  tight_options.limits = tight_depth;
  tight_options.resolve_container = &test_resolve_container;
  boxstream::ParseReport rejected =
      boxstream::parse_buffer(chain, tight_options);
  CHECK(!rejected.ok());
  CHECK(rejected.error.code == ErrorCode::DepthLimit);
  CHECK(rejected.error.depth == 5);

  boxstream::Limits deep_limits;
  deep_limits.max_depth = 64;
  deep_limits.max_box_count = 1000;
  boxstream::ParseOptions deep_options;
  deep_options.limits = deep_limits;
  deep_options.resolve_container = &test_resolve_container;
  boxstream::ParseReport deep = boxstream::parse_buffer(chain, deep_options);
  if (!deep.ok()) print_error(deep);
  CHECK(deep.ok());
  CHECK(deep.max_depth_reached == 13);  // 12 个 cntr + 1 个 leaf
  CHECK(deep.boxes_seen == 13);

  // 2000 层深度：迭代式解析必须成功且不依赖递归栈。
  const Bytes huge_chain = build_chain(2000, make_leaf("leaf", 0));
  boxstream::Limits huge_limits;
  huge_limits.max_depth = 4096;
  huge_limits.max_box_count = 10000;
  huge_limits.max_total_bytes = 1ULL << 20;
  boxstream::ParseOptions huge_options;
  huge_options.limits = huge_limits;
  huge_options.resolve_container = &test_resolve_container;
  boxstream::ParseReport huge =
      boxstream::parse_buffer(huge_chain, huge_options);
  if (!huge.ok()) print_error(huge);
  CHECK(huge.ok());
  CHECK(huge.max_depth_reached == 2001);

  // 箱数量配额。
  Bytes many_leaves;
  for (int i = 0; i < 50; ++i) {
    Bytes leaf = make_leaf("leaf", 0);
    many_leaves.insert(many_leaves.end(), leaf.begin(), leaf.end());
  }
  boxstream::Limits count_limits;
  count_limits.max_box_count = 10;
  expect_rejected(many_leaves, ErrorCode::BoxCountLimit, count_limits);

  // 总字节预算。
  Bytes big_box = make_leaf("free", 100);  // 总 108 字节
  boxstream::Limits byte_limits;
  byte_limits.max_total_bytes = 64;
  expect_rejected(big_box, ErrorCode::ByteQuotaExceeded, byte_limits);

  // 非法限额配置。
  boxstream::Limits bad_limits;
  bad_limits.max_depth = 0;
  boxstream::ParseOptions bad_options;
  bad_options.limits = bad_limits;
  CHECK(boxstream::parse_buffer(big_box, bad_options).error.code ==
        ErrorCode::InvalidArgument);
}

void test_reader_primitives() {
  Bytes data;
  append_u32_be(data, 0x01020304U);
  append_u64_be(data, 0x1122334455667788ULL);

  auto chunks = split_fixed(data, 1);
  boxstream::ChunkSpanReader reader(chunks);
  CHECK(reader.total_size() == data.size());
  CHECK(reader.position() == 0);

  std::array<std::byte, 4> u32_bytes{};
  CHECK(reader.read_exact(4, u32_bytes.data()));
  CHECK(boxstream::be_u32(reinterpret_cast<const unsigned char*>(u32_bytes.data())) ==
        0x01020304U);
  CHECK(reader.position() == 4);

  std::array<std::byte, 8> u64_bytes{};
  CHECK(reader.read_exact(8, u64_bytes.data()));
  CHECK(boxstream::be_u64(reinterpret_cast<const unsigned char*>(u64_bytes.data())) ==
        0x1122334455667788ULL);
  CHECK(reader.position() == 12);
  CHECK(reader.remaining() == 0);
  CHECK(!reader.read_exact(1, u32_bytes.data()));
  CHECK(reader.position() == 12);  // 失败不前进

  boxstream::ChunkSpanReader short_reader(std::span<const std::byte>(data.data(), 3));
  std::array<std::byte, 8> scratch{};
  CHECK(!short_reader.read_exact(8, scratch.data()));
  CHECK(short_reader.position() == 0);
  CHECK(short_reader.read_exact(3, scratch.data()));
  CHECK(short_reader.position() == 3);
  CHECK(!short_reader.skip(1));
  CHECK(short_reader.position() == 3);
  CHECK(short_reader.skip(0));
}

class AbortObserver final : public boxstream::IBoxObserver {
 public:
  bool on_box_enter(const boxstream::BoxInfo& box) noexcept override {
    return box.type != boxstream::FourCC("stop");
  }
};

void test_observer_abort_and_empty() {
  Bytes stream = concat({make_leaf("aaaa", 0), make_leaf("stop", 0),
                         make_leaf("bbbb", 0)});
  AbortObserver observer;
  boxstream::ParseOptions options;
  options.observer = &observer;
  boxstream::ParseReport report = boxstream::parse_buffer(stream, options);
  CHECK(!report.ok());
  CHECK(report.error.code == ErrorCode::ObserverAborted);
  CHECK(report.error.offset == 8);

  // 空流是合法的空解析结果。
  Bytes empty;
  boxstream::ParseReport empty_report =
      boxstream::parse_buffer(empty, boxstream::ParseOptions{});
  CHECK(empty_report.ok());
  CHECK(empty_report.boxes_seen == 0);
  CHECK(empty_report.completed);
}

}  // namespace

int main() {
  std::printf("boxstream unit tests\n");
  RUN_TEST(test_valid_nested_tree);
  RUN_TEST(test_cross_boundary_splits);
  RUN_TEST(test_integer_overflow_attacks);
  RUN_TEST(test_size_and_boundary_attacks);
  RUN_TEST(test_zero_size_handling);
  RUN_TEST(test_depth_and_count_limits);
  RUN_TEST(test_reader_primitives);
  RUN_TEST(test_observer_abort_and_empty);

  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
