#!/usr/bin/env python3
"""profiles/tz.json: time zone -> [lat, lon] of its main city, from the tz database's zone.tab.
The page uses it to guess where the box is (sunrise times) until the user gives coordinates.
usage: make_tz.py [/usr/share/zoneinfo/zone.tab] > profiles/tz.json"""
import json, re, sys

def iso6709(s):  # +DDMM[SS]+DDDMM[SS] -> (lat, lon)
    lat, lon = re.match(r"([+-]\d+)([+-]\d+)$", s).groups()
    def deg(v, d):
        sign, v = (-1 if v[0] == "-" else 1), v[1:]
        parts = [v[:d], v[d:d + 2], v[d + 2:d + 4] or "0"]
        return sign * (int(parts[0]) + int(parts[1]) / 60 + int(parts[2]) / 3600)
    return round(deg(lat, 2), 1), round(deg(lon, 3), 1)

def main(path):
    out = {}
    for line in open(path):
        if line.startswith("#") or not line.strip():
            continue
        f = line.rstrip("\n").split("\t")
        out[f[2]] = list(iso6709(f[1]))
    return out

if __name__ == "__main__":
    assert iso6709("+554521+0373704") == (55.8, 37.6)   # Moscow
    assert iso6709("+404251-0740023") == (40.7, -74.0)  # New York
    assert iso6709("-3352+15113") == (-33.9, 151.2)     # Sydney, no seconds
    print(json.dumps(main(sys.argv[1] if len(sys.argv) > 1 else "/usr/share/zoneinfo/zone.tab"), separators=(",", ":")))
