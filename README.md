# mantra radio

Monorepo for the mantra radio hardware: a Teensy 4.1 that makes and plays the sound, and an ESP32 that brings audio and control in over Bluetooth and WiFi. The two talk over an SPI link, the bridge.

```
 phone ──Bluetooth──▶ ESP32 ──SPI bridge──▶ Teensy 4.1 ──I2S──▶ SGTL5000 codec ──▶ speakers
                      (esp32/)  (shared/bridge/)  (teensy/)
```

## Repo map

| Folder | What | Start with |
|---|---|---|
| `teensy/` | Teensy 4.1 + Audio Shield (SGTL5000): the audio engine, FM synth, effects and MIDI. PlatformIO project. | `teensy/src/main.cpp`, then the lib READMEs below |
| `teensy/host/` | Host build of the Teensy code: unit tests and `teensy_sim` | [Host simulation](docs/host-simulation.md) |
| `esp32/` | ESP32 (classic), ESP-IDF: Bluetooth audio in, WiFi (phase 2). PlatformIO project. | `esp32/src/main.c` |
| `shared/bridge/` | Bridge core shared by both firmwares and the host build | [shared/bridge/README.md](shared/bridge/README.md) |
| `pins.json`, `tools/` | The bridge wiring between the boards, and the script that turns it into each firmware's `bridge_pins.h` (run before every build) | [Bridge pins](docs/bridge/transport.md#pins) |
| `docs/` | Design docs | Below |

Build and flash each firmware from inside its folder:

```sh
cd teensy   # or esp32
pio run -t upload
pio device monitor
```

Once both run, later Teensy builds can also go through the ESP32: join its `mantra radio xxxxxx` WiFi (`xxxxxx` is unique per unit), open http://192.168.4.1/update and drop `teensy/.pio/build/teensy41/firmware.hex` (see [Teensy firmware update](docs/bridge/messages.md#teensy-firmware-update)).

Run the host tests without hardware:

```sh
make -C teensy/host test     # engine, effects, synth
make -C shared/bridge test   # bridge core
```

## Docs

- [Host simulation](docs/host-simulation.md): running both boards and the SPI bridge as normal programs on a laptop.
- [Bring-up](docs/bring-up.md): the bench checklist for the first session with both boards: wiring, flashing, link test, results table.
- [Bridge](docs/bridge.md): overview of the ESP32 ↔ Teensy link over SPI. The details (transport, framing, messages, reliability, flow control, errors, the Teensy dispatcher) are in [docs/bridge/](docs/bridge/).

## Libraries

| Library | What |
|---|---|
| [teensy/lib/engine](teensy/lib/engine/README.md) | Picks a source (tone, synth, Bluetooth stream), renders 128-frame blocks, applies master gain |
| [teensy/lib/synth](teensy/lib/synth/README.md) | MicroDexed DX7 FM synth as plain C++, with sound settings and effects |
| [teensy/lib/fx](teensy/lib/fx/README.md) | Chorus, delay and reverb on float blocks, used by the synth |
| [teensy/lib/midi](teensy/lib/midi/README.md) | MIDI events, byte-stream parser, lock-free event queue |
| [teensy/lib/bridge_slave](teensy/lib/bridge_slave/README.md) | The Teensy side of the bridge: decodes frames, applies them to the engine and synth, builds replies |
| [shared/bridge](shared/bridge/README.md) | Bridge framing, CRC, packing, stream parser, transports |
