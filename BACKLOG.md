# Backlog

Rough order. Why things were decided lives in the commit history and docs/.

## Next

- **Live check of auto exposure + error log** on the camera (card in, charged): the box's JPEG
  median against the same frame on a Mac, a short run with an aperture change mid-run, then a real night.
- **Guided mode, stage 2: live view and focus.** Live picture from the camera for framing (GetObject 0xFFFFC002),
  magnified centre + sharpness bar; try the camera's own focus magnifier over Wi-Fi. Stage 1 (scenes, prep list,
  test-shot exposure, "are you sure?", en/ru) is done and focuses from test shots.
- **Guided mode, stage 3: holy grail** — see below; the night → day scene waits for it.
- **Measure the ZV-E10 noise** (dark frames per ISO, script over the ARW) to replace the a6400-class numbers in
  `profiles/`. Check the lens is recognised from EXIF of the 2M JPEG.

## Later

- **Per-device Wi-Fi password.** Today every box uses `00000001`, and it is in this public repo. Derive one from
  the MAC (printed on the box), changeable on the page.
- **Holy grail, the rest.** Auto exposure during a run is in (`core/exposure.h`: holds the first frames' brightness).
  Still missing: a night that is darker than the day (a brightness curve instead of one level), Bulb beyond 30 s,
  deflicker data (EV per frame) for post.
- **ISO/shutter changes during a run wait for the current shot** (single-threaded web server), up to a Bulb
  exposure. Fine for now; a queue if it gets in the way.

## Watch

- After flashing, the Mac↔board USB link once hung (even esptool reset failed) while the box ran fine over Wi-Fi,
  and the camera did not rejoin until the USB cable was replugged. Suspect: `printf` blocking when nobody reads
  the USB console. Investigate if it happens again.
