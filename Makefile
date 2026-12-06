# Embeddable blk-mq sbitmap / elevator engine - standalone build (no CMake).

CXX      ?= g++
CXXSTD   := -std=c++17
WARNINGS := -Wall -Wextra -Wconversion -Wsign-conversion -Wshadow -Werror
INCLUDES := -Iinclude -Itests
LDLIBS   := -pthread

BUILD := build_make
SRCS  := tests/main.cpp tests/test_sbitmap.cpp tests/test_elevator.cpp \
         tests/test_topology.cpp tests/test_blockmq.cpp
OBJS  := $(patsubst tests/%.cpp,$(BUILD)/%.o,$(SRCS))
BIN   := $(BUILD)/blkmq_tests

.PHONY: all test clean

all: $(BIN)

$(BIN): $(OBJS)
	$(CXX) $(CXXSTD) $(OBJS) -o $@ $(LDLIBS)

$(BUILD)/%.o: tests/%.cpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXSTD) $(WARNINGS) $(INCLUDES) -pthread -c $< -o $@

test: $(BIN)
	./$(BIN)

clean:
	rm -rf $(BUILD)
