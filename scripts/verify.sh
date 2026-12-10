#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
JOBS="$(nproc 2>/dev/null || echo 4)"

cmake -S "${ROOT_DIR}" -B "${ROOT_DIR}/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "${ROOT_DIR}/build" --parallel "${JOBS}"
ctest --test-dir "${ROOT_DIR}/build" --output-on-failure
"${ROOT_DIR}/build/ikev2_bench" "${IKEV2_BENCH_ITERATIONS:-1000000}"

cmake -S "${ROOT_DIR}" -B "${ROOT_DIR}/build-asan" \
    -DCMAKE_BUILD_TYPE=Debug -DIKEV2_ENABLE_SANITIZERS=ON
cmake --build "${ROOT_DIR}/build-asan" --parallel "${JOBS}"

# The execution sandbox in the delivery environment blocks LeakSanitizer's
# ptrace-based checker. AddressSanitizer and UndefinedBehaviorSanitizer remain
# active and abort on the first diagnostic.
ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:halt_on_error=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}" \
    ctest --test-dir "${ROOT_DIR}/build-asan" --output-on-failure --timeout 180

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:halt_on_error=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}" \
    "${ROOT_DIR}/build-asan/ikev2_fuzz_regression" "${IKEV2_FUZZ_ITERATIONS:-100000}"

echo "verification completed successfully"
