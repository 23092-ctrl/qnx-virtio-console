#!/usr/bin/env python3
"""The host end of the codelab: connects to port 0 and waits for the driver's greeting, then sends
lines and times how long each takes to come back upper-cased. Start it before the driver: QEMU
drops what the guest writes while no one is connected.

    python3 host-echo.py [count]        (default 200)
"""
import os, socket, statistics, sys, time

count = int(sys.argv[1]) if len(sys.argv) > 1 else 200
s = socket.socket(socket.AF_UNIX)
s.connect(os.path.expanduser("~/qnx-vm/console.sock"))

def line():
    buf = b""
    while not buf.endswith(b"\n"):
        buf += s.recv(256)
    return buf

print("waiting for the driver...", flush=True)
print("from QNX:", line().decode().strip())
s.settimeout(5)
rtts = []
for i in range(count):
    msg = f"ping {i}\n".encode()
    t = time.perf_counter()
    s.sendall(msg)
    assert line() == msg.upper(), "wrong echo"
    rtts.append((time.perf_counter() - t) * 1e6)
rtts.sort()
print(f"{count} lines echoed: round trip median {statistics.median(rtts):.0f} us, "
      f"p99 {rtts[int(0.99 * (count - 1))]:.0f} us")
