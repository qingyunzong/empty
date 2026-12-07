#pragma once

#include "gv/gv.hpp"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace gvtest {

struct TestCase {
  std::string name;
  std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
  static std::vector<TestCase> cases;
  return cases;
}

inline int add_case(const char* name, std::function<void()> fn) {
  registry().push_back(TestCase{name ? name : "<unnamed>", std::move(fn)});
  return 0;
}

struct CheckFailure : std::exception {
  std::string message;
  explicit CheckFailure(std::string m) : message(std::move(m)) {}
  const char* what() const noexcept override { return message.c_str(); }
};

inline void fail_check(const char* expression, const char* file, int line,
                       const std::string& detail) {
  std::ostringstream oss;
  oss << file << ':' << line << ": check failed: " << expression;
  if (!detail.empty()) oss << " (" << detail << ')';
  throw CheckFailure(oss.str());
}

inline std::string value_to_string(const std::string& s) {
  return "\"" + s + "\"";
}

// Parse a hex string such as "61 00 09" or "610009" into bytes.
inline std::vector<std::uint8_t> unhex(const std::string& text) {
  std::vector<std::uint8_t> out;
  int hi = -1;
  for (char c : text) {
    int nibble = -1;
    if (c >= '0' && c <= '9') nibble = c - '0';
    else if (c >= 'a' && c <= 'f') nibble = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') nibble = c - 'A' + 10;
    else if (c == ' ' || c == '\t' || c == '\n' || c == ',' || c == '{' ||
             c == '}' || c == '[' || c == ']') {
      continue;
    }
    if (nibble < 0) continue;
    if (hi < 0) {
      hi = nibble;
    } else {
      out.push_back(static_cast<std::uint8_t>((hi << 4) | nibble));
      hi = -1;
    }
  }
  return out;
}

inline std::string hex(const std::vector<std::uint8_t>& bytes) {
  return gv::to_hex(gv::ByteSpan(bytes));
}

inline gv::Type must_parse(std::string_view signature) {
  gv::ParseResult result = gv::parse_type(signature);
  if (!result.ok) {
    throw CheckFailure("parse failed for '" + std::string(signature) +
                       "': " + result.error);
  }
  return std::move(result.type);
}

// Pack + strict-validate + materialize a round trip, asserting all stages.
inline gv::Value round_trip(const std::string& signature, const gv::Value& value,
                            const gv::ValidateOptions& options = {}) {
  gv::PackResult packed = gv::pack_signature(signature, value);
  if (!packed.ok) {
    throw gvtest::CheckFailure("pack failed for " + signature + ": " +
                               packed.error);
  }
  gv::ParseResult type = gv::parse_type(signature);
  gv::ValidationReport report =
      gv::validate(gv::ByteSpan(packed.bytes), type.type, options);
  if (!report.ok) {
    throw gvtest::CheckFailure("validation failed for " + signature + " [" +
                               gv::error_code_name(report.code) + "]: " +
                               report.message + " (bytes " +
                               gv::to_hex(packed.bytes) + ")");
  }
  gv::DecodeResult decoded =
      gv::decode_value(gv::ByteSpan(packed.bytes), type.type, options);
  if (!decoded.ok) {
    throw gvtest::CheckFailure("decode failed for " + signature + ": " +
                               decoded.message);
  }
  return std::move(decoded.value);
}

inline void expect_valid(const std::vector<std::uint8_t>& bytes,
                         const std::string& signature,
                         const gv::ValidateOptions& options = {}) {
  gv::ParseResult type = gv::parse_type(signature);
  if (!type.ok) throw gvtest::CheckFailure("bad test signature " + signature);
  gv::ValidationReport report =
      gv::validate(gv::ByteSpan(bytes), type.type, options);
  if (!report.ok) {
    throw gvtest::CheckFailure(
        "expected valid " + signature + " but got " +
        gv::error_code_name(report.code) + ": " + report.message +
        " (bytes " + gv::to_hex(bytes) + ")");
  }
}

inline gv::ValidationReport expect_invalid(
    const std::vector<std::uint8_t>& bytes, const std::string& signature,
    gv::ErrorCode expected = gv::ErrorCode::Ok,
    const gv::ValidateOptions& options = {}) {
  gv::ParseResult type = gv::parse_type(signature);
  if (!type.ok) throw gvtest::CheckFailure("bad test signature " + signature);
  gv::ValidationReport report =
      gv::validate(gv::ByteSpan(bytes), type.type, options);
  if (report.ok) {
    throw gvtest::CheckFailure(
        "expected rejection of " + signature + " payload " +
        gv::to_hex(bytes) + " but it validated");
  }
  if (expected != gv::ErrorCode::Ok && report.code != expected) {
    throw gvtest::CheckFailure(
        "expected error " + std::string(gv::error_code_name(expected)) +
        " but got " + gv::error_code_name(report.code) + ": " + report.message);
  }
  return report;
}

inline gv::ValidationReport expect_invalid_span(
    const gv::ByteSpan& span, const std::string& signature,
    gv::ErrorCode expected = gv::ErrorCode::Ok,
    const gv::ValidateOptions& options = {}) {
  gv::ParseResult type = gv::parse_type(signature);
  if (!type.ok) throw gvtest::CheckFailure("bad test signature " + signature);
  gv::ValidationReport report = gv::validate(span, type.type, options);
  if (report.ok) {
    throw gvtest::CheckFailure("expected rejection of span for " + signature);
  }
  if (expected != gv::ErrorCode::Ok && report.code != expected) {
    throw gvtest::CheckFailure(
        "expected error " + std::string(gv::error_code_name(expected)) +
        " but got " + gv::error_code_name(report.code) + ": " + report.message);
  }
  return report;
}

}  // namespace gvtest

#define GV_CONCAT_(a, b) a##b
#define GV_CONCAT(a, b) GV_CONCAT_(a, b)

#define GV_CHECK(cond)                                                            \
  do {                                                                           \
    if (!(cond)) {                                                               \
      ::gvtest::fail_check(#cond, __FILE__, __LINE__, "");                       \
    }                                                                            \
  } while (0)

#define GV_CHECK_MSG(cond, msg)                                                  \
  do {                                                                           \
    if (!(cond)) {                                                               \
      ::gvtest::fail_check(#cond, __FILE__, __LINE__, (msg));                   \
    }                                                                            \
  } while (0)

#define GV_CHECK_EQ(a, b)                                                        \
  do {                                                                           \
    auto gv_lhs_ = (a);                                                          \
    auto gv_rhs_ = (b);                                                          \
    if (!(gv_lhs_ == gv_rhs_)) {                                                 \
      std::ostringstream gv_oss_;                                                \
      gv_oss_ << #a " == " #b " failed";                                        \
      ::gvtest::fail_check(#a " == " #b, __FILE__, __LINE__, gv_oss_.str());     \
    }                                                                            \
  } while (0)

#define GV_CHECK_NE(a, b)                                                        \
  do {                                                                           \
    auto gv_lhs_ = (a);                                                          \
    auto gv_rhs_ = (b);                                                          \
    if (gv_lhs_ == gv_rhs_) {                                                    \
      ::gvtest::fail_check(#a " != " #b, __FILE__, __LINE__, "values equal");    \
    }                                                                            \
  } while (0)

#define GV_CHECK_THROW(expr, exception_type)                                     \
  do {                                                                           \
    bool gv_threw_ = false;                                                      \
    try {                                                                        \
      (void)(expr);                                                             \
    } catch (const exception_type&) {                                            \
      gv_threw_ = true;                                                         \
    } catch (...) {                                                              \
      ::gvtest::fail_check(#expr " throws " #exception_type, __FILE__,          \
                           __LINE__, "threw a different exception");             \
    }                                                                            \
    if (!gv_threw_) {                                                            \
      ::gvtest::fail_check(#expr " throws " #exception_type, __FILE__,          \
                           __LINE__, "no exception");                            \
    }                                                                            \
  } while (0)

// Register a test function.  Usage:
//   TEST_CASE("parser.scalars") { ...checks... }
#define TEST_CASE(NAME)                                                          \
  static void GV_CONCAT(gv_case_fn_, __LINE__)();                                \
  namespace {                                                                    \
  struct GV_CONCAT(GvCaseReg_, __LINE__) {                                       \
    GV_CONCAT(GvCaseReg_, __LINE__)() {                                         \
      ::gvtest::add_case(NAME, &GV_CONCAT(gv_case_fn_, __LINE__));               \
    }                                                                            \
  } GV_CONCAT(gv_case_reg_, __LINE__);                                           \
  }                                                                              \
  static void GV_CONCAT(gv_case_fn_, __LINE__)()
