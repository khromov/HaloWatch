"""Music for the Halo player: files (ogg, mp3, wav — anything ffmpeg reads) → one image for a flash partition.

Usage:
  python3 tools/halo_music.py HaloWatch [--flash] [--port PORT]
    reads HaloWatch/assets/music.conf (lines: track  file  "Title"  "Artist"), writes build/music/HaloWatch.bin;
    --flash writes it into the "ffat" partition (0x610000: partition scheme app3M_fat9M_16MB) — the firmware itself is
    not touched.
    Needs ffmpeg; for --flash — esptool (pip install esptool, or the one from the Arduino ESP32 core).

Sound: ffmpeg → mono 22,050 Hz, everything below 120 Hz cut (the small speaker doesn't play it, yet it eats the volume
headroom), every track brought to one loudness (loudnorm: −14 LUFS, peaks no higher than −1.5 dB) → IMA ADPCM, 4 bits
per sample (blocks of 256 bytes: a 4-byte header — the first sample and the step, then 504 samples, the low nibble
first; that is how ffmpeg adpcm_ima_wav writes them). 22,050 Hz × 4 bits = 11 KB per second: the 9.9 MB partition
holds about 15 minutes.

Image: a 4 KB header — "HWM1", version, track count, sample rate, block size, samples per block; 128 bytes per
track: offset from the start of the partition, bytes, samples, title (56 bytes of UTF-8), artist (56). Each track
starts on a 64 KB boundary (the board maps it into memory in 64 KB pages: esp_partition_mmap).
"""
import glob
import os
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RATE, BLOCK = 22050, 256
SPB = (BLOCK - 4) * 2 + 1  # samples per block
PART_OFFSET, PART_SIZE = 0x610000, 0x9E0000  # "ffat" in app3M_fat9M_16MB (16 MB flash of the AMOLED-1.8)
def find_esptool():
    for name in ("esptool", "esptool.py"):
        if shutil.which(name):
            return [shutil.which(name)]
    homes = ["~/Library/Arduino15", "~/.arduino15", os.path.join(os.environ.get("LOCALAPPDATA", ""), "Arduino15")]
    for h in homes:
        hits = sorted(glob.glob(os.path.join(os.path.expanduser(h), "packages/esp32/tools/esptool_py/*/esptool*")))
        if hits:
            return [hits[-1]]
    try:
        import esptool  # noqa: F401
        return [sys.executable, "-m", "esptool"]
    except ImportError:
        sys.exit("esptool not found: pip install esptool")


def find_port():
    if "--port" in sys.argv:
        return sys.argv[sys.argv.index("--port") + 1]
    hits = sorted(glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/ttyACM*"))
    if not hits:
        sys.exit("board not found — pass --port (e.g. --port COM5 on Windows)")
    return hits[0]


def read_conf(path):
    tracks = []
    for line in open(path, encoding="utf-8"):
        line = line.strip()
        if not line.startswith("track"):  # empty lines and comments (#)
            continue
        parts = shlex.split(line, comments=True)
        if len(parts) < 4:
            sys.exit(f"music.conf: expected track file \"title\" \"artist\": {line}")
        tracks.append((parts[1], parts[2], parts[3]))
    return tracks


def cut(text, limit=55):
    """UTF-8 of at most limit bytes, cut between characters (the board keeps 56 bytes: these and a zero)."""
    return text.encode("utf-8")[:limit].decode("utf-8", "ignore").encode("utf-8")


def encode(src):
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "a.wav")
        af = "highpass=f=120,loudnorm=I=-14:TP=-1.5:LRA=11"
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", src, "-ac", "1", "-ar", str(RATE), "-af", af,
                        "-c:a", "adpcm_ima_wav", "-block_size", str(BLOCK), out], check=True)
        data = open(out, "rb").read()
    # WAV: find fmt (check the format) and data
    pos, fmt, body = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        if cid == b"fmt ":
            fmt = struct.unpack_from("<HHIIHH", data, pos + 8)
        elif cid == b"data":
            body = data[pos + 8:pos + 8 + size]
        pos += 8 + size + (size & 1)
    tag, ch, rate, _, align, _ = fmt
    if tag != 0x11 or ch != 1 or rate != RATE or align != BLOCK:
        sys.exit(f"{src}: ffmpeg gave the wrong format: {fmt}")
    body = body[: len(body) // BLOCK * BLOCK]  # an incomplete last block — dropped
    return body, len(body) // BLOCK * SPB


def main():
    args = [a for i, a in enumerate(sys.argv[1:], 1) if not a.startswith("--") and sys.argv[i - 1] != "--port"]
    if not args:
        sys.exit(__doc__)
    sketch = os.path.abspath(args[0])
    name = os.path.basename(sketch.rstrip("/"))
    tracks = read_conf(os.path.join(sketch, "assets", "music.conf"))
    if not tracks:
        sys.exit("no tracks in music.conf")
    head = bytearray(4096)
    struct.pack_into("<4sHHIHH", head, 0, b"HWM1", 1, len(tracks), RATE, BLOCK, SPB)
    blob = bytearray()
    off = 0x10000
    for i, (f, title, artist) in enumerate(tracks):
        body, samples = encode(os.path.join(sketch, f))
        t, a = cut(title), cut(artist)
        struct.pack_into("<III56s56s", head, 16 + i * 128, off, len(body), samples, t, a)
        blob += b"\xff" * (off - 0x10000 - len(blob)) + body
        print(f"  {title} — {artist}: {int(samples / RATE) // 60}:{int(samples / RATE) % 60:02d}, {len(body) / 1024:.0f} KB")
        off = (0x10000 + len(blob) + 0xFFFF) & ~0xFFFF
    image = bytes(head) + b"\xff" * (0x10000 - len(head)) + bytes(blob)
    if len(image) > PART_SIZE:
        sys.exit(f"the image, {len(image) / 1e6:.1f} MB, is bigger than the partition ({PART_SIZE / 1e6:.1f} MB)")
    os.makedirs(os.path.join(ROOT, "build", "music"), exist_ok=True)
    path = os.path.join(ROOT, "build", "music", name + ".bin")
    open(path, "wb").write(image)
    print(f"{len(tracks)} tracks, {len(image) / 1e6:.1f} MB → {path}")
    if "--flash" in sys.argv:
        # After writing — a watchdog reset: the usual RTS reset leaves the AMOLED-1.8 in download mode
        subprocess.run(find_esptool() + ["--chip", "esp32s3", "--port", find_port(), "--baud", "921600", "--after",
                                         "watchdog-reset", "write_flash", hex(PART_OFFSET), path], check=True)


if __name__ == "__main__":
    main()
