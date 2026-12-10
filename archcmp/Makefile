CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -Iinclude
LDFLAGS ?=

LIB_SRC := src/reelfile.cpp src/compare.cpp src/writer.cpp
LIB_OBJ := $(LIB_SRC:src/%.cpp=build/%.o)
TOOLS   := build/reelgen build/reelcmp build/reelinfo build/replay
TEST    := build/tests
CALLER  := build/caller

.PHONY: all lib tools test demo clean caller

all: lib tools

lib: build/libarchcmp.a

build/libarchcmp.a: $(LIB_OBJ)
	ar rcs $@ $^

build/%.o: src/%.cpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c $< -o $@

tools: $(TOOLS)

build/reelgen: tools/reelgen.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

build/reelcmp: tools/reelcmp.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

build/reelinfo: tools/reelinfo.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

build/replay: tools/replay.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

build/tests: tests/tests.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

caller: $(CALLER)

build/caller: examples/caller.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

test: build/tests
	./build/tests

demo: tools
	./demo/run_replay.sh

clean:
	rm -rf build
