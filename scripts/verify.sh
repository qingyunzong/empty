#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

echo "== gofmt =="
UNFORMATTED="$(gofmt -l .)"
if [[ -n "$UNFORMATTED" ]]; then
  echo "$UNFORMATTED"
  echo "run: gofmt -w ."
  exit 1
fi

echo "== go vet =="
go vet ./...

echo "== unit, integration and high-pressure tests =="
go test ./... -count=1 -timeout 180s

echo "== race detector =="
go test -race ./... -count=1 -timeout 300s

echo "== build benchmark command =="
BUILD_DIR="${TMPDIR:?TMPDIR must point to the task-private temporary directory}"
go build -o "$BUILD_DIR/psbench" ./cmd/psbench

echo "VERIFY OK"
