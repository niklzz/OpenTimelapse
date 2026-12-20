# OpenTimelapse

A small Wi-Fi box (ESP32-S3) that runs timelapses on its own: day, night, astro, day↔night ("holy grail").
Pick a mode on your phone, get a pre-flight check (RAW, MF, card, battery, exposure), press start, walk away.

Status: camera driver for Sony ZV-E10 works from a Mac (connect, read state, set ISO/shutter, capture + download
a reduced JPEG, Bulb). ESP32-S3 firmware: Wi-Fi access point for the camera and a phone page (state, ISO, shutter, test shot),
same driver, tested with the camera; on connect it puts the camera into still M, MF, RAW+JPEG, PC+card saving, 2M for PC.
Interval timelapse runs on the box by itself (the phone can leave) and goes on after a power loss.
Guided mode (en/ru): pick a scene (stars, city at night, clouds by day, night → day), tick the prep list, say until
when (night scenes default to the next dawn at your place) and how often, take test shots — the box picks aperture,
shutter and ISO for that scene, interval, lens and camera, and asks "are you sure?" when you leave the recipe.
Focus by hand with live view: tap a point, the camera's focus magnifier shows it at ~1:1, a bar shows sharpness.
Auto exposure during a run holds the brightness of the first frames (shutter first, then ISO, ≤ 1/3 EV a frame);
errors of a run are kept by kind (both checked on the camera indoors). Holy grail (night darker than day, Bulb > 30 s): not yet.

## Layout

```
drivers/            how to talk to a camera — the part you replace for another camera
  camera.h          the interface the timelapse core uses (~10 functions + capability flags)
  ptpip/            PTP over IP transport, vendor-neutral (Sony, Canon, Nikon speak it)
  sony/             Sony Alpha/ZV over Wi-Fi "PC Remote"; testdata/ = real camera replies for tests
platform/host/      `lapse` CLI for macOS/Linux: drive a real camera through the same driver
platform/esp32/     ESP-IDF firmware (ESP32-S3 SuperMini): access point, phone page, USB console
docs/cameras/       per-camera setup and protocol notes
core/               no hardware code: auto exposure during a run
profiles/           what the box knows: scenes (recipe, limits, why), lenses, cameras — JSON, en + ru
tools/              exploration scripts: Python PTP/IP probe (reference for new drivers), gphoto2 USB probe
```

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

## ESP32 firmware

ESP-IDF v6.1 (`~/esp/esp-idf`, `./install.sh esp32s3`; on macOS also `brew install cmake ninja`).
The pairing GUID is baked in at build time from `$LAPSE_GUID_FILE` (default `v01_out/ptpip_guid.txt`).

```sh
cd platform/esp32
bash -c '. ~/esp/esp-idf/export.sh && idf.py build flash monitor'   # export.sh wants bash
```

The box starts a Wi-Fi network `OpenTimelapse` (password `00000001`, test default). Connect the camera to it, then
join it with a phone: the page opens by itself (captive portal; or `http://192.168.4.1`): camera state, ISO, shutter,
test shot; the page also sets the box clock. Pick the camera in the device list once: the box remembers its MAC
(until then, the camera is the client that never opened the page). Same actions in the USB console:
`info`, `iso 3200`, `shutter 1/250`, `aperture 2`, `capture [bulb_s]`, `clients`, `camera <mac|none>`,
`lapse <interval_s> <frames> [bulb_s]` / `lapse stop` / `lapse`, `place <lat,lon|none>`, `mem`.

Timelapse: set interval and frame count on the page, start, walk away. The box shoots on its own, start to start;
a failed slot is retried on the next one (with a fresh camera session). The run is kept in NVS, so after a power loss
the box goes on where it stopped. Come back with the phone to see progress and the latest frame.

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
