CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wconversion -Werror

BUILD_DIR := build-make
LIB_SRCS := src/crc32c.cpp src/superblock.cpp src/codec.cpp src/faults.cpp
TEST_SRCS := $(LIB_SRCS) tests/test_main.cpp tests/test_crc32c.cpp \
             tests/test_endian.cpp tests/test_superblock.cpp \
             tests/test_codec.cpp tests/test_faults.cpp

.PHONY: all test clean

all: test

test: $(BUILD_DIR)/meta_csum_tests
	./$(BUILD_DIR)/meta_csum_tests

$(BUILD_DIR)/meta_csum_tests: $(TEST_SRCS)
	mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -Iinclude -Itests $(TEST_SRCS) -o $@

clean:
	rm -rf $(BUILD_DIR)
