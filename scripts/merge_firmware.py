"""
Post-build script: merges bootloader, partition table, OTA data, and app into
a single binary suitable for esp-web-tools (which cannot patch flash params
on the fly like esptool can).

Also copies merged-firmware.bin and a generated manifest.json to output/ at
the project root, ready to serve with esp-web-tools.
"""

Import("env")

import json
import os
import re
import shutil
import subprocess


def read_firmware_version(project_dir):
    config_h = os.path.join(project_dir, "src", "config.h")
    with open(config_h) as f:
        for line in f:
            m = re.match(r'^\s*#define\s+FIRMWARE_VERSION\s+"([^"]+)"', line)
            if m:
                return m.group(1)
    return "unknown"


def merge_firmware(source, target, env):
    build_dir = env.subst("$BUILD_DIR")
    project_dir = env.subst("$PROJECT_DIR")

    esptool = os.path.join(
        env.PioPlatform().get_package_dir("tool-esptoolpy"),
        "esptool.py",
    )

    merged_bin = os.path.join(build_dir, "merged-firmware.bin")

    cmd = [
        env.subst("$PYTHONEXE"), esptool,
        "--chip", "esp32c6",
        "merge_bin",
        "-o", merged_bin,
        "--flash_mode", "dio",
        "--flash_freq", "80m",
        "--flash_size", "4MB",
        "0x0",      os.path.join(build_dir, "bootloader.bin"),
        "0x8000",   os.path.join(build_dir, "partitions.bin"),
        "0x10000",  os.path.join(build_dir, "ota_data_initial.bin"),
        "0x20000",  os.path.join(build_dir, "firmware.bin"),
    ]

    print(f"\nMerging firmware -> {merged_bin}")
    subprocess.run(cmd, check=True)

    output_dir = os.path.join(project_dir, "output")
    os.makedirs(output_dir, exist_ok=True)

    output_bin = os.path.join(output_dir, "merged-firmware.bin")
    shutil.copy2(merged_bin, output_bin)
    print(f"Copied to {output_bin}")

    version = read_firmware_version(project_dir)
    manifest = {
        "name": "Little Printer ESP Bridge",
        "version": version,
        "funding_url": "https://github.com/sponsors/javl",
        "new_install_prompt_erase": False,
        "builds": [
            {
                "chipFamily": "ESP32-C6",
                "parts": [
                    {"path": "https://jaspervanloenen.com/lp_esp32-c6_firmware/download.php?file=merged-firmware.bin", "offset": 0}
                ]
            }
        ]
    }

    manifest_path = os.path.join(output_dir, "manifest.json")
    with open(manifest_path, "w") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")
    print(f"Manifest written to {manifest_path}\n")


env.AddPostAction("$BUILD_DIR/firmware.bin", merge_firmware)
