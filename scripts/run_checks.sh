#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd -- "$SCRIPT_DIR/.." && pwd)"
BUILD_ROOT="${LVE_BUILD_ROOT:-${TMPDIR:-$ROOT/.lve-builds}}"
mkdir -p "$BUILD_ROOT"
JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || printf '2')"

echo "== [1/3] normal C++20 build and CTest =="
NORMAL_BUILD="$BUILD_ROOT/normal"
cmake -S "$ROOT" -B "$NORMAL_BUILD" -DCMAKE_BUILD_TYPE="${LVE_BUILD_TYPE:-Debug}"
cmake --build "$NORMAL_BUILD" -j"$JOBS"
ctest --test-dir "$NORMAL_BUILD" --output-on-failure --timeout "${LVE_CTEST_TIMEOUT:-240}"

echo "== [2/3] ThreadSanitizer barrier and engine race tests =="
TSAN_BUILD="$BUILD_ROOT/tsan"
cmake -S "$ROOT" -B "$TSAN_BUILD" -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1 -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build "$TSAN_BUILD" \
  --target lve_test_generation_barrier lve_test_engine_race -j"$JOBS"

LVE_TEST_ROOT="$TSAN_BUILD/test-root" \
LVE_RACE_MIGRATIONS="${LVE_TSAN_MIGRATIONS:-8}" \
LVE_RACE_READERS="${LVE_TSAN_READERS:-6}" \
TSAN_OPTIONS="halt_on_error=1:history_size=7" \
  "$TSAN_BUILD/lve_test_generation_barrier"
LVE_TEST_ROOT="$TSAN_BUILD/test-root" \
LVE_RACE_MIGRATIONS="${LVE_TSAN_MIGRATIONS:-8}" \
LVE_RACE_READERS="${LVE_TSAN_READERS:-6}" \
TSAN_OPTIONS="halt_on_error=1:history_size=7" \
  "$TSAN_BUILD/lve_test_engine_race"

if [[ "${LVE_RUN_ASAN:-0}" == "1" ]]; then
  echo "== [3/3] AddressSanitizer + UBSan full CTest =="
  ASAN_BUILD="$BUILD_ROOT/asan"
  cmake -S "$ROOT" -B "$ASAN_BUILD" -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -g -O1 -fno-omit-frame-pointer" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
  cmake --build "$ASAN_BUILD" -j"$JOBS"
  ASAN_OPTIONS="detect_leaks=0:halt_on_error=1:check_initialization_order=1" \
  UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1" \
  ctest --test-dir "$ASAN_BUILD" --output-on-failure --timeout 300
else
  echo "== [3/3] ASan/UBSan skipped; set LVE_RUN_ASAN=1 to run it =="
fi

echo "All requested LVE checks passed."
