#!/usr/bin/env bash
# One-command verification for the persistent sliding dedup / group-commit
# barrier / fast rebuild package. Runs formatting, vet, build, the full
# race-enabled test suite, the concurrency stress harness and the power-loss
# replay harness.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

export GOTOOLCHAIN=local
export CGO_ENABLED=1
if [[ -n "${TMPDIR:-}" ]]; then
  export GOCACHE="${GOCACHE:-$TMPDIR/gocache}"
  mkdir -p "$GOCACHE"
fi

echo "== [1/6] gofmt check =="
UNFORMATTED="$(gofmt -l .)"
if [[ -n "${UNFORMATTED}" ]]; then
  echo "the following files are not gofmt-clean:"
  echo "${UNFORMATTED}"
  exit 1
fi
echo "gofmt: clean"

echo "== [2/6] go vet =="
go vet ./...

echo "== [3/6] build all packages and commands =="
go build ./...

echo "== [4/6] full test suite with race detector =="
go test -race -count=1 ./...

echo "== [5/6] high-concurrency timeout-retry stress harness =="
go run ./cmd/stress -workers 64 -ids 2000 -ops 120 -fanout 8

echo "== [6/6] power-loss / torn-tail / restart replay harness =="
go run ./cmd/powerloss -ids 300

echo
echo "ALL VERIFICATIONS PASSED"
