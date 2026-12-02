# OpenTimelapse

A small Wi-Fi box (ESP32-S3) that runs timelapses on its own: day, night, astro, day↔night ("holy grail").
Pick a mode on your phone, get a pre-flight check (RAW, MF, card, battery, exposure), press start, walk away.

Status: camera driver for Sony ZV-E10 works from a Mac (connect, read state, set ISO/shutter, capture + download
a reduced JPEG, Bulb). Timelapse logic and ESP32 firmware: not yet.

## Layout

```
drivers/            how to talk to a camera — the part you replace for another camera
  camera.h          the interface the timelapse core uses (~10 functions + capability flags)
  ptpip/            PTP over IP transport, vendor-neutral (Sony, Canon, Nikon speak it)
  sony/             Sony Alpha/ZV over Wi-Fi "PC Remote"; testdata/ = real camera replies for tests
platform/host/      `lapse` CLI for macOS/Linux: drive a real camera through the same driver
docs/cameras/       per-camera setup and protocol notes
tools/              exploration scripts: Python PTP/IP probe (reference for new drivers), gphoto2 USB probe
```

Planned: `core/` (presets, pre-flight, session, auto exposure, sun) — no hardware code, `platform/esp32/`
(Wi-Fi AP, web UI), `web/`, `profiles/` (sensor/lens data, JSON).

## Build and try (macOS / Linux)

```sh
make test                                  # parser checks against recorded camera replies
make && ./build/lapse <camera-ip> info     # state: mode, shutter, ISO, aperture, MF, RAW, card
./build/lapse <camera-ip> iso 3200
./build/lapse <camera-ip> shutter 10       # 1/250, 10, bulb
./build/lapse <camera-ip> capture -o frame.jpg
./build/lapse <camera-ip> capture 20 -o frame.jpg   # Bulb for 20 s (shutter must be Bulb)
```

The pairing GUID is read from `$LAPSE_GUID_FILE` (32 hex chars). Camera setup: `docs/cameras/<model>.md`.

## Adding a camera

1. Copy `drivers/sony/` to `drivers/<vendor>/` and implement `Camera` from `drivers/camera.h`.
   PTP/IP cameras reuse `drivers/ptpip/`; only vendor operations differ.
2. Report honestly in `caps()`: a camera that can only fire the shutter still gets interval shooting;
   modes that need more (auto exposure needs `frame`) are hidden.
3. Keep quirks inside the driver (timeouts, stepping, reconnect rules) and write them down in
   `docs/cameras/<model>.md`.
4. Record a real reply into `drivers/<vendor>/testdata/` and add a parser check to `make test`.
5. Test with the host CLI against the real camera, then open a PR with a line for the table below.

| Camera | Link | State / ISO / shutter | Capture + frame | Bulb | Notes |
|---|---|---|---|---|---|
| Sony ZV-E10 | Wi-Fi | ✅ | ✅ | ✅ | no focus drive, no clock set |

## License

MIT — see LICENSE.
