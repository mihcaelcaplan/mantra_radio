# Host build of the Teensy audio engine. See docs/host-simulation.md.
#   make          build build/teensy_sim
#   make test     build and run the engine, effects, synth and bridge tests
#   make run      play a 440 Hz tone through ffplay
#   make live     play the synth from the Mac's keyboard / MIDI (macOS only)

CXX      ?= c++
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra
ENGINE   := ../lib/engine
CPPFLAGS += -I$(ENGINE)
ENGINE_SRC := $(ENGINE)/engine.cpp
ENGINE_HDR := $(wildcard $(ENGINE)/*.h)
SYNTH    := ../lib/synth/src
MIDI     := ../lib/midi/src
FX       := ../lib/fx/src
BRIDGE   := ../../shared/bridge
SLAVE    := ../lib/bridge_slave/src
BRIDGE_SRC := $(wildcard $(BRIDGE)/src/bridge/*.cpp)
BRIDGE_HDR := $(wildcard $(BRIDGE)/src/bridge/*.h $(BRIDGE)/host/*.h)
SLAVE_SRC := $(wildcard $(SLAVE)/*.cpp)
SLAVE_HDR := $(wildcard $(SLAVE)/*.h)
BRIDGE_FLAGS := -I$(BRIDGE)/src -I$(BRIDGE)/host -I$(SLAVE)
SYNTH_SRC := $(wildcard $(SYNTH)/*.cpp $(SYNTH)/dexed/*.cpp $(FX)/*.cpp)
SYNTH_HDR := $(wildcard $(SYNTH)/*.h $(SYNTH)/dexed/*.h $(MIDI)/*.h $(FX)/*.h)
# The MicroDexed core relies on wrapping signed overflow.
SYNTH_FLAGS := -I$(SYNTH) -I$(MIDI) -I$(FX) -fwrapv

# Some macOS Command Line Tools installs leave libc++ off clang's default
# include path. Add it from the SDK only when <cstddef> can't be found.
ifeq ($(shell uname),Darwin)
  ifneq ($(shell echo '\#include <cstddef>' | $(CXX) -x c++ -std=c++17 -fsyntax-only - 2>/dev/null && echo ok),ok)
    CPPFLAGS += -isystem $(shell xcrun --show-sdk-path)/usr/include/c++/v1
  endif
endif

all: build/teensy_sim

build/teensy_sim: main.cpp $(ENGINE_SRC) $(ENGINE_HDR) $(SYNTH_SRC) $(SYNTH_HDR) $(BRIDGE_SRC) $(BRIDGE_HDR) $(SLAVE_SRC) $(SLAVE_HDR) $(BRIDGE)/host/socket_transport.cpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SYNTH_FLAGS) $(BRIDGE_FLAGS) -o $@ main.cpp $(ENGINE_SRC) $(SYNTH_SRC) $(BRIDGE_SRC) $(SLAVE_SRC) $(BRIDGE)/host/socket_transport.cpp

# macOS only: CoreAudio out; the synth window (synth_window.mm) and CoreMIDI
# in, or with --bridge the real dispatcher on a socket. Not in `all`.
build/teensy_live: live.mm synth_window.mm synth_window.h $(ENGINE_SRC) $(ENGINE_HDR) $(SYNTH_SRC) $(SYNTH_HDR) $(BRIDGE_SRC) $(BRIDGE_HDR) $(SLAVE_SRC) $(SLAVE_HDR) $(BRIDGE)/host/socket_transport.cpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SYNTH_FLAGS) $(BRIDGE_FLAGS) -fobjc-arc -o $@ live.mm synth_window.mm \
	  $(ENGINE_SRC) $(SYNTH_SRC) $(BRIDGE_SRC) $(SLAVE_SRC) $(BRIDGE)/host/socket_transport.cpp \
	  -framework Cocoa -framework AudioToolbox -framework CoreMIDI

build/engine_test: engine_test.cpp $(ENGINE_SRC) $(ENGINE_HDR) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -fsanitize=address,undefined -o $@ engine_test.cpp $(ENGINE_SRC)

build/synth_test: synth_test.cpp $(ENGINE_SRC) $(ENGINE_HDR) $(SYNTH_SRC) $(SYNTH_HDR) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SYNTH_FLAGS) -fsanitize=address,undefined -o $@ synth_test.cpp $(ENGINE_SRC) $(SYNTH_SRC)

build/arp_test: arp_test.cpp $(ENGINE_SRC) $(ENGINE_HDR) $(SYNTH_SRC) $(SYNTH_HDR) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SYNTH_FLAGS) -fsanitize=address,undefined -o $@ arp_test.cpp $(ENGINE_SRC) $(SYNTH_SRC)

build/fx_test: fx_test.cpp $(wildcard $(FX)/*) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(FX) -fsanitize=address,undefined -o $@ fx_test.cpp $(FX)/effects.cpp

build/bridge_slave_test: bridge_slave_test.cpp $(ENGINE_SRC) $(ENGINE_HDR) $(SYNTH_SRC) $(SYNTH_HDR) $(BRIDGE_SRC) $(BRIDGE_HDR) $(SLAVE_SRC) $(SLAVE_HDR) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SYNTH_FLAGS) $(BRIDGE_FLAGS) -fsanitize=address,undefined -o $@ bridge_slave_test.cpp $(ENGINE_SRC) $(SYNTH_SRC) $(BRIDGE_SRC) $(SLAVE_SRC)

test: build/engine_test build/synth_test build/fx_test build/arp_test build/bridge_slave_test
	./build/engine_test
	./build/fx_test
	./build/synth_test
	./build/arp_test
	./build/bridge_slave_test

run: build/teensy_sim
	./build/teensy_sim | ffplay -loglevel error -f s16le -ar 44100 -ch_layout stereo -nodisp -

live: build/teensy_live
	./build/teensy_live

build:
	mkdir -p build

clean:
	rm -rf build

.PHONY: all test run live clean
