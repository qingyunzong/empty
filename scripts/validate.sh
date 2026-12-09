#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
JOBS="$(nproc)"

echo "== [1/4] Configure and build Release =="
cmake -S "$ROOT" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$ROOT/build" --parallel "$JOBS"

echo "== [2/4] Run default CTest suite =="
ctest --test-dir "$ROOT/build" --output-on-failure --timeout 300

echo "== [3/4] Run one-million-update recovery benchmark =="
"$ROOT/build/ps_recovery_benchmark"

echo "== [4/4] Configure, build and test with ThreadSanitizer =="
cmake -S "$ROOT" -B "$ROOT/build-tsan" -DCMAKE_BUILD_TYPE=Debug -DPS_ENABLE_TSAN=ON
cmake --build "$ROOT/build-tsan" --parallel "$JOBS"
TSAN_OPTIONS="halt_on_error=1:abort_on_error=1:history_size=7" \
  ctest --test-dir "$ROOT/build-tsan" --output-on-failure --timeout 600

echo "All validation stages passed."
