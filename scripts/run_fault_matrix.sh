#!/usr/bin/env bash
set -u

HARNESS="${1:?usage: run_fault_matrix.sh <mk_fault_harness path>}"
WORK_ROOT="${MK_FAULT_WORKDIR:-${TMPDIR:-$PWD/.fault-matrix-work}/mk-manifest-fault-matrix}"
rm -rf -- "$WORK_ROOT"
mkdir -p -- "$WORK_ROOT"
SUMMARY="$WORK_ROOT/summary.txt"
LOG="$WORK_ROOT/matrix.log"
: > "$SUMMARY"
: > "$LOG"

COMPACTION_POINTS=(
  manifest_temp_fsynced
  before_manifest_rename
  after_manifest_rename
  after_manifest_dir_fsync
  pointer_temp_fsynced
  before_pointer_rename
  after_pointer_rename
  after_pointer_dir_fsync
  backup_pointer_temp_fsynced
  before_backup_pointer_rename
  after_backup_pointer_rename
  after_backup_pointer_dir_fsync
  before_obsolete_manifest_delete
  after_obsolete_manifest_delete
)

RECOVERY_POINTS=(
  recovery_after_pointer_load
  recovery_after_manifest_decode
  before_orphan_delete
  after_orphan_delete
)

PASS_COUNT=0
FAIL_COUNT=0

log() {
  printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*" | tee -a "$LOG"
}

run_command() {
  local name="$1"
  shift
  "$@" >"$WORK_ROOT/$name.out" 2>"$WORK_ROOT/$name.err"
  local rc=$?
  printf '%s\n' "$rc" >"$WORK_ROOT/$name.rc"
  return "$rc"
}

record_pass() {
  local point="$1" kind="$2"
  printf 'PASS\t%s\t%s\n' "$kind" "$point" >>"$SUMMARY"
  PASS_COUNT=$((PASS_COUNT + 1))
  log "PASS $kind $point"
}

record_fail() {
  local point="$1" kind="$2" reason="$3"
  printf 'FAIL\t%s\t%s\t%s\n' "$kind" "$point" "$reason" >>"$SUMMARY"
  FAIL_COUNT=$((FAIL_COUNT + 1))
  log "FAIL $kind $point: $reason"
  for file in "$WORK_ROOT"/*"$point"*; do
    [ -f "$file" ] && { echo "--- $file" >>"$LOG"; tail -80 "$file" >>"$LOG" 2>&1; }
  done
}

test_compaction_point() {
  local point="$1"
  local dir="$WORK_ROOT/compact-$point"
  mkdir -p -- "$dir"

  if ! run_command "setup-$point" "$HARNESS" setup "$dir" \
      --files 128 --orphans 32 --ops 400; then
    record_fail "$point" compaction setup
    return
  fi
  if ! run_command "warm1-$point" "$HARNESS" compact "$dir" --rounds 2; then
    record_fail "$point" compaction warm-compact
    return
  fi

  set +e
  MANIFEST_KERNEL_FAULT_POINT="$point" \
    "$HARNESS" compact "$dir" --rounds 1 \
    >"$WORK_ROOT/fault-compact-$point.out" \
    2>"$WORK_ROOT/fault-compact-$point.err"
  local crash_rc=$?
  set -e
  if [ "$crash_rc" -ne 137 ]; then
    record_fail "$point" compaction "expected crash code 137, got $crash_rc"
    return
  fi

  if ! run_command "recover1-$point" "$HARNESS" recover "$dir" \
      --reconcile --verify --expect 128; then
    record_fail "$point" compaction post-crash-recovery
    return
  fi
  if ! run_command "postcompact-$point" "$HARNESS" compact "$dir" --rounds 2; then
    record_fail "$point" compaction post-recovery-compaction
    return
  fi
  if ! run_command "recover2-$point" "$HARNESS" recover "$dir" \
      --reconcile --verify --expect 128; then
    record_fail "$point" compaction final-recovery
    return
  fi
  record_pass "$point" compaction
}

test_recovery_point() {
  local point="$1"
  local dir="$WORK_ROOT/recover-$point"
  mkdir -p -- "$dir"

  if ! run_command "setup-rec-$point" "$HARNESS" setup "$dir" \
      --files 96 --orphans 24 --ops 200; then
    record_fail "$point" recovery setup
    return
  fi
  if ! run_command "warm-rec-$point" "$HARNESS" compact "$dir" --rounds 1; then
    record_fail "$point" recovery warm-compact
    return
  fi

  set +e
  MANIFEST_KERNEL_FAULT_POINT="$point" \
    "$HARNESS" recover "$dir" --reconcile --verify --expect 96 \
    >"$WORK_ROOT/fault-recover-$point.out" \
    2>"$WORK_ROOT/fault-recover-$point.err"
  local crash_rc=$?
  set -e
  if [ "$crash_rc" -ne 137 ]; then
    record_fail "$point" recovery "expected crash code 137, got $crash_rc"
    return
  fi

  if ! run_command "clean-recover-$point" "$HARNESS" recover "$dir" \
      --reconcile --verify --expect 96; then
    record_fail "$point" recovery clean-recovery
    return
  fi
  if ! run_command "rec-postcompact-$point" "$HARNESS" compact "$dir" --rounds 1; then
    record_fail "$point" recovery post-compaction
    return
  fi
  if ! run_command "rec-final-$point" "$HARNESS" recover "$dir" \
      --reconcile --verify --expect 96; then
    record_fail "$point" recovery final
    return
  fi
  record_pass "$point" recovery
}

log "Fault matrix workdir=$WORK_ROOT"
for point in "${COMPACTION_POINTS[@]}"; do
  test_compaction_point "$point"
done
for point in "${RECOVERY_POINTS[@]}"; do
  test_recovery_point "$point"
done

log "Matrix complete: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
cat "$SUMMARY"
if [ "$FAIL_COUNT" -ne 0 ]; then
  exit 1
fi
exit 0
