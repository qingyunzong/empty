GO ?= go

.PHONY: all fmt fmt-check vet build test race bench fuzz selftest check

all: check

fmt:
	$(GO) fmt ./...

fmt-check:
	@out="$$(gofmt -l .)"; if [ -n "$$out" ]; then echo "gofmt needed:"; echo "$$out"; exit 1; fi

vet:
	$(GO) vet ./...

build:
	$(GO) build ./...

test:
	$(GO) test ./... -count=1

race:
	$(GO) test -race ./... -count=1

bench:
	$(GO) test -run '^$$' -cpu=1 -bench=. -benchmem -benchtime=2s ./...

fuzz:
	$(GO) test -run '^$$' -fuzz=FuzzParseHeader -fuzztime=30s ./...

selftest: build
	$(GO) run ./cmd/ovpnframecheck selftest

check: fmt-check vet build test race
	@echo "==> all static, unit and race checks passed"
