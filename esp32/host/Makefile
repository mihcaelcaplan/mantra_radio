# ESP32 host sim: the bridge master (esp32_sim) and a dummy Teensy peer
# (dummy_peer) that runs the real audio engine. Plain C++ on the host.
#   make          build both
#   make check    run them against each other for a few seconds
#   make run      smooth audio, 10 s; BURST=60 for A2DP-like bursts

CXX      ?= c++
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra
SAN      ?= -fsanitize=address,undefined
BRIDGE   := ../../shared/bridge
ENGINE   := ../../teensy/lib/engine
CPPFLAGS += -I$(BRIDGE)/src -I$(BRIDGE)/host -I$(ENGINE)

# Some macOS Command Line Tools installs leave libc++ off clang's default
# include path. Add it from the SDK only when <cstddef> can't be found.
ifeq ($(shell uname),Darwin)
  ifneq ($(shell echo '\#include <cstddef>' | $(CXX) -x c++ -std=c++17 -fsyntax-only - 2>/dev/null && echo ok),ok)
    CPPFLAGS += -isystem $(shell xcrun --show-sdk-path)/usr/include/c++/v1
  endif
endif

BRIDGE_SRC := $(wildcard $(BRIDGE)/src/bridge/*.cpp) $(BRIDGE)/host/socket_transport.cpp
BRIDGE_HDR := $(wildcard $(BRIDGE)/src/bridge/*.h) $(BRIDGE)/host/socket_transport.h
SOCK     ?= /tmp/mantra_bridge_$(shell id -u).sock
BURST    ?= 0
SECONDS  ?= 10

all: build/esp32_sim build/dummy_peer

build/esp32_sim: esp32_sim.cpp sim_proto.h wav.h $(BRIDGE_SRC) $(BRIDGE_HDR) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SAN) -pthread -o $@ esp32_sim.cpp $(BRIDGE_SRC)

build/dummy_peer: dummy_peer.cpp sim_proto.h $(ENGINE)/engine.cpp $(BRIDGE_SRC) $(BRIDGE_HDR) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SAN) -pthread -o $@ dummy_peer.cpp $(ENGINE)/engine.cpp $(BRIDGE_SRC)

# Smooth, then bursty: both must hand-shake, stream without hold drops,
# and leave the peer playing (no underruns once buffered).
check: all
	./check.sh "$(SOCK)"

run: all
	./build/dummy_peer --sock $(SOCK) --seconds $$(( $(SECONDS) + 2 )) & \
	sleep 0.3; ./build/esp32_sim --sock $(SOCK) --burst $(BURST) --seconds $(SECONDS); wait

build:
	mkdir -p build

clean:
	rm -rf build

.PHONY: all check run clean
