#!/usr/bin/env python3
"""
Sync built PlatformIO firmware binaries and ESP Web Tools manifests in tools/.

Reads FIRMWARE_VERSION from include/config.h (unless overridden with --version),
copies bootloader.bin, partitions.bin, and firmware.bin from .pio/build/<env>/
into tools/bin/<env>/ (and tools/ root for sticky), and updates "version" in
every tools/manifest*.json file.
"""

import argparse
import json
import re
import shutil
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CONFIG_H = REPO_ROOT / "include" / "config.h"
PIO_BUILD = REPO_ROOT / ".pio" / "build"
TOOLS_DIR = REPO_ROOT / "tools"
TOOLS_BIN = TOOLS_DIR / "bin"

TARGETS = [
    "seeed_reterminal_sticky",
    "seeed_reterminal_e1001",
    "seeed_reterminal_e1002",
    "seeed_reterminal_e1003",
    "seeed_reterminal_e1004",
    "elecrow_crowpanel_43",
    "seeed_xiao_esp32c6_led",
    "seeed_xiao_esp32s3_led",
    "seeed_xiao_esp32c3_led",
]

BIN_FILES = ("bootloader.bin", "partitions.bin", "firmware.bin")


def read_firmware_version() -> str:
    text = CONFIG_H.read_text(encoding="utf-8")
    m = re.search(r'#define\s+FIRMWARE_VERSION\s+"([^"]+)"', text)
    if not m:
        raise RuntimeError(f"Could not find FIRMWARE_VERSION in {CONFIG_H}")
    return m.group(1)


def main() -> int:
    parser = argparse.ArgumentParser(description="Update tools/ web flasher binaries and manifests.")
    parser.add_argument("--version", help="Override firmware version (default: read from include/config.h)")
    args = parser.parse_args()

    version = args.version or read_firmware_version()
    print(f"[webflasher] Updating binaries and manifests for v{version}")

    for env in TARGETS:
        src_dir = PIO_BUILD / env
        dst_dir = TOOLS_BIN / env
        dst_dir.mkdir(parents=True, exist_ok=True)
        for fname in BIN_FILES:
            src = src_dir / fname
            if not src.exists():
                print(f"[webflasher] ERROR: Missing build artifact: {src}", file=sys.stderr)
                return 1
            shutil.copy2(src, dst_dir / fname)
        print(f"  ✓ Copied {env} -> tools/bin/{env}/")

    # Keep legacy root binaries in sync with seeed_reterminal_sticky (used by tools/manifest.json)
    sticky_src = PIO_BUILD / "seeed_reterminal_sticky"
    for fname in BIN_FILES:
        shutil.copy2(sticky_src / fname, TOOLS_DIR / fname)
    print("  ✓ Copied seeed_reterminal_sticky -> tools/ root")

    # Update version in all manifest*.json files
    manifests = sorted(TOOLS_DIR.glob("manifest*.json"))
    for manifest_path in manifests:
        data = json.loads(manifest_path.read_text(encoding="utf-8"))
        data["version"] = version
        manifest_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        print(f"  ✓ Updated {manifest_path.name} -> version {version}")

    print(f"[webflasher] Done! {len(TARGETS)} targets and {len(manifests)} manifests updated to v{version}.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
