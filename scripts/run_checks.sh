#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
TMP_ROOT="${TMPDIR:?The workspace requires TMPDIR for temporary build directories}"
SAN_BUILD="${LINEFLOW_SAN_BUILD:-$TMP_ROOT/lineflow-san-check}"
RELEASE_BUILD="${LINEFLOW_RELEASE_BUILD:-$TMP_ROOT/lineflow-release-check}"
PARALLEL="$(nproc)"

SANITIZER_ENV=(
    env
    ASAN_OPTIONS=detect_leaks=0:halt_on_error=1
    UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
)

echo "==> Configuring strict ASan/UBSan build: $SAN_BUILD"
cmake -S "$ROOT" -B "$SAN_BUILD" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DLINEFLOW_BUILD_TESTS=ON \
    -DLINEFLOW_BUILD_EXAMPLES=ON \
    -DLINEFLOW_SANITIZE=ON \
    -DLINEFLOW_WERROR=ON

echo "==> Building sanitizer targets with strict warnings and -Werror"
cmake --build "$SAN_BUILD" -j "$PARALLEL"

echo "==> Running CTest under AddressSanitizer and UndefinedBehaviorSanitizer"
"${SANITIZER_ENV[@]}" ctest --test-dir "$SAN_BUILD" --output-on-failure

echo "==> Running mutation campaign explicitly"
"${SANITIZER_ENV[@]}" "$SAN_BUILD/lineflow_mutation"

echo "==> Running quick sanitizer benchmark"
"${SANITIZER_ENV[@]}" "$SAN_BUILD/lineflow_bench" --quick

echo "==> Configuring optimized Release build: $RELEASE_BUILD"
cmake -S "$ROOT" -B "$RELEASE_BUILD" \
    -DCMAKE_BUILD_TYPE=Release \
    -DLINEFLOW_BUILD_TESTS=ON \
    -DLINEFLOW_BUILD_EXAMPLES=ON \
    -DLINEFLOW_SANITIZE=OFF \
    -DLINEFLOW_WERROR=ON

echo "==> Building Release targets"
cmake --build "$RELEASE_BUILD" -j "$PARALLEL"

echo "==> Running Release CTest"
ctest --test-dir "$RELEASE_BUILD" --output-on-failure

echo "==> Running full million-row benchmark"
"$RELEASE_BUILD/lineflow_bench"

echo "ALL_LINEFLOW_CHECKS_PASSED"
