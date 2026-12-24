#!/usr/bin/env python3
"""Hostile requests against a running camera: python3 test/attack.py ADDRESS
Passes when the worker process is still the same one afterwards (its uptime log has no restart)."""
import socket
import sys
import time
import urllib.request

HOST = sys.argv[1]


def log():
    for _ in range(20):
        try:
            return urllib.request.urlopen(f"http://{HOST}/api/log", timeout=3).read().decode()
        except OSError:
            time.sleep(0.5)
    sys.exit("FAIL: the camera does not answer")


def send(port, data):
    with socket.create_connection((HOST, port), 4) as s:
        s.settimeout(2)
        s.sendall(data)
        try:
            s.recv(200)
        except OSError:
            pass


before = log().count("child ended")

# lengths that wrap around when something is added to them
for port, request in ((80, b"GET / HTTP/1.1\r\n"), (554, b"OPTIONS * RTSP/1.0\r\nCSeq: 1\r\n")):
    for length in (2147483647, 2147483600, 4294967295, -1):
        send(port, request + b"Content-Length: %d\r\n\r\n" % length)

# many requests, replies never read: the camera must stop accepting them
s = socket.create_connection((HOST, 80))
s.setblocking(False)
sent, start = 0, time.time()
while time.time() - start < 6 and sent < 3_000_000:
    try:
        sent += s.send(b"GET /nope HTTP/1.1\r\n\r\n" * 200)
    except BlockingIOError:
        time.sleep(0.02)
    except OSError:
        break
s.close()

# a client that asks to close still gets its picture and its stream
for path in ("/snapshot.jpg", "/stream/main.mp4"):
    with socket.create_connection((HOST, 80), 4) as s:
        s.settimeout(8)
        s.sendall(b"GET %s HTTP/1.1\r\nConnection: close\r\n\r\n" % path.encode())
        got = 0
        while got < 5000 and (data := s.recv(4096)):
            got += len(data)
    if got < 5000:
        sys.exit(f"FAIL: {path} with Connection: close sent only {got} bytes")

# channel numbers outside one byte
with socket.create_connection((HOST, 554), 4) as s:
    s.settimeout(3)
    s.sendall(b"SETUP rtsp://x/main/track0 RTSP/1.0\r\nCSeq: 1\r\nTransport: RTP/AVP/TCP;interleaved=-1\r\n\r\n")
    if b"interleaved=0-1" not in s.recv(500):
        sys.exit("FAIL: a negative channel was accepted")

crashes = log().count("child ended") - before
print(f"{crashes} crashes, {sent} request bytes taken without reading replies")
sys.exit(crashes > 0 or sent >= 3_000_000)
