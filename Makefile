# Validation entry points for the shardtx module.
# Requires the Go toolchain (developed with go1.27, go.mod targets go 1.22).

GOCMD ?= go
RACE_TIMEOUT ?= 300s

.PHONY: all fmt build vet test race demo stress-lock stress-lock-race stress-engine

all: fmt build vet test

fmt:
	$(GOCMD) fmt ./...

build:
	$(GOCMD) build ./...

vet:
	$(GOCMD) vet ./...

# Full unit + stress suite (the lock/engine stress tests run at race-friendly
# defaults: 16x60 and 24x50 respectively).
test:
	$(GOCMD) test ./... -count=1 -timeout 300s

# Race detector over every package, including the high-frequency stress tests.
race:
	$(GOCMD) test -race ./... -count=1 -timeout $(RACE_TIMEOUT)

# Runnable end-to-end walkthrough of all three capabilities.
demo:
	$(GOCMD) run ./cmd/stressdemo -g 8 -i 20

# Dedicated high-frequency lock-upgrade conflict stress (3840 random
# multi-shard transactions, tens of thousands of cycle detections).
stress-lock:
	LOCK_STRESS_GOROUTINES=32 LOCK_STRESS_ITERATIONS=120 LOCK_STRESS_TIMEOUT=180 \
		$(GOCMD) test ./lock/ -run TestStressUpgradeConflict -count=1 -timeout 240s -v

# Heavier stress under the race detector (1920 transactions).
stress-lock-race:
	LOCK_STRESS_GOROUTINES=24 LOCK_STRESS_ITERATIONS=80 LOCK_STRESS_TIMEOUT=180 \
		$(GOCMD) test -race ./lock/ -run TestStressUpgradeConflict -count=1 -timeout 240s -v

# End-to-end engine atomicity stress at 3200 cross-shard transfers plus WAL
# restart reconstruction comparison.
stress-engine:
	ENGINE_STRESS_GOROUTINES=32 ENGINE_STRESS_ITERATIONS=100 \
		$(GOCMD) test ./engine/ -run TestEngineConcurrentTransfersAtomic -count=1 -timeout 180s -v
