CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -Iinclude
LDFLAGS ?=

LIB_SRC := src/reelfile.cpp src/compare.cpp src/writer.cpp src/archive.cpp
LIB_OBJ := $(LIB_SRC:src/%.cpp=build/%.o)
TOOLS   := build/reelgen build/reelcmp build/reelinfo build/replay build/archgen build/archaudit
TEST    := build/tests build/archive_tests
CALLER  := build/caller

.PHONY: all lib tools test demo archive-demo clean caller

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

build/archgen: tools/archgen.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

build/archaudit: tools/archaudit.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

build/tests: tests/tests.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

build/archive_tests: tests/archive_tests.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

caller: $(CALLER)

build/caller: examples/caller.cc build/libarchcmp.a
	$(CXX) $(CXXFLAGS) $< build/libarchcmp.a -o $@ $(LDFLAGS)

test: $(TEST)
	./build/tests /tmp/archcmp-tests
	./build/archive_tests /tmp/archcmp-archive-tests

demo: tools
	./demo/run_replay.sh
	./demo/run_archive.sh

archive-demo: tools
	./demo/run_archive.sh

clean:
	rm -rf build
