CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -Iinclude
LDFLAGS ?=

LIB_SRC := src/reelfile.cpp src/compare.cpp src/writer.cpp src/long_scenario.cpp
LIB_OBJ := $(LIB_SRC:src/%.cpp=build/%.o)
TOOLS   := build/reelgen build/reelcmp build/reelinfo build/replay build/reellong
TEST    := build/tests
CALLER  := build/caller

.PHONY: all lib tools test demo long clean caller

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

build/reellong: tools/reellong.cc build/libarchcmp.a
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

long: tools
	./demo/run_long.sh

clean:
	rm -rf build
