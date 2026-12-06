# Standalone build (no CMake required). Mirrors the strict warning policy.
CXX ?= g++
CXXSTD := -std=c++17
WARN := -Wall -Wextra -Wconversion -Wsign-conversion -Wpedantic -Werror
INC := -Iinclude

BUILD := build_make
SRCS := src/caching_allocator.cpp src/mock_backend.cpp
OBJS := $(patsubst src/%.cpp,$(BUILD)/%.o,$(SRCS))

.PHONY: all test clean

all: $(BUILD)/libcsalloc.a $(BUILD)/test_csalloc

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.cpp | $(BUILD)
	$(CXX) $(CXXSTD) $(WARN) $(INC) -O2 -c $< -o $@

$(BUILD)/libcsalloc.a: $(OBJS)
	ar rcs $@ $^

$(BUILD)/test_csalloc: tests/test_allocator.cpp $(BUILD)/libcsalloc.a
	$(CXX) $(CXXSTD) $(WARN) $(INC) -O2 $< $(BUILD)/libcsalloc.a -lpthread -o $@

test: $(BUILD)/test_csalloc
	$(BUILD)/test_csalloc

clean:
	rm -rf $(BUILD)
