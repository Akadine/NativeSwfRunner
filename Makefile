CXX ?= g++
CXXFLAGS ?= -O2 -std=c++20 -Wall -Wextra -Wpedantic
all:
	./build.sh
inspect: swf-inspect
swf-inspect: src/inspect.cpp
	$(CXX) $(CXXFLAGS) $< -lz -o $@
.PHONY: all inspect
