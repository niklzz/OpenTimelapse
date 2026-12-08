#!/usr/bin/env python3
"""Scene brightness over a night from Sony ARW files (needs rawpy, numpy, pillow).

usage: night_curve.py <dcim_dir> <out.csv> [--since "2026:12:03 02:00"]
Per frame: exposure from the paired JPG's EXIF, linear raw stats of the sky (top 45%)
and ground (bottom 40%), and ev_need = EV100 that would put the sky median at TARGET.
ev_need is what an auto-exposure / Holy Grail ramp must follow.
"""
import csv, math, sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import numpy as np
import rawpy
from PIL import Image

TARGET = 0.18  # sky median as a fraction of raw full scale (~2.5 EV under clip)
CLIP = 16000


def stats(arw: Path):
    ex = Image.open(arw.with_suffix(".JPG")).getexif()
    e = ex.get_ifd(0x8769)
    t, f, iso, when = float(e[0x829A]), float(e[0x829D]), int(e[0x8827]), e[0x9003]
    with rawpy.imread(str(arw)) as r:
        a = r.raw_image_visible
        black, white = r.black_level_per_channel[0], r.white_level
        pat = r.raw_pattern  # 0=R 1=G 2=B 3=G2
        plane = {int(pat[y, x]): a[y::2, x::2] for y in (0, 1) for x in (0, 1)}
    g, rr, bb = plane[1], plane[0], plane[2]
    h, w = g.shape
    x0 = w // 50  # window frame on the left edge
    norm = lambda p: (p.astype(np.float32) - black) / (white - black)
    sky, ground = (slice(0, int(h * .45)), slice(x0, w)), (slice(int(h * .6), h), slice(x0, w))
    sky_m = float(np.median(norm(g[sky])))
    ev_used = math.log2(f * f / t) - math.log2(iso / 100)
    ev_need = ev_used + math.log2(max(sky_m, 1e-5) / TARGET) if 0.002 < sky_m < 0.85 else None
    return dict(
        file=arw.name, time=when, t=t, iso=iso, f=f, ev_used=round(ev_used, 2),
        sky_med=round(sky_m, 5), ground_med=round(float(np.median(norm(g[ground]))), 5),
        p999=round(float(np.percentile(norm(g), 99.9)), 4),
        clip_pct=round(100 * float((g >= CLIP).mean()), 3),
        sky_rg=round(float(np.median(norm(rr[sky])) / max(sky_m, 1e-6)), 3),
        sky_bg=round(float(np.median(norm(bb[sky])) / max(sky_m, 1e-6)), 3),
        ev_need=None if ev_need is None else round(ev_need, 2),
    )


def main():
    src, out = Path(sys.argv[1]), sys.argv[2]
    since = sys.argv[sys.argv.index("--since") + 1] if "--since" in sys.argv else ""
    files = sorted(src.glob("*.ARW"))
    with ProcessPoolExecutor(6) as ex:
        rows = [r for r in ex.map(stats, files, chunksize=4) if r["time"] >= since]
    with open(out, "w", newline="") as fh:
        wr = csv.DictWriter(fh, fieldnames=list(rows[0]))
        wr.writeheader()
        wr.writerows(rows)
    print(f"{len(rows)} frames -> {out}")


if __name__ == "__main__":
    main()
