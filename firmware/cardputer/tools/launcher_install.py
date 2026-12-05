#!/usr/bin/env python
"""Install (or, with --overwrite, update) an app image into M5Launcher 3.x through its USB serial console.

Resets the chip over the USB-Serial-JTAG RTS line, waits for the launcher's
splash beacon, then runs `flash firmware <name> <size>` and streams the image
in 2048-byte chunks, waiting for an ACK after every chunk.
Nothing is streamed until the launcher has answered with `READY <size>`.
The port comes from CARDPUTER_PORT (default /dev/cu.usbmodem101).
"""
import os
import sys
import time

import serial

PORT = os.environ.get("CARDPUTER_PORT", "/dev/cu.usbmodem101")
IMAGE = sys.argv[1]
NAME = sys.argv[2] if len(sys.argv) > 2 else "Yandex Music"
PAD_TO = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x1A0000
LISTEN_AFTER = float(sys.argv[4]) if len(sys.argv) > 4 else 20.0

data = open(IMAGE, "rb").read()
if len(data) > PAD_TO:
    sys.exit(f"image {len(data)} bytes is larger than the padded size {PAD_TO}")
data += b"\xFF" * (PAD_TO - len(data))
size = len(data)
print(f"image {IMAGE}: {os.path.getsize(IMAGE)} bytes, sending {size} bytes as {NAME!r}")


def open_port(deadline):
    while time.time() < deadline:
        if os.path.exists(PORT):
            try:
                return serial.Serial(PORT, 115200, timeout=0.1)
            except OSError as exc:
                print("open:", exc)
        time.sleep(0.05)
    return None


NO_RESET = "--no-reset" in sys.argv
MODE = "overwrite" if "--overwrite" in sys.argv else "firmware"


def reopen(deadline):
    s = open_port(deadline)
    if not s:
        sys.exit("serial port never came back")
    return s


# 1. Reset the chip through the USB-Serial-JTAG auto-reset lines (RTS -> EN),
#    unless the device already sits in the launcher menu (--no-reset).
t_reset = time.time()
if not NO_RESET:
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = PORT, 115200, 0.1
    s.dtr = s.rts = True          # both asserted = idle for the auto-reset logic
    s.open()
    s.dtr = False                 # RTS=1, DTR=0 -> EN low
    time.sleep(0.2)
    s.rts = False                 # EN high -> boots like after the reset button
    try:
        s.close()
    except OSError:
        pass
    while time.time() - t_reset < 5 and os.path.exists(PORT):
        time.sleep(0.05)
    time.sleep(0.3)
s = reopen(t_reset + 20)
print(f"port open after {time.time() - t_reset:.1f}s")

# 2. Make sure the launcher console is listening, then start the flash command.
buf = b""
ready_sent = False
t0 = time.time()
if NO_RESET:
    s.write(b"version\n")
    s.flush()
while time.time() - t0 < 12:
    try:
        buf += s.read(4096)
    except (OSError, serial.SerialException) as exc:
        print("read failed, reopening:", exc)
        s = reopen(time.time() + 10)
        continue
    text = buf.decode("utf-8", "replace")
    if not ready_sent and ("Press the button to enter the Launcher" in text or "Launcher " in text):
        cmd = f'flash {MODE} "{NAME}" {size}\n'
        s.write(cmd.encode())
        s.flush()
        ready_sent = True
        print(f"[{time.time() - t_reset:.1f}s] sent: {cmd.strip()}")
        buf = b""
        continue
    if ready_sent and f"READY {size}" in text:
        break
    if not ready_sent and ("Hermes" in text or "sd_diskio" in text or "Yandex Music standalone" in text):
        print("Another app owns the serial port; nothing was sent. Last output:")
        print(text[:800])
        sys.exit(2)
    if ready_sent and "ERR" in text:
        print("launcher refused:", text[:500])
        sys.exit(3)
else:
    print("timeout waiting for the launcher; last output:")
    print(buf.decode("utf-8", "replace")[:1200])
    sys.exit(4)

print(f"[{time.time() - t_reset:.1f}s] launcher ready, streaming")
CHUNK = 2048
written = 0
pending = b""
t_chunk = time.time()
while written < size:
    s.write(data[written:written + CHUNK])
    s.flush()
    want = written + min(CHUNK, size - written)
    while True:
        pending += s.read(4096)
        text = pending.decode("utf-8", "replace")
        if f"ACK {want}/{size}" in text:
            pending = b""
            break
        if "ERR" in text:
            print("launcher error while streaming:", text[:500])
            sys.exit(5)
        if time.time() - t_chunk > 10:
            print("chunk timeout; last output:", text[:500])
            sys.exit(6)
        time.sleep(0.005)
    written = want
    t_chunk = time.time()
    if written % (256 * 1024) < CHUNK or written == size:
        print(f"  {written}/{size} bytes, {time.time() - t_reset:.1f}s")

tail = b""
t0 = time.time()
while time.time() - t0 < 8:
    tail += s.read(4096)
    text = tail.decode("utf-8", "replace")
    if "OK flashed" in text or "ERR" in text:
        break
    time.sleep(0.05)
print("launcher:", tail.decode("utf-8", "replace").strip()[-400:])
if b"OK flashed" not in tail:
    sys.exit(7)
try:
    s.close()
except OSError:
    pass

# 3. The launcher reboots into the new app; show what it prints.
time.sleep(0.5)
s = open_port(time.time() + 20)
if not s:
    sys.exit("installed, but the serial port did not come back")
print(f"--- new firmware output ({LISTEN_AFTER:.0f}s) ---")
t0 = time.time()
out = b""
while time.time() - t0 < LISTEN_AFTER:
    try:
        out += s.read(4096)
    except (OSError, serial.SerialException) as exc:
        print("read:", exc)
        break
s.close()
print(out.decode("utf-8", "replace")[:3000])
