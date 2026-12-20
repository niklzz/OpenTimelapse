# Backlog

Rough order. Why things were decided lives in the commit history and docs/.

## Next

- **A real night run** from the phone through the guided mode; read the error log on the page in the morning, before
  plugging USB in. Auto exposure and the error log passed a live check indoors (2026-12-20).
- **Guided mode, stage 2: live view and focus** — done on the focus step (live view ~1 fps, tap → camera magnifier ×5.9,
  sharpness bar). Still to check on the phone and at night: is the live view of a dark sky usable, real frame rate.
  Live view on the framing step too (now only test shots there). Camera → box is ~230 KB/s after the TCP window fix;
  the camera is the limit now (a 64 KB window gives nothing more). Stage 1 (scenes, prep list,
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
