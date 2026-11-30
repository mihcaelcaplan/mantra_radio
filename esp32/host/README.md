# ESP32 host sim

The ESP32's side of the bridge, run on a laptop. `esp32_sim` is the SPI master. A WAV file (or a sine) stands in for A2DP. Audio arrives in real time, smoothly or in bursts, goes through the 32 KB (186 ms) hold buffer and `FramePacker`, and is sent as fast as the Teensy's credit allows. It runs the `link.hello` handshake and prints the telemetry it gets back.

Until `teensy_sim` has a `--bridge` input, `dummy_peer` plays the Teensy. It runs the real audio engine (`teensy/lib/engine`, unmodified) on a simulated I2S clock, so the fifo fill, underruns and drift corrections it reports are the engine's own.

```sh
make -C esp32/host check              # vs dummy_peer, virtual time: smooth, bursts, peer reset, version mismatch
make -C esp32/host e2e                # vs the real teensy_sim --bridge, virtual time (needs its --virtual)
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
| `--virtual` | Simulated time: fixed steps, 0.82 ms per transfer, `sim.clock` in every frame (give `dummy_peer --virtual` too). Same result however loaded the machine is; used by `make check`. |

What the sim does from docs/bridge/:
- `link.hello` handshake; a major version mismatch stops the link and sends `link.error` 1
- 500 ms without a good frame: hand-shake again
- `link.hello` after the handshake (beyond the 2-transfer echo): peer reset, hand-shake again
- One reliable batch in flight: `stream.control start` after every handshake, resent with the same `rseq` until acked
- Credit from a stale reply (a repeated `seq`, i.e. a backstop re-send) is ignored

Not done yet: `midi.event` and the `engine.*`, `synth.*`, `fx.*` messages (the batch path is there; nothing generates them yet), `link.error` 2 and 3 handling, and the real ESP32 SPI master (ESP-IDF, `spi_device_polling_transmit`). Message ids and bodies come from `shared/bridge/src/bridge/protocol.h`.
