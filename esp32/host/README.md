# ESP32 host sim

The ESP32's side of the bridge, run on a laptop. `esp32_sim` is the SPI master. A WAV file (or a sine) stands in for A2DP. Audio arrives in real time, smoothly or in bursts, goes through the 16 KB hold buffer and `FramePacker`, and is sent as fast as the Teensy's credit allows. It runs the `link.hello` handshake and prints the telemetry it gets back.

Until `teensy_sim` has a `--bridge` input, `dummy_peer` plays the Teensy. It runs the real audio engine (`teensy/lib/engine`, unmodified) on a simulated I2S clock, so the fifo fill, underruns and drift corrections it reports are the engine's own.

```sh
make -C esp32/host check              # smooth and 60 ms bursts; fails on handshake, hold drops or underruns
make -C esp32/host run BURST=60       # 10 s with per-second telemetry
./build/dummy_peer --pcm | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -   # hear it
./build/esp32_sim --in song.wav --burst 60 --seconds 20
```

| `esp32_sim` option | Meaning |
|---|---|
| `--sock PATH` | Unix socket of the peer (default `/tmp/mantra_bridge.sock`) |
| `--in FILE` | 16-bit PCM WAV, 44.1 kHz, mono or stereo (default: 440 Hz sine) |
| `--burst MS` | Deliver audio in bursts every MS ms, like A2DP after radio gaps (default: smooth) |
| `--seconds S` | Stop after S seconds (default 10) |
| `--quiet` | Summary only |

Not done yet: reliable batches (`stream.control`, `midi.event` and the param messages), reconnect handshake beyond `link.hello`, and the real ESP32 SPI master (ESP-IDF, `spi_device_polling_transmit`).
