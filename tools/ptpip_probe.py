#!/usr/bin/env python3
"""Minimal PTP/IP client for Sony ZV-E10 (Wi-Fi PC Remote), step by step.
Reference for the ESP32 port. Usage: python3 tools/ptpip_probe.py <camera_ip>
GUID is persisted in v01_out/ptpip_guid.txt: the camera remembers it after pairing."""
import socket, struct, sys, uuid, pathlib

if len(sys.argv) < 2 and __name__ == "__main__":
    sys.exit("usage: python3 tools/ptpip_probe.py <camera-ip>")
IP = sys.argv[1] if len(sys.argv) > 1 else ""
GUIDF = pathlib.Path(__file__).resolve().parent.parent / "v01_out" / "ptpip_guid.txt"  # repo root, git-ignored
GUIDF.parent.mkdir(exist_ok=True)
if not GUIDF.exists():
    GUIDF.write_text(uuid.uuid4().hex)
GUID = bytes.fromhex(GUIDF.read_text().strip())


def recvn(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise ConnectionError("closed by camera")
        b += c
    return b


def recv_pkt(s):
    ln, typ = struct.unpack("<II", recvn(s, 8))
    return typ, recvn(s, ln - 8)


def send_pkt(s, typ, body=b""):
    s.sendall(struct.pack("<II", 8 + len(body), typ) + body)


tid = 0
def op(s, code, *params, data_out=None):
    """PTP operation; returns (response_code, params, data_in). data_out -> host-to-camera data phase."""
    global tid
    tid += 1
    send_pkt(s, 6, struct.pack("<IHI", 2 if data_out is not None else 1, code, tid)
             + b"".join(struct.pack("<I", p) for p in params))
    if data_out is not None:
        send_pkt(s, 9, struct.pack("<IQ", tid, len(data_out)))
        send_pkt(s, 12, struct.pack("<I", tid) + data_out)
    data = b""
    while True:
        typ, b = recv_pkt(s)
        if typ in (10, 12):           # data / end data: tid + payload
            data += b[4:]
        elif typ == 9:                # start data: tid + total len
            pass
        elif typ == 7:                # response: code, tid, params
            rc, _ = struct.unpack("<HI", b[:6])
            return rc, struct.unpack(f"<{(len(b)-6)//4}I", b[6:]), data
        else:
            print("  unexpected pkt type", typ, b.hex())


def step(name):
    print(f"--> {name}", flush=True)


def connect(ip=IP):
    """Init both channels, OpenSession, Sony SDIO handshake. Returns (cmd, ev) sockets."""
    step("init command channel")
    cmd = socket.create_connection((ip, 15740), timeout=30)
    send_pkt(cmd, 1, GUID + "astrohelper\0".encode("utf-16-le") + struct.pack("<I", 0x00010000))
    typ, b = recv_pkt(cmd)
    if typ != 2:
        sys.exit(f"  INIT_FAIL type={typ} reason={b[:4].hex()} (1 = not paired / rejected)")
    conn = struct.unpack("<I", b[:4])[0]
    print("  ACK, conn", conn, "camera", b[20:].decode("utf-16-le", "ignore").strip("\0"))

    step("init event channel")
    ev = socket.create_connection((ip, 15740), timeout=30)
    send_pkt(ev, 3, struct.pack("<I", conn))
    typ, b = recv_pkt(ev)
    print("  event type", typ, "(4 = ACK)")

    step("OpenSession")
    rc, _, _ = op(cmd, 0x1002, 1)
    print(f"  rc=0x{rc:04x} (2001 = OK)")

    step("GetDeviceInfo")
    rc, _, data = op(cmd, 0x1001)
    print(f"  rc=0x{rc:04x}, {len(data)} bytes")

    # Sony "SDIO connect" handshake, same order libgphoto2 uses
    for ph in (1, 2):
        step(f"Sony SDIOConnect phase {ph}")
        rc, _, _ = op(cmd, 0x9201, ph, 0, 0)
        print(f"  rc=0x{rc:04x}")
    step("Sony GetExtDeviceInfo (ask protocol 3.00 = 0x12C)")
    rc, _, data = op(cmd, 0x9202, 0x12C, 1)
    print(f"  rc=0x{rc:04x}, {len(data)} bytes")
    step("Sony SDIOConnect phase 3")
    rc, _, _ = op(cmd, 0x9201, 3, 0, 0)
    print(f"  rc=0x{rc:04x}")
    step("PriorityMode = application")
    print(f"  rc=0x{op(cmd, 0x9205, 0xD25A, data_out=bytes([1]))[0]:04x}")

    return cmd, ev


def ptp_str(t):
    """PTP string: u8 char count incl. NUL, UTF-16LE."""
    return bytes([len(t) + 1]) + (t + "\0").encode("utf-16-le")


if __name__ == "__main__":
    cmd, ev = connect()
    step("GetAllExtDevicePropInfo (all camera settings)")
    rc, _, data = op(cmd, 0x9209)
    print(f"  rc=0x{rc:04x}, {len(data)} bytes  <- this is what the ESP32 polls")

    step("CloseSession")
    print(f"  rc=0x{op(cmd, 0x1003)[0]:04x}")
