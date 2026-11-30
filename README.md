# mantra radio

Monorepo for the mantra radio hardware.

| Folder    | Target                              | Role                                              |
|-----------|-------------------------------------|---------------------------------------------------|
| `teensy/` | Teensy 4.1 + Audio Shield (SGTL5000)| Audio engine                                      |
| `esp32/`  | ESP32 (classic)                     | Connectivity: Bluetooth audio in, WiFi (phase 2)  |

Each folder is a standalone PlatformIO project. Build and flash from inside it:

```sh
cd teensy   # or esp32
pio run -t upload
pio device monitor
```

## Docs

- [Host simulation](docs/host-simulation.md): running both boards and the SPI bridge as normal programs on a laptop.
