#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
: "${TMPDIR:?TMPDIR must point to the task-private temporary directory}"

RUN_DIR="$(mktemp -d "${TMPDIR}/gsb-wal-verify.XXXXXX")"
NORMAL_BUILD="${RUN_DIR}/release-build"
TSAN_BUILD="${RUN_DIR}/tsan-build"
DATA_DIR="${RUN_DIR}/data"
LOG_DIR="${RUN_DIR}/logs"
mkdir -p "${DATA_DIR}" "${LOG_DIR}"

JOBS="$(nproc 2>/dev/null || printf '4')"
TSAN_OPTIONS_VALUE="halt_on_error=1:exitcode=66:report_atomic_races=1:second_deadlock_backtrace=1"

echo "==> Repository: ${ROOT}"
echo "==> Verification workspace: ${RUN_DIR}"

echo "==> Configure and build Release"
cmake -S "${ROOT}" -B "${NORMAL_BUILD}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build "${NORMAL_BUILD}" -j"${JOBS}"

echo "==> Run Release CTest (unit, stress smoke, hard crash)"
ctest --test-dir "${NORMAL_BUILD}" --output-on-failure

echo "==> Run full load-mutation stress with latency assertions"
PIN_COMMAND=()
if command -v taskset >/dev/null 2>&1; then
    # Benchmark hygiene only. The library never sets CPU affinity itself.
    PIN_COMMAND=(taskset -c 0)
fi
"${PIN_COMMAND[@]}" "${NORMAL_BUILD}/wal_stress" \
    --data-dir "${DATA_DIR}/release-stress" \
    --assert-latency 2>&1 | tee "${LOG_DIR}/stress-release.log"

echo "==> Configure and build ThreadSanitizer"
cmake -S "${ROOT}" -B "${TSAN_BUILD}" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1 -fno-omit-frame-pointer" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" \
    -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=thread"
cmake --build "${TSAN_BUILD}" -j"${JOBS}"

echo "==> Run ThreadSanitizer unit tests"
TSAN_OPTIONS="${TSAN_OPTIONS_VALUE}" \
    GSB_WAL_TMPDIR="${DATA_DIR}/tsan-unit" \
    "${TSAN_BUILD}/wal_tests" 2>&1 | tee "${LOG_DIR}/unit-tsan.log"

echo "==> Run ThreadSanitizer hard-crash recovery test"
TSAN_OPTIONS="${TSAN_OPTIONS_VALUE}" \
    GSB_WAL_TMPDIR="${DATA_DIR}/tsan-crash" \
    "${TSAN_BUILD}/wal_crash_test" 2>&1 | tee "${LOG_DIR}/crash-tsan.log"

echo "==> Run ThreadSanitizer load-mutation stress"
TSAN_OPTIONS="${TSAN_OPTIONS_VALUE}" \
    GSB_WAL_TMPDIR="${DATA_DIR}/tsan-stress-tmp" \
    "${TSAN_BUILD}/wal_stress" --quick \
    --data-dir "${DATA_DIR}/tsan-stress" 2>&1 | tee "${LOG_DIR}/stress-tsan.log"

echo "==> All verification stages passed"
echo "Logs: ${LOG_DIR}"
