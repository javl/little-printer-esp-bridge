"""
Post-build script: merges bootloader, partition table, OTA data, and app into
a single binary suitable for esp-web-tools (which cannot patch flash params
on the fly like esptool can).
"""

Import("env")

import os
import subprocess


def merge_firmware(source, target, env):
    build_dir = env.subst("$BUILD_DIR")

    esptool = os.path.join(
        env.PioPlatform().get_package_dir("tool-esptoolpy"),
        "esptool.py",
    )

    output = os.path.join(build_dir, "merged-firmware.bin")

    cmd = [
        env.subst("$PYTHONEXE"), esptool,
        "--chip", "esp32c6",
        "merge_bin",
        "-o", output,
        "--flash_mode", "dio",
        "--flash_freq", "80m",
        "--flash_size", "4MB",
        "0x0",     os.path.join(build_dir, "bootloader.bin"),
        "0x8000",  os.path.join(build_dir, "partitions.bin"),
        "0xe000",  os.path.join(build_dir, "ota_data_initial.bin"),
        "0x10000", os.path.join(build_dir, "firmware.bin"),
    ]

    print(f"\nMerging firmware -> {output}")
    subprocess.run(cmd, check=True)
    print(f"Merged firmware written to {output}\n")


env.AddPostAction("$BUILD_DIR/firmware.bin", merge_firmware)
