#!/usr/bin/env python3
"""Assemble the GitHub Pages site: web flasher + Wi-Fi update manifest.

  python3 tools/make_site.py --version 0.1.0 --dist dist --base-url https://homohabilis.github.io/CaccaGotchi --out site

Expects in --dist: caccagotchi-<variant>-merged.bin, caccagotchi-<variant>-app.bin and
caccagotchi-<variant>-assets.bin for variant in v1, v2. Writes:
  site/index.html                 flasher page (esptool-js; WebUSB on Android, Web Serial on computers)
  site/usb-test.html              read-only USB test page
  site/flashread.js               chunked, verified flash backup
  site/vendor/                    esptool-js and web-serial-polyfill (Apache-2.0)
  site/firmware/manifest.json     Wi-Fi update manifest read by the firmware
  site/firmware/*.bin             images
"""
import argparse
import json
import shutil
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# build.name of each variant = BOARD_NAME the firmware looks up in the manifest
BOARD_NAMES = {"v1": "esp32-s3-epaper-1.54-v1", "v2": "esp32-s3-epaper-1.54-v2"}
OTA_VARIANTS = {"v2"}  # V1's 4 MB partition table has no OTA slots


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--version", required=True)
    p.add_argument("--dist", required=True)
    p.add_argument("--base-url", required=True)
    p.add_argument("--out", required=True)
    a = p.parse_args()
    dist, out = Path(a.dist), Path(a.out)
    fw = out / "firmware"
    fw.mkdir(parents=True, exist_ok=True)
    base = a.base_url.rstrip("/")

    ota = {"version": a.version, "builds": {}}
    for variant, board in BOARD_NAMES.items():
        merged = dist / f"caccagotchi-{variant}-merged.bin"
        app = dist / f"caccagotchi-{variant}-app.bin"
        shutil.copy(merged, fw / merged.name)
        shutil.copy(app, fw / app.name)
        if variant in OTA_VARIANTS:
            entry = {"version": a.version, "url": f"{base}/firmware/{app.name}"}
            assets = dist / f"caccagotchi-{variant}-assets.bin"
            if assets.exists():
                # App updates never touch the assets partition (wake word model, sounds), so
                # the firmware compares this header (file count, checksum, length) with its own.
                shutil.copy(assets, fw / assets.name)
                _, checksum, length = struct.unpack("<III", assets.read_bytes()[:12])
                entry["assets"] = {"url": f"{base}/firmware/{assets.name}",
                                   "checksum": checksum, "length": length}
            ota["builds"][board] = entry
    (fw / "manifest.json").write_text(json.dumps(ota, indent=2))

    html = (ROOT / "web" / "index.html").read_text().replace("__VERSION__", a.version)
    (out / "index.html").write_text(html)
    shutil.copy(ROOT / "web" / "usb-test.html", out / "usb-test.html")
    shutil.copy(ROOT / "web" / "flashread.js", out / "flashread.js")
    shutil.copytree(ROOT / "web" / "vendor", out / "vendor", dirs_exist_ok=True)
    (out / ".nojekyll").write_text("")
    print(f"site written to {out}")


if __name__ == "__main__":
    main()
