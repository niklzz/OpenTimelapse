# Sony ZV-E10 (first generation)

Driver: `drivers/sony/` (Wi-Fi PTP/IP, Sony SDIO protocol 3.00). Tested with firmware 2.0x, Sigma 16mm F1.4 DC DN.

## Camera setup (once)

All menus are buttons + wheel; the ZV-E10 menu is not touch.

1. **Network → Ctrl w/ Smartphone → Off.** While it is on, the USB/PC-remote items are greyed out.
2. **Network → PC Remote Function → PC Remote: On**, connection method **Wi-Fi Access Point**.
3. **Network → Wi-Fi Settings → Access Point Set.**: join the controller's Wi-Fi (or your home Wi-Fi for development).
   "Priority connection: On".
4. **PC Remote Function → Still Img. Save Dest.: PC+Camera**, **Save Image Size (PC): 2M**.
   The card gets the original (RAW+JPEG), the controller gets a 1616×1080 JPEG (~250 KB) for analysis.
   The driver sets both on connect (an original JPEG does not fit the ESP32's 2 MB PSRAM).
5. **Pairing**: PC Remote Function → Pairing, then connect from the controller with its GUID and confirm on the camera.
   The camera remembers the GUID; later connections need no pairing. Reportedly Sony keeps only one pairing
   (reset = factory reset), so keep the GUID file. Alternative: "connect without pairing" in the same menu.
6. Set the date/time by hand (it resets to 2021-01-01 when the clock battery is empty).
7. Shoot in **M** with **MF**: in AF the camera refuses to fire when focus can't lock (night sky).
   The driver switches there on connect, from movie mode too.

## Protocol notes

| What | ZV-E10 behaviour |
|---|---|
| Handshake | SDIOConnect 1, 2 → GetExtDeviceInfo(0x12C, 1) → SDIOConnect 3 → PriorityMode (0xD25A) = 1 |
| Protocol 2.00 (asked with 0xC8) | no value lists; ISO/shutter only ±1 step via 0x9207, a step lands 0.3–3 s later and a step sent meanwhile is lost |
| Protocol 3.00 (asked with 0x12C) | value lists for ISO, shutter, aperture; set directly via 0x9205 in ~0.3–1.5 s. ±1 steps answer 0x2019 (busy) |
| Property list (0x9209) | protocol 3.00 enums carry two lists: all values, then currently settable |
| Shutter value | `(numerator << 16) \| denominator`, 0 = Bulb. 1/250 = 0x000100FA, 10" = 0x0064000A |
| ISO value | ISO number; 0xFFFFFF = Auto; high byte = multi-frame NR flags |
| Capture | ignored for ~3 s after the session opens (libgphoto2 waits too). Press: 0xD2C1 = 2, 0xD2C2 = 2; release: 1, 1 (u16 via 0x9207). Image ready when 0xD215 has bit 0x8000 → GetObject 0xFFFFC001 |
| Bulb | hold 0xD2C2 = 2 for the exposure. EXIF records a nominal "1 s" |
| Battery | 0% with a dummy battery (no level reported) |
| Session hang | after an aborted session the camera resets new connections until power-cycled. Always CloseSession |
| 0x9280/0x9281 | sent by libgphoto2 over PTP/IP; the ZV-E10 hangs on it — don't send |
| Live view | GetObject 0xFFFFC002 → JPEG 1024×680 (~125 KB, starts at FF D8); also HTTP on port 60152 (URL in the property list) |
| Focus magnifier | 0xD254 (u64, set via 0x9205): high 32 bits = magnification ×10 (0x0A ×1.0, 0x3B ×5.9, 0x75 ×11.7), low 32 bits = `x << 16 \| y`, centre of the magnified area on a 640×480 grid (0x014000F0 = 320,240 = centre); low word 0xFFFFFFFF = keep position. Works over Wi-Fi in MF: the camera screen **and** the live view JPEG (still 1024×680) show the magnified area. ×5.9 ≈ 1:1 with the sensor. Turns itself off after 2–3 s (camera menu "Focus Magnif. Time"), so set it again right before each live view frame. Reads back as magnification 0 after a reconnect. Setting 0xFFFFFFFF (off) was refused and the camera dropped the session. No separate magnifier buttons (0xD2CB/0xD2CC are not in the control list); MF Assist magnification from turning the ring shows on the camera screen only, not in live view (tested 2026-12-20) |
| Controls (0x9202, second list) | D2C1 C2 C3 C7 C8 C9 CA CD CE CF D0 D1 D2 D5 D6 D7 D8 D9 DA DB DC DD DF E0 E1 E4 E5 E6 E8. Sending GetExtDeviceInfo again mid-session made the camera close the connection |
| Focus drive | not working with Sigma 16mm F1.4: over Wi-Fi 0xD2D1 (±7, i16) and 0xD2D7/0xD2D8 (press 2/1) are listed and answered OK/busy, but the lens doesn't move (live view unchanged). Over USB 0xD2D1 range is 0–0. Untested with a Sony lens |
| Mode / focus | 0x500E program (u32): 1 = still M; movie modes 0x7805x, S&Q 0x9805x — all settable, the ZV-E10 has no dial. 0x500A focus (u16): 1 = MF, 2 AF-S, 0x8004 AF-C. Movie → M over Wi-Fi works (tested 2026-12-08) |
| File format | 0xD253 (u8): 1 RAW, 2 RAW+JPEG, 3 JPEG; set to RAW+JPEG on connect |
| PC save | 0xD222 (u16) save destination: 0x01 PC, 0x10 card, 0x11 PC+card. 0xD268 (u8) PC image size: 1 original, 2 = 2M. Codes as in libgphoto2 |
| Not available | date/time set (0xD223 accepted, ignored) |
