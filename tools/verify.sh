#!/usr/bin/env bash
# atomwal verification pipeline:
#   1. Release C++20 build with -Wall -Wextra -Wpedantic -Werror
#   2. Full ctest suite (codec / format / recovery / crash sweep / real fork crash / demo)
#   3. ASan + UBSan debug build and ctest (crash injection under sanitizers)
#   4. Embeddability probe: -fno-exceptions -fno-rtti -Werror compile+run
#
# Usage: tools/verify.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "$ROOT"

# The shared system /tmp is unavailable in this environment; keep all temporary
# executables under the harness-provided TMPDIR (fallback: repo-local .tmp).
export TMPDIR="${TMPDIR:-${ROOT}/.tmp}"
mkdir -p "$TMPDIR"
JOBS="$(nproc 2>/dev/null || echo 4)"

CMAKE_BIN="${CMAKE:-cmake}"

echo "=================================================================="
echo " atomwal verification"
echo " root:   $ROOT"
echo " cmake:  $($CMAKE_BIN --version | head -1)"
echo " cxx:    $(g++ --version | head -1)"
echo " tmpdir: $TMPDIR"
echo "=================================================================="

echo
echo "== [1/4] Configure + build (Release, C++20, warnings-as-errors) =="
"$CMAKE_BIN" -S "$ROOT" -B "$ROOT/build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DATOMWAL_BUILD_TESTS=ON \
  -DATOMWAL_BUILD_EXAMPLES=ON \
  -DATOMWAL_WERROR=ON
"$CMAKE_BIN" --build "$ROOT/build" -j"$JOBS"

echo
echo "== [2/4] ctest (normal build) ===================================="
ctest --test-dir "$ROOT/build" --output-on-failure --timeout 600

echo
echo "== [3/4] Sanitizer build (ASan + UBSan) + ctest =================="
"$CMAKE_BIN" -S "$ROOT" -B "$ROOT/build-san" \
  -DCMAKE_BUILD_TYPE=Debug \
  -DATOMWAL_BUILD_TESTS=ON \
  -DATOMWAL_BUILD_EXAMPLES=ON \
  -DATOMWAL_SANITIZE=ON \
  -DATOMWAL_WERROR=ON
"$CMAKE_BIN" --build "$ROOT/build-san" -j"$JOBS"

export ASAN_OPTIONS="detect_leaks=0:halt_on_error=1:abort_on_error=1:color=never"
export UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1:color=never"
ctest --test-dir "$ROOT/build-san" --output-on-failure --timeout 600

echo
echo "== [4/4] Embeddability probe (-fno-exceptions -fno-rtti) =========="
PROBE_BIN="$TMPDIR/atomwal_embed_probe"
g++ -std=c++20 -fno-exceptions -fno-rtti \
    -Wall -Wextra -Wpedantic -Wshadow -Werror \
    -I"$ROOT/include" \
    "$ROOT/tests/embed_probe.cpp" -o "$PROBE_BIN"
"$PROBE_BIN"

echo
echo "=================================================================="
echo " ALL VERIFICATION STAGES PASSED"
echo "  - normal release build + ctest"
echo "  - ASan+UBSan build + ctest (crash injection included)"
echo "  - no-exceptions/no-rtti embedding probe"
echo "=================================================================="
