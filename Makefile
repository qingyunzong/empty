CXX ?= g++
CXXSTD := -std=c++17
WARN := -Wall -Wextra -Wconversion -Wsign-conversion -Werror
OPT := -O2
INCLUDES := -Iinclude -Itests
CXXFLAGS := $(CXXSTD) $(WARN) $(OPT) -pthread

BUILD_DIR := build-make
BINARIES := $(BUILD_DIR)/test_kfifo_bytes \
            $(BUILD_DIR)/test_kfifo_record \
            $(BUILD_DIR)/test_concurrency \
            $(BUILD_DIR)/telemetry_demo

.PHONY: all test clean

all: $(BINARIES)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%: tests/%.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(BUILD_DIR)/telemetry_demo: examples/telemetry_demo.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

test: all
	$(BUILD_DIR)/test_kfifo_bytes
	$(BUILD_DIR)/test_kfifo_record
	$(BUILD_DIR)/test_concurrency

clean:
	rm -rf $(BUILD_DIR)
