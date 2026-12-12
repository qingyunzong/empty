#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${GPI_BUILD_DIR:-$ROOT/build}"
BENCH_OPS="${GPI_BENCH_OPS:-1000000}"
BENCH_MODE="${GPI_BENCH_MODE:-all}"

cmake -S "$ROOT" -B "$BUILD_DIR" \
    -DCMAKE_BUILD_TYPE=Release \
    -DGPI_BUILD_TESTS=ON \
    -DGPI_BUILD_BENCHMARK=ON \
    -DGPI_BUILD_EXAMPLES=ON \
    -DGPI_WERROR=ON

cmake --build "$BUILD_DIR" -j"$(nproc)"
ctest --test-dir "$BUILD_DIR" --output-on-failure --timeout 180
"$BUILD_DIR/gpi_bench" "$BENCH_OPS" "$BENCH_MODE"
