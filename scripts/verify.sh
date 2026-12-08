#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

FUZZ_TIME="${FUZZ_TIME:-10s}"

echo "==> gofmt"
test -z "$(gofmt -l xdr nfs4)"

echo "==> go vet"
go vet ./...

echo "==> unit tests"
go test -count=1 ./...

echo "==> race tests"
go test -race -count=1 ./...

echo "==> fuzz: XDR opaque"
go test -fuzz=FuzzOpaqueReader -fuzztime="$FUZZ_TIME" ./xdr

echo "==> fuzz: COMPOUND request"
go test -fuzz=FuzzCompoundRequestDecode -fuzztime="$FUZZ_TIME" ./nfs4

echo "==> fuzz: COMPOUND response"
go test -fuzz=FuzzCompoundResponseDecode -fuzztime="$FUZZ_TIME" ./nfs4

echo "==> fuzz: attribute bitmap"
go test -fuzz=FuzzAttributeBitmap -fuzztime="$FUZZ_TIME" ./nfs4

echo "==> fuzz: LAYOUTGET arguments"
go test -fuzz=FuzzLayoutGetArgs -fuzztime="$FUZZ_TIME" ./nfs4

echo "==> fuzz: RPC call envelope"
go test -fuzz=FuzzRPCCallDecode -fuzztime="$FUZZ_TIME" ./nfs4

echo "==> benchmarks"
go test -run '^$' -bench 'BenchmarkRegularCompound(RoundTrip|RequestEncode|RequestDecode)' -benchtime=1s -benchmem ./nfs4
