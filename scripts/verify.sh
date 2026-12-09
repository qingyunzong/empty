#!/usr/bin/env bash
# 一键验证：Release 构建 + ctest；ASan/UBSan 构建 + ctest；
# 可选 LONG=1 时追加 100k 次随机畸形回归（两个种子）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1:halt_on_error=1}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}"

echo "== [1/4] configure + build Release =="
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"

echo "== [2/4] ctest Release =="
ctest --test-dir build --output-on-failure

echo "== [3/4] configure + build ASan/UBSan =="
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DBOXSTREAM_ASAN=ON
cmake --build build-asan -j"$(nproc)"

echo "== [4/4] ctest ASan/UBSan =="
ctest --test-dir build-asan --output-on-failure

if [[ "${LONG:-0}" == "1" ]]; then
  echo "== extended random regression (100k x2 seeds, ASan) =="
  ./build-asan/boxstream_random_regression --iterations 100000 --seed 20261209
  ./build-asan/boxstream_random_regression --iterations 100000 --seed 42
fi

echo "ALL VERIFICATION STEPS PASSED"
