#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

export TMPDIR="${TMPDIR:-$ROOT/.tmp}"
mkdir -p "$TMPDIR/ringlog-verify"

NORMAL_BUILD="$ROOT/build"
TSAN_BUILD="$ROOT/build-tsan"

echo "== configure and build normal =="
cmake -S "$ROOT" -B "$NORMAL_BUILD" -DCMAKE_BUILD_TYPE=Release
cmake --build "$NORMAL_BUILD" -j"$(nproc)"

echo "== CTest (unit, concurrent reclaim, memory/file crash simulation) =="
ctest --test-dir "$NORMAL_BUILD" --output-on-failure

echo "== 2000 randomized half-sector tear rounds (memory disk) =="
"$NORMAL_BUILD/tests/ringlog_crash_sim" --rounds 2000 --seed 20261209

echo "== 100 randomized tear rounds on real POSIX files =="
RINGLOG_FILE_CRASH_DIR="$TMPDIR/ringlog-file-crash-verify" \
  "$NORMAL_BUILD/tests/ringlog_crash_sim" --backend file --rounds 100 --seed 13579

echo "== configure and build ThreadSanitizer =="
cmake -S "$ROOT" -B "$TSAN_BUILD" -DCMAKE_BUILD_TYPE=Debug -DRINGLOG_ENABLE_TSAN=ON
cmake --build "$TSAN_BUILD" -j"$(nproc)"

echo "== ThreadSanitizer CTest =="
RINGLOG_TEST_DIR="$TMPDIR/ringlog-tsan-verify" \
RINGLOG_FILE_CRASH_DIR="$TMPDIR/ringlog-file-crash-tsan" \
TSAN_OPTIONS="halt_on_error=1:print_stacktrace=1:history_size=7" \
  ctest --test-dir "$TSAN_BUILD" --output-on-failure

echo "== ThreadSanitizer extended randomized simulation =="
TSAN_OPTIONS="halt_on_error=1:print_stacktrace=1:history_size=7" \
  "$TSAN_BUILD/tests/ringlog_crash_sim" --rounds 120 --seed 8675309

echo "ALL VERIFICATION PASSED"
