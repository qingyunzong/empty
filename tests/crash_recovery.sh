#!/usr/bin/env bash
set -u

WORKER_BIN="$1"
VERIFIER_BIN="$2"
ITERATIONS="${PSLOT_CRASH_ITERATIONS:-12}"
ROOT="${PSLOT_CRASH_ROOT:-$PWD/pslot-crash-work}"

if [[ ! -x "$WORKER_BIN" || ! -x "$VERIFIER_BIN" ]]; then
    echo "crash_recovery: missing executable arguments" >&2
    exit 2
fi

rm -rf "$ROOT"
mkdir -p "$ROOT"

for iteration in $(seq 1 "$ITERATIONS"); do
    case_dir="$ROOT/case-$iteration"
    worker_log="$ROOT/worker-$iteration.log"
    verify_log="$ROOT/verify-$iteration.log"

    "$WORKER_BIN" \
        --dir "$case_dir" \
        --slots 4096 \
        --threads 4 \
        --batch 16 \
        --checkpoint-ms 5 \
        --duration-ms 30000 \
        >"$worker_log" 2>&1 &
    worker_pid=$!

    ready=0
    for _ in $(seq 1 200); do
        if grep -q '^READY ' "$worker_log" 2>/dev/null; then
            ready=1
            break
        fi
        if ! kill -0 "$worker_pid" 2>/dev/null; then
            break
        fi
        sleep 0.01
    done

    if [[ "$ready" != "1" ]]; then
        echo "crash case $iteration: worker never became ready" >&2
        cat "$worker_log" >&2
        kill -9 "$worker_pid" 2>/dev/null || true
        wait "$worker_pid" 2>/dev/null || true
        exit 1
    fi

    sleep "0.$((RANDOM % 25 + 1))"
    kill -9 "$worker_pid" 2>/dev/null || true
    wait "$worker_pid" 2>/dev/null || true

    if ! "$VERIFIER_BIN" --dir "$case_dir" --cycle-all >>"$verify_log" 2>&1; then
        echo "crash case $iteration: cycle verification failed" >&2
        echo "--- worker log ---" >&2
        cat "$worker_log" >&2
        echo "--- verifier log ---" >&2
        cat "$verify_log" >&2
        exit 1
    fi

    if ! "$VERIFIER_BIN" --dir "$case_dir" --reset-all >>"$verify_log" 2>&1; then
        echo "crash case $iteration: reset verification failed" >&2
        cat "$verify_log" >&2
        exit 1
    fi

    if ! grep -q '^REOPEN ok=1 .* allocated=0 free=4096' "$verify_log"; then
        echo "crash case $iteration: final reopen was not empty and consistent" >&2
        cat "$verify_log" >&2
        exit 1
    fi

    echo "crash case $iteration passed"
done

echo "crash recovery: $ITERATIONS forced-kill cases passed"
