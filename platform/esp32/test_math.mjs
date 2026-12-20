// Checks the page's exposure knowledge (the <script id="math"> block) against profiles/timelapse.json.
// Run: node platform/esp32/test_math.mjs (part of `make test`)
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";

const root = new URL("../../", import.meta.url);
const html = readFileSync(new URL("platform/esp32/main/index.html", root), "utf8");
const M = new Function(html.match(/<script id="math">([\s\S]*?)<\/script>/)[1] + "\nreturn LapseMath;")();
const P = JSON.parse(readFileSync(new URL("profiles/timelapse.json", root), "utf8"));
const cam = P.cameras["sony-zv-e10"], scene = id => P.scenes.find(s => s.id == id);
const near = (a, b, eps = 0.05) => assert.ok(Math.abs(a - b) <= eps, `${a} != ${b}`);

// NPF for the Sigma 16mm at f/2 on a 3.92 µm sensor: (35*2 + 30*3.92) / 16 = 11.7 s
near(M.npf(16, 2, 3.92), 11.73);

// lens: known profile by focal + widest aperture, otherwise rules of thumb
const sigma = M.lensFor(P, 16, 1.4);
assert.equal(sigma.id, "sigma-16-f14-dc-dn");
const other = M.lensFor(P, 35, 1.8);
assert.equal(other.id, "generic");
near(other.f_stars, 2.5);

// stars, frame too dark (median 10% vs aim 30%): shutter stops at the NPF limit (17.6 s -> 15 s on the list),
// ISO stops at "good" (3200); the rest is offered: more ISO or a longer shutter, each with its price
const isos = [100, 200, 400, 800, 1600, 3200, 6400, 12800];
const apertures = [1.4, 1.6, 1.8, 2, 2.2, 2.5, 2.8, 4, 5.6, 8, 11, 16];
const dark = M.expose(scene("stars"), cam, sigma, { t: 10, iso: 1600, f: 2, median: 0.10 }, { isos, apertures });
assert.equal(dark.f, 2);
assert.equal(dark.t, 15);
assert.equal(dark.iso, 3200);
assert.ok(dark.short > 0.4);
assert.deepEqual(dark.offers.map(o => o.why), ["iso", "shutter"]);
assert.equal(dark.offers[0].iso, 6400);   // capped at max_useful
assert.ok(dark.offers[1].t > 15);

// stars, exposure already right: nothing changes
const right = M.expose(scene("stars"), cam, sigma, { t: 15, iso: 3200, f: 2, median: 0.30 }, { isos, apertures });
near(right.delta, 0, 0.01);
assert.deepEqual([right.t, right.iso, right.f], [15, 3200, 2]);

// clouds by day, frame far too bright: shorter shutter, ISO stays at base
const bright = M.expose(scene("clouds"), cam, sigma, { t: 1 / 250, iso: 100, f: 5.6, median: 0.95 }, { isos, apertures });
assert.equal(bright.iso, 100);
assert.ok(bright.t < 1 / 250);
assert.ok(bright.delta < -1);

// a clipped frame says so (the measure is unreliable)
assert.ok(M.expose(scene("stars"), cam, sigma, { t: 1, iso: 100, f: 2, median: 0 }, { isos, apertures }).clipped);

// "are you sure?": wide open for stars, past NPF, ISO past "good", interval too short for the exposure
assert.deepEqual(M.checks(scene("stars"), cam, sigma, { f: 1.4, t: 15, iso: 3200 }, 18), ["aperture"]);
assert.deepEqual(M.checks(scene("stars"), cam, sigma, { f: 2, t: 25, iso: 6400 }, 20), ["shutter", "iso", "interval"]);
assert.deepEqual(M.checks(scene("stars"), cam, sigma, { f: 2, t: 15, iso: 3200 }, 18), []);

// long exposure NR from timing: 10 s exposure ready in ~11 s = off, ~21 s = on; short exposures can't tell
assert.equal(M.nrOn(10, 11.2), false);
assert.equal(M.nrOn(10, 21), true);
assert.equal(M.nrOn(15, 31.5), true);
assert.equal(M.nrOn(1 / 250, 2), null);
assert.equal(M.nrOn(10, -1), null);

// dawn: central St Petersburg (59.94, 30.31), from 18:00 MSK on 8 Dec 2026 -> sunrise ~09:55 MSK next day,
// civil dawn about 50 min earlier, astronomical over 2 h earlier
const evening = Date.UTC(2026, 11, 8, 15, 0);  // 18:00 MSK
const msk = ms => new Date(ms + 3 * 3600e3).toISOString().slice(11, 16);
const rise = M.nextDawn(evening, 59.94, 30.31, -0.833);
assert.equal(new Date(rise + 3 * 3600e3).getUTCDate(), 9);
assert.ok(msk(rise) >= "09:40" && msk(rise) <= "10:05", "sunrise " + msk(rise));
const civil = M.nextDawn(evening, 59.94, 30.31, -6), astro = M.nextDawn(evening, 59.94, 30.31, -18);
assert.ok(rise - civil > 40 * 60e3 && rise - civil < 70 * 60e3, "civil " + msk(civil));
assert.ok(rise - astro > 2 * 3600e3, "astro " + msk(astro));
assert.ok(M.nextDawn(rise + 60e3, 59.94, 30.31, -0.833) - rise > 23 * 3600e3);  // just after sunrise: tomorrow's
assert.equal(M.nextDawn(Date.UTC(2026, 11, 21), 78.2, 15.6, -0.833), null);  // Svalbard polar night: none in the next days
// equator at the March equinox: sunrise ~06:05 UTC at longitude 0
const eq = M.nextDawn(Date.UTC(2026, 2, 20, 0), 0, 0, -0.833);
assert.ok(Math.abs(eq - Date.UTC(2026, 2, 20, 6, 5)) < 10 * 60e3, new Date(eq).toISOString());

// coordinates as Maps copies them
assert.deepEqual(M.coords("59.94, 30.31"), { lat: 59.94, lon: 30.31 });
assert.deepEqual(M.coords(" -33.86;151.2 "), { lat: -33.86, lon: 151.2 });
assert.deepEqual(M.coords("59.94° 30.31°"), { lat: 59.94, lon: 30.31 });
assert.equal(M.coords("95, 30"), null);
assert.equal(M.coords("Moscow"), null);

// median: region "top" looks at the sky half only
const w = 4, h = 4, px = new Uint8ClampedArray(w * h * 4);
for (let i = 0; i < w * h; i++) px.fill(i < 8 ? 200 : 0, 4 * i, 4 * i + 3);  // top half bright, bottom black
near(M.median(px, w, h, "top"), 200 / 255, 0.01);
near(M.median(px, w, h, "all"), 0, 0.01);

// EXIF: a minimal JPEG with an Exif block (little-endian TIFF): 1/250 s, f/2, ISO 3200, 16 mm
const tiff = new DataView(new ArrayBuffer(102));
const put = (o, ...u16) => u16.forEach((v, k) => tiff.setUint16(o + 2 * k, v, true));
const put32 = (o, ...u32) => u32.forEach((v, k) => tiff.setUint32(o + 4 * k, v, true));
put(0, 0x4949, 42); put32(4, 8);                                      // header, IFD0 at 8
put(8, 1); put(10, 0x8769, 4); put32(14, 1, 26, 0);                    // IFD0: one entry, Exif IFD at 26
put(26, 4);                                                           // Exif IFD: 4 entries from 28
const ent = (i, tag, type, v) => { put(28 + 12 * i, tag, type); put32(32 + 12 * i, 1, v); };
ent(0, 0x829A, 5, 78);                                                // ExposureTime -> rational at 78
ent(1, 0x829D, 5, 86);                                                // FNumber -> rational at 86
ent(2, 0x8827, 3, 3200);                                              // ISO, inline
ent(3, 0x920A, 5, 94);                                                // FocalLength -> rational at 94
put32(78, 1, 250, 2, 1, 16, 1);                                       // 1/250, 2/1, 16/1
const body = new Uint8Array(tiff.buffer);
const app1 = [0xFF, 0xE1, (body.length + 8) >> 8, (body.length + 8) & 255, 0x45, 0x78, 0x69, 0x66, 0, 0];
const jpeg = new Uint8Array([0xFF, 0xD8, ...app1, ...body, 0xFF, 0xD9]).buffer;
const ex = M.exif(jpeg);
near(ex.t, 1 / 250, 1e-9);
near(ex.f, 2);
assert.equal(ex.iso, 3200);
near(ex.focal, 16);
assert.deepEqual(M.exif(new Uint8Array([0xFF, 0xD8, 0xFF, 0xD9]).buffer), {});  // no Exif: empty, no throw

console.log("page math: ok");
