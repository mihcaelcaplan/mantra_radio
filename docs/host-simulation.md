# Host simulation

Plan: run both firmwares, and the SPI bridge between them, as normal programs on a laptop. No emulators.

## Why

- No emulator runs the Teensy 4.1 well, and none model the SGTL5000 audio shield.
- Both firmwares are plain C++. Only a few small layers depend on the hardware.
- Turnaround is fast. Debuggers, sanitizers and unit tests all work as usual.

## Shape

```
 esp32 firmware                          teensy firmware
 ┌──────────────┐                        ┌──────────────┐
 │ app logic    │                        │ audio engine │
 │   bridge  ───┼──── Transport ─────────┼─── bridge    │
 └──────────────┘                        └──────────────┘
   on hardware: SPI master                 on hardware: SPI slave
   on host:     socket / in-memory queue   on host:     socket / in-memory queue
```

- **Bridge:** framing, message types, CRC and flow control in plain C++, shared by both sides. It talks only to a small `Transport` interface.
- **Transport:** one version backed by real SPI, one backed by a socket or in-memory queue.
- **ESP32 on host:** a WAV file stands in for Bluetooth audio. Real sockets run the web server.
- **Teensy on host:** the Teensy Audio library is mostly portable C++ and runs unchanged. Only the I2S output is swapped out (see below).

## Audio out: cut at I2S

On the board, the Teensy sends audio to the SGTL5000 codec over I2S, and sets volume and similar controls over I2C. The simulator cuts the signal at the same place:

- **I2S output:** a host version of `AudioOutputI2S` writes the exact frames the codec would get to stdout or a pipe: raw PCM, 16-bit signed little-endian, stereo interleaved, 44.1 kHz, in 128-sample blocks. Everything upstream of I2S is the real code.
- **I2C control:** a stub `AudioControlSGTL5000` logs calls like `volume()` and applies the gain in software.
- **Player:** any raw-PCM player will do, for example:

  ```sh
  ./teensy_sim | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -
  # or: ./teensy_sim | play -t raw -r 44100 -e signed -b 16 -c 2 -
  ```

  Add `| tee out.raw` before the player to keep a recording for tests.

## Rules

- Keep hardware calls behind thin interfaces. Keep logic free of `#ifdef`s.
- The bridge code never includes `SPI.h` or anything Arduino-specific.
- Clock drift is a minor concern. The SPI link is much faster than audio rate, so the Teensy can pull blocks whenever its I2S output needs them. That leaves only the small mismatch between the phone's Bluetooth clock and the Teensy's I2S clock: tens of ppm, a couple of samples per second. A buffer of a few hundred ms plus an occasional dropped or repeated sample covers it. No resampler needed. The simulator can add a fixed ppm offset to check this.

## Still needs real hardware

- Teensy SPI slave timing, DMA and chip-select edges
- Real clock drift
- Wiring and signal integrity
