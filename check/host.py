"""Local 90 Hz WXR7/WXR8 peer for Wine smoke tests."""
import math
import select
import signal
import socket
import struct
import time

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind(("127.0.0.1", 7278))
port = ("127.0.0.1", 7872)
period = 1_000_000_000 // 90
recenter = frame = 0
pairs = []
running = False


def center(*_):
    global recenter
    recenter += 1


def response(now):
    global frame
    frame = frame % 254 + 1
    header = struct.pack("<4s12f4I", b"WXR\7", *([0.] * 8), .064, 95, 93, 90,
                         frame, recenter, 0, len(pairs))
    poses = b"".join(struct.pack("<ii14f", a, b, 0, 0, 0, 0, 0, 0, 1, 3, 0, 0, 0, 0, 0, 0)
                     for a, b in pairs)
    eyes = []
    for sign in (-1, 1):
        eyes += [.032 * sign, 0, 0, 0, sign * math.sin(.02), 0, math.cos(.02),
                 -.83 + sign * .07, .83 + sign * .07, .84, -.78]
    extra = struct.pack("<4sI3q24f", b"WXR\10", 31 | (15 << 16), now + period,
                        period, period, 2.5, 2, *eyes)
    return header + poses + extra


def request(values):
    global running, pairs
    if values[0] == "H":
        print("Haptics", *values[1:], flush=True)
        return
    if len(values) < 4:
        return
    running = True
    if len(values) < 7:
        pairs = []
        return
    offset = 7 + int(values[6]) * 9
    offset += 1 + int(values[offset]) * 10
    pairs = [(int(values[i]), int(values[i + 1])) for i in
             range(offset + 1, offset + 1 + 2 * int(values[offset]), 2)]


signal.signal(signal.SIGUSR1, center)
due = time.monotonic_ns()
print("WXR8 peer ready", flush=True)
while True:
    if select.select([sock], [], [], max(0, due - time.monotonic_ns()) / 1e9)[0]:
        request(sock.recv(65535).decode("ascii").split())
    now = time.monotonic_ns()
    if now >= due:
        if running:
            sock.sendto(response(now), port)
        due = max(due + period, now + 1000)
