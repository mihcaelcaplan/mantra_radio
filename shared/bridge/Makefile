# Host build and tests for the bridge core. Plain C++, no Arduino.
#   make test    build and run the unit tests (ASan + UBSan)
#
# host/ holds POSIX-only code (the socket Transport). It sits outside src/
# so PlatformIO never builds it for the boards; host programs add -Ihost.

CXX      ?= c++
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Werror
SAN      := -fsanitize=address,undefined -fno-sanitize-recover=all
CPPFLAGS += -Isrc

# Some macOS Command Line Tools installs leave libc++ off clang's default
# include path. Add it from the SDK only when <cstddef> can't be found.
ifeq ($(shell uname),Darwin)
  ifneq ($(shell echo '\#include <cstddef>' | $(CXX) -x c++ -std=c++17 -fsyntax-only - 2>/dev/null && echo ok),ok)
    CPPFLAGS += -isystem $(shell xcrun --show-sdk-path)/usr/include/c++/v1
  endif
endif

SRC := $(wildcard src/bridge/*.cpp)
HDR := $(wildcard src/bridge/*.h)
HOST_SRC := host/socket_transport.cpp
HOST_HDR := host/socket_transport.h

all: test

build/bridge_test: test/bridge_test.cpp $(SRC) $(HDR) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SAN) -o $@ test/bridge_test.cpp $(SRC)

build/socket_test: test/socket_test.cpp $(SRC) $(HDR) $(HOST_SRC) $(HOST_HDR) | build
	$(CXX) $(CPPFLAGS) -Ihost $(CXXFLAGS) $(SAN) -pthread -o $@ test/socket_test.cpp $(SRC) $(HOST_SRC)

build/master_test: test/master_test.cpp $(SRC) $(HDR) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SAN) -o $@ test/master_test.cpp $(SRC)

test: build/bridge_test build/socket_test build/master_test
	./build/bridge_test
	./build/socket_test
	./build/master_test

build:
	mkdir -p build

clean:
	rm -rf build

.PHONY: all test clean
