#include "webpguard/webp_guard.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "riff_builder.hpp"

namespace {

using webpguard::ParseError;
using webpguard::ParseOptions;
using webpguard::ParseResult;
using webpguard::parse_webp;
namespace t = webpguard::test;

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const char* message) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}

ParseResult scan(const std::vector<std::uint8_t>& bytes,
                 const ParseOptions& options = {}) {
    return parse_webp(bytes.data(), bytes.size(), options);
}

std::vector<std::uint8_t> simple_lossy(std::uint16_t width = 16,
                                       std::uint16_t height = 8) {
    std::vector<std::uint8_t> chunks = t::chunk("VP8 ", t::vp8_body(width, height));
    return t::riff_wrap(chunks);
}

std::vector<std::uint8_t> simple_lossless(std::uint32_t width = 16,
                                          std::uint32_t height = 8) {
    std::vector<std::uint8_t> chunks = t::chunk("VP8L", t::vp8l_body(width, height));
    return t::riff_wrap(chunks);
}

std::vector<std::uint8_t> animated_sample(std::uint32_t canvas_width = 100,
                                          std::uint32_t canvas_height = 50) {
    std::vector<std::uint8_t> chunks;
    auto vp8x = t::chunk("VP8X", t::vp8x_body(0x02, canvas_width, canvas_height));
    auto anim = t::chunk("ANIM", t::anim_body(0x00112233u, 3));
    auto frame_payload = t::vp8_body(50, 50);
    auto frame =
        t::chunk("ANMF", t::anmf_body(0, 0, 50, 50, 10, 0, frame_payload));
    chunks.insert(chunks.end(), vp8x.begin(), vp8x.end());
    chunks.insert(chunks.end(), anim.begin(), anim.end());
    chunks.insert(chunks.end(), frame.begin(), frame.end());
    return t::riff_wrap(chunks);
}

void test_valid_samples() {
    ParseResult lossy = scan(simple_lossy());
    check(static_cast<bool>(lossy), "simple lossy parses");
    check(lossy.metadata.canvas_width == 16 && lossy.metadata.canvas_height == 8,
          "lossy canvas dimensions");
    check(lossy.metadata.has_lossy_bitstream, "lossy bitstream flag");

    ParseResult lossless = scan(simple_lossless(32, 24));
    check(static_cast<bool>(lossless), "simple lossless parses");
    check(lossless.metadata.canvas_width == 32 && lossless.metadata.canvas_height == 24,
          "lossless canvas dimensions");

    ParseResult anim = scan(animated_sample());
    check(static_cast<bool>(anim), "animated sample parses");
    check(anim.metadata.is_animated, "animated flag");
    check(anim.metadata.frame_count == 1, "single frame counted");
    check(anim.metadata.loop_count == 3, "loop count extracted");
    check(anim.metadata.background_color == 0x00112233u, "background color extracted");
}

void test_empty_and_truncation() {
    check(scan({}).error == ParseError::kEmptyInput, "empty input rejected");

    std::vector<std::uint8_t> short_header = {'R', 'I', 'F'};
    check(scan(short_header).error == ParseError::kTruncatedRiffHeader,
          "short RIFF header rejected");

    std::vector<std::uint8_t> bad_magic = simple_lossy();
    bad_magic[0] = 'X';
    check(scan(bad_magic).error == ParseError::kInvalidRiffSignature,
          "bad RIFF magic rejected");

    std::vector<std::uint8_t> bad_form = simple_lossy();
    bad_form[8] = 'X';
    check(scan(bad_form).error == ParseError::kInvalidRiffFormType,
          "bad form type rejected");

    std::vector<std::uint8_t> truncated = simple_lossy();
    truncated.pop_back();
    check(scan(truncated).error == ParseError::kRiffDeclaredTruncated,
          "truncated container rejected");

    ParseOptions relaxed;
    relaxed.reject_declared_truncation = false;
    check(scan(truncated, relaxed).error != ParseError::kOk,
          "truncated chunk still rejected without envelope error");
}

void test_chunk_boundaries() {
    std::vector<std::uint8_t> oversize = simple_lossy();
    oversize[16] = static_cast<std::uint8_t>(0xffu);
    oversize[17] = static_cast<std::uint8_t>(0xffu);
    check(scan(oversize).error == ParseError::kChunkBodyOutOfBounds,
          "chunk body exceeding RIFF rejected");

    std::vector<std::uint8_t> missing_pad;
    auto odd_body = t::vp8_body(10, 10);
    odd_body.pop_back();
    missing_pad = t::riff_wrap(t::chunk("VP8 ", odd_body, true));
    check(scan(missing_pad).error == ParseError::kMissingChunkPadding,
          "odd-length chunk without padding rejected");

    std::vector<std::uint8_t> odd_with_pad =
        t::riff_wrap(t::chunk("VP8 ", odd_body, false));
    check(static_cast<bool>(scan(odd_with_pad)), "odd-length chunk with padding accepted");

    std::vector<std::uint8_t> header_clip = simple_lossy();
    header_clip.resize(13);
    check(scan(header_clip).error == ParseError::kRiffDeclaredTruncated ||
              scan(header_clip).error == ParseError::kChunkHeaderOutOfBounds,
          "clipped chunk header rejected");
}

void test_duplicate_and_mutex_chunks() {
    std::vector<std::uint8_t> chunks;
    auto vp8 = t::chunk("VP8 ", t::vp8_body(10, 10));
    auto vp8l = t::chunk("VP8L", t::vp8l_body(10, 10));
    chunks.insert(chunks.end(), vp8.begin(), vp8.end());
    chunks.insert(chunks.end(), vp8l.begin(), vp8l.end());
    check(scan(t::riff_wrap(chunks)).error == ParseError::kVp8AndVp8lBothPresent,
          "VP8 and VP8L together rejected");

    std::vector<std::uint8_t> duplicate_vp8;
    duplicate_vp8.insert(duplicate_vp8.end(), vp8.begin(), vp8.end());
    duplicate_vp8.insert(duplicate_vp8.end(), vp8.begin(), vp8.end());
    check(scan(t::riff_wrap(duplicate_vp8)).error == ParseError::kDuplicateVp8,
          "duplicate VP8 rejected");

    std::vector<std::uint8_t> alph_alone =
        t::riff_wrap(t::chunk("ALPH", std::vector<std::uint8_t>{0}));
    check(scan(alph_alone).error == ParseError::kAlphWithoutVp8x,
          "ALPH without VP8X rejected");

    std::vector<std::uint8_t> anim_alone =
        t::riff_wrap(t::chunk("ANIM", t::anim_body(0, 0)));
    check(scan(anim_alone).error == ParseError::kAnimBeforeVp8x,
          "ANIM without VP8X rejected");
}

void test_vp8x_rules() {
    std::vector<std::uint8_t> bad_size = t::riff_wrap(
        t::chunk("VP8X", std::vector<std::uint8_t>(8, 0)));
    check(scan(bad_size).error == ParseError::kInvalidVp8xSize,
          "wrong VP8X size rejected");

    std::vector<std::uint8_t> reserved = t::riff_wrap(
        t::chunk("VP8X", t::vp8x_body(0xff, 10, 10)));
    check(scan(reserved).error == ParseError::kVp8xReservedBitsSet,
          "VP8X reserved flag bits rejected");

    std::vector<std::uint8_t> reserved_field = t::riff_wrap(
        t::chunk("VP8X", t::vp8x_body(0, 10, 10, 1)));
    check(scan(reserved_field).error == ParseError::kVp8xReservedBitsSet,
          "VP8X reserved field rejected");

    std::vector<std::uint8_t> after_vp8;
    auto vp8 = t::chunk("VP8 ", t::vp8_body(10, 10));
    auto vp8x = t::chunk("VP8X", t::vp8x_body(0, 10, 10));
    after_vp8.insert(after_vp8.end(), vp8.begin(), vp8.end());
    after_vp8.insert(after_vp8.end(), vp8x.begin(), vp8x.end());
    check(scan(t::riff_wrap(after_vp8)).error == ParseError::kVp8xNotFirst,
          "VP8X not first rejected");
}

void test_canvas_overflow_and_limits() {
    std::vector<std::uint8_t> huge = t::riff_wrap(
        t::chunk("VP8X", t::vp8x_body(0, 0xffffffu + 1u, 0xffffffu + 1u)));
    ParseResult result = scan(huge);
    check(result.error == ParseError::kCanvasPixelLimitExceeded,
          "huge canvas pixel product rejected");

    ParseOptions unlimited;
    unlimited.max_canvas_pixels = 0;
    std::vector<std::uint8_t> chunks;
    auto vp8x = t::chunk("VP8X", t::vp8x_body(0, 0xffffffu + 1u, 1));
    chunks = vp8x;
    ParseResult accepted = scan(t::riff_wrap(chunks), unlimited);
    check(accepted.error == ParseError::kNoBitstreamChunk ||
              accepted.metadata.canvas_width == 0x1000000u,
          "dimension arithmetic stays in 64-bit range");
}

void test_animation_rules() {
    std::vector<std::uint8_t> chunks;
    auto vp8x = t::chunk("VP8X", t::vp8x_body(0x02, 100, 100));
    auto anim = t::chunk("ANIM", t::anim_body(0, 0));
    auto bad_frame =
        t::chunk("ANMF", t::anmf_body(90, 90, 50, 50, 1, 0, t::vp8_body(50, 50)));
    chunks.insert(chunks.end(), vp8x.begin(), vp8x.end());
    chunks.insert(chunks.end(), anim.begin(), anim.end());
    chunks.insert(chunks.end(), bad_frame.begin(), bad_frame.end());
    check(scan(t::riff_wrap(chunks)).error == ParseError::kFrameGeometryOutOfBounds,
          "frame extending beyond canvas rejected");

    std::vector<std::uint8_t> dim_mismatch;
    auto good_anim = t::chunk("ANIM", t::anim_body(0, 1));
    auto mismatched_frame =
        t::chunk("ANMF", t::anmf_body(0, 0, 40, 40, 1, 0, t::vp8_body(20, 20)));
    dim_mismatch.insert(dim_mismatch.end(), vp8x.begin(), vp8x.end());
    dim_mismatch.insert(dim_mismatch.end(), good_anim.begin(), good_anim.end());
    dim_mismatch.insert(dim_mismatch.end(), mismatched_frame.begin(),
                        mismatched_frame.end());
    check(scan(t::riff_wrap(dim_mismatch)).error == ParseError::kFrameDimensionMismatch,
          "frame/bitstream dimension mismatch rejected");

    std::vector<std::uint8_t> no_bitstream_frame;
    std::vector<std::uint8_t> empty_frame_body;
    empty_frame_body.resize(16, 0);
    auto empty_frame = t::chunk("ANMF", empty_frame_body);
    no_bitstream_frame.insert(no_bitstream_frame.end(), vp8x.begin(), vp8x.end());
    no_bitstream_frame.insert(no_bitstream_frame.end(), good_anim.begin(), good_anim.end());
    no_bitstream_frame.insert(no_bitstream_frame.end(), empty_frame.begin(),
                              empty_frame.end());
    check(scan(t::riff_wrap(no_bitstream_frame)).error ==
              ParseError::kAnmfMissingBitstream,
          "ANMF without bitstream rejected");

    std::vector<std::uint8_t> relaxed_cut = animated_sample();
    relaxed_cut.resize(relaxed_cut.size() - 6);
    ParseOptions relaxed;
    relaxed.reject_declared_truncation = false;
    ParseResult cut_result = scan(relaxed_cut, relaxed);
    check(cut_result.error == ParseError::kChunkHeaderOutOfBounds ||
              cut_result.error == ParseError::kChunkBodyOutOfBounds ||
              cut_result.error == ParseError::kMissingChunkPadding,
          "relaxed truncation still bounds-checks frame chunks");

    ParseOptions frame_capped;
    frame_capped.max_frames = 1;
    std::vector<std::uint8_t> two_frames;
    auto base_vp8x = t::chunk("VP8X", t::vp8x_body(0x02, 100, 50));
    auto base_anim = t::chunk("ANIM", t::anim_body(0, 0));
    auto first =
        t::chunk("ANMF", t::anmf_body(0, 0, 50, 50, 1, 0, t::vp8_body(50, 50)));
    auto second =
        t::chunk("ANMF", t::anmf_body(50, 0, 50, 50, 1, 0, t::vp8_body(50, 50)));
    two_frames.insert(two_frames.end(), base_vp8x.begin(), base_vp8x.end());
    two_frames.insert(two_frames.end(), base_anim.begin(), base_anim.end());
    two_frames.insert(two_frames.end(), first.begin(), first.end());
    two_frames.insert(two_frames.end(), second.begin(), second.end());
    check(scan(t::riff_wrap(two_frames), frame_capped).error ==
              ParseError::kFrameLimitExceeded,
          "frame count cap enforced");
    check(static_cast<bool>(scan(t::riff_wrap(two_frames))),
          "two adjacent in-bounds frames accepted");
}

void test_nested_chunk_rules() {
    std::vector<std::uint8_t> chunks;
    auto vp8x = t::chunk("VP8X", t::vp8x_body(0x02, 60, 60));
    auto anim = t::chunk("ANIM", t::anim_body(0, 1));
    std::vector<std::uint8_t> frame_body;
    auto alph = t::chunk("ALPH", std::vector<std::uint8_t>{0});
    frame_body = t::anmf_body(0, 0, 60, 60, 1, 0, t::vp8_body(60, 60));
    frame_body.insert(frame_body.end(), alph.begin(), alph.end());
    frame_body.insert(frame_body.end(), alph.begin(), alph.end());
    auto bad_frame = t::chunk("ANMF", frame_body);
    chunks.insert(chunks.end(), vp8x.begin(), vp8x.end());
    chunks.insert(chunks.end(), anim.begin(), anim.end());
    chunks.insert(chunks.end(), bad_frame.begin(), bad_frame.end());
    check(scan(t::riff_wrap(chunks)).error == ParseError::kDuplicateAlph,
          "duplicate ALPH inside ANMF rejected");

    std::vector<std::uint8_t> anim_without_vp8x;
    auto lone_anim = t::chunk("ANIM", t::anim_body(0, 0));
    auto lone_frame =
        t::chunk("ANMF", t::anmf_body(0, 0, 10, 10, 1, 0, t::vp8_body(10, 10)));
    anim_without_vp8x.insert(anim_without_vp8x.end(), lone_anim.begin(), lone_anim.end());
    anim_without_vp8x.insert(anim_without_vp8x.end(), lone_frame.begin(),
                             lone_frame.end());
    check(scan(t::riff_wrap(anim_without_vp8x)).error ==
              ParseError::kAnimBeforeVp8x,
          "ANIM/ANMF without VP8X rejected");

    std::vector<std::uint8_t> odd_payload = t::vp8_body(60, 60);
    odd_payload.pop_back();
    std::vector<std::uint8_t> odd_frame;
    auto odd_encoded = t::chunk("VP8 ", odd_payload, true);
    std::vector<std::uint8_t> odd_frame_body;
    t::put_u24(odd_frame_body, 0);
    t::put_u24(odd_frame_body, 0);
    t::put_u24(odd_frame_body, 59);
    t::put_u24(odd_frame_body, 59);
    t::put_u32(odd_frame_body, 1);
    odd_frame_body.push_back(0);
    odd_frame_body.insert(odd_frame_body.end(), odd_encoded.begin(),
                          odd_encoded.end());
    std::vector<std::uint8_t> odd_chunks;
    auto odd_vp8x = t::chunk("VP8X", t::vp8x_body(0x02, 60, 60));
    auto odd_anim = t::chunk("ANIM", t::anim_body(0, 1));
    auto odd_anmf = t::chunk("ANMF", odd_frame_body);
    odd_chunks.insert(odd_chunks.end(), odd_vp8x.begin(), odd_vp8x.end());
    odd_chunks.insert(odd_chunks.end(), odd_anim.begin(), odd_anim.end());
    odd_chunks.insert(odd_chunks.end(), odd_anmf.begin(), odd_anmf.end());
    check(scan(t::riff_wrap(odd_chunks)).error == ParseError::kMissingChunkPadding,
          "odd nested chunk without padding rejected");
}

void test_riff_size_tampering() {
    std::vector<std::uint8_t> sample = simple_lossy();
    sample[4] = static_cast<std::uint8_t>(0xffu);
    sample[5] = static_cast<std::uint8_t>(0xffu);
    sample[6] = static_cast<std::uint8_t>(0xffu);
    sample[7] = static_cast<std::uint8_t>(0x7fu);
    check(scan(sample).error == ParseError::kRiffDeclaredTruncated,
          "inflated RIFF size rejected");

    std::vector<std::uint8_t> shrunk = simple_lossy();
    std::uint32_t original = static_cast<std::uint32_t>(shrunk[4]) |
                             (static_cast<std::uint32_t>(shrunk[5]) << 8) |
                             (static_cast<std::uint32_t>(shrunk[6]) << 16) |
                             (static_cast<std::uint32_t>(shrunk[7]) << 24);
    std::uint32_t smaller = original - 8;
    shrunk[4] = static_cast<std::uint8_t>(smaller & 0xffu);
    shrunk[5] = static_cast<std::uint8_t>((smaller >> 8) & 0xffu);
    shrunk[6] = static_cast<std::uint8_t>((smaller >> 16) & 0xffu);
    shrunk[7] = static_cast<std::uint8_t>((smaller >> 24) & 0xffu);
    check(scan(shrunk).error == ParseError::kRiffSizeExceedsBuffer,
          "shrunk RIFF size with trailing bytes rejected");

    ParseOptions relaxed;
    relaxed.reject_trailing_bytes = false;
    check(static_cast<bool>(scan(shrunk, relaxed)),
          "relaxed mode accepts declared container with trailing bytes");
}

void test_trailing_and_unknown() {
    std::vector<std::uint8_t> trailing = simple_lossy();
    trailing.push_back(0x42);
    ParseResult result = scan(trailing);
    check(!static_cast<bool>(result), "trailing byte rejected in strict mode");

    ParseOptions relaxed;
    relaxed.reject_trailing_bytes = false;
    ParseResult relaxed_result = scan(trailing, relaxed);
    check(static_cast<bool>(relaxed_result), "trailing byte accepted in relaxed mode");
    check(relaxed_result.metadata.has_warning(
              webpguard::MetadataWarning::kTrailingBytesAfterContainer),
          "trailing byte warning recorded");

    std::vector<std::uint8_t> unknown =
        t::riff_wrap(t::chunk("ZZZZ", std::vector<std::uint8_t>{1, 2, 3}));
    check(scan(unknown).error == ParseError::kUnknownChunkRejected,
          "unknown chunk rejected by default");
}

}  // namespace

int main() {
    test_valid_samples();
    test_empty_and_truncation();
    test_chunk_boundaries();
    test_duplicate_and_mutex_chunks();
    test_vp8x_rules();
    test_canvas_overflow_and_limits();
    test_animation_rules();
    test_nested_chunk_rules();
    test_riff_size_tampering();
    test_trailing_and_unknown();

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
