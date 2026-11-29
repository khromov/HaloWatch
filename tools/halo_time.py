"""Set the watch's clock (and the board's real-time clock) from this computer's local time.

Usage:
  python3 tools/halo_time.py [--port PORT]
Needs pyserial (it comes with esptool: pip install esptool). The firmware must be running (not in download mode).
"""
import glob
import sys
import time

import serial


def find_port():
    if "--port" in sys.argv:
        return sys.argv[sys.argv.index("--port") + 1]
    hits = sorted(glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/ttyACM*"))
    if not hits:
        sys.exit("board not found — pass --port (e.g. --port COM5 on Windows)")
    return hits[0]


def main():
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = find_port(), 115200, 0.2
    # The ESP32-S3's USB serial resets the chip when RTS is high while DTR is low: the port opens with both high, then
    # RTS goes low first — never that state, no reset (pyserial's own order would reset the board on every connect)
    s.dtr = s.rts = True
    s.open()
    s.rts = False
    s.dtr = False
    s.reset_input_buffer()
    # Wait for the start of the next second, so the board gets it exactly
    time.sleep(1 - time.time() % 1)
    s.write(time.strftime("time %Y-%m-%d %H:%M:%S\n").encode())
    out, end = b"", time.time() + 1.5
    while time.time() < end:
        out += s.read(1024)
    for line in out.decode("utf-8", "replace").splitlines():
        if line.startswith(("clock:", "time:")):
            print(line)
    s.close()


if __name__ == "__main__":
    main()
