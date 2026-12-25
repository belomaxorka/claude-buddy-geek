#!/usr/bin/env python3
"""Turn an arduino-cli output folder into release files.

    python tools/package.py build/release dist

Writes the four flash parts, one merged image for offset 0x0, checksums and
the ESP Web Tools manifest. Flashing the parts keeps settings and pairing;
flashing the merged image resets them.
"""
import hashlib, json, pathlib, re, shutil, sys

src, out = map(pathlib.Path, sys.argv[1:3])
root = pathlib.Path(__file__).resolve().parent.parent
version = re.search(r'BUDDY_VERSION "([^"]+)"', (root / "firmware/src/version.h").read_text()).group(1)
out.mkdir(parents=True, exist_ok=True)

PARTS = [(0x0, "firmware.ino.bootloader.bin", "bootloader.bin"),
         (0x8000, "firmware.ino.partitions.bin", "partitions.bin"),
         (0xE000, "boot_app0.bin", "boot_app0.bin"),
         (0x10000, "firmware.ino.bin", "firmware.bin")]

image = bytearray()
for offset, name, nice in PARTS:
    path = src / name
    if not path.exists():
        sys.exit(f"missing {path}")
    data = path.read_bytes()
    if len(image) > offset:
        sys.exit(f"{name} overlaps the previous part")
    image += b"\xff" * (offset - len(image)) + data
    shutil.copy(path, out / nice)

merged = f"claude-buddy-geek-{version}.bin"
(out / merged).write_bytes(image)
(out / "manifest.json").write_text(json.dumps({
    "name": "Claude Buddy for ESP32-C6-GEEK",
    "version": version,
    "new_install_prompt_erase": True,
    "builds": [{"chipFamily": "ESP32-C6",
                "parts": [{"path": n, "offset": o} for o, _, n in PARTS]}],
}, indent=2) + "\n", newline="\n")
files = sorted(p for p in out.iterdir() if p.suffix == ".bin")
(out / "SHA256SUMS").write_text("".join(f"{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.name}\n" for p in files), newline="\n")
print(version, merged, len(image), "bytes")
