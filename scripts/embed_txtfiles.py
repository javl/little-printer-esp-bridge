"""
Pre-build script: generates .S assembly stubs for EMBED_TXTFILES entries.

PlatformIO's SCons build system cannot generate these itself; without them
it fails immediately with "Source not found" before Ninja ever runs.
"""

Import("env")

import os
import re
import subprocess

build_dir   = env.subst("$BUILD_DIR")
project_dir = env.subst("$PROJECT_DIR")

cmake_bin = os.path.join(
    env.PioPlatform().get_package_dir("tool-cmake"), "bin", "cmake"
)
embed_script = os.path.join(
    env.PioPlatform().get_package_dir("framework-espidf"),
    "tools", "cmake", "scripts", "data_file_embed_asm.cmake",
)

cmakelists_path = os.path.join(project_dir, "src", "CMakeLists.txt")
with open(cmakelists_path) as f:
    content = f.read()

match = re.search(r"EMBED_TXTFILES\s+(.*?)(?=\n\s*\))", content, re.DOTALL)
if not match:
    Return()

embedded_files = re.findall(r'"([^"]+)"', match.group(1))

for rel_path in embedded_files:
    data_file   = os.path.join(project_dir, "src", rel_path)
    source_file = os.path.join(build_dir, os.path.basename(rel_path) + ".S")

    if os.path.exists(source_file) and \
       os.path.getmtime(source_file) >= os.path.getmtime(data_file):
        continue

    os.makedirs(build_dir, exist_ok=True)
    subprocess.run(
        [cmake_bin,
         "-D", f"DATA_FILE={data_file}",
         "-D", f"SOURCE_FILE={source_file}",
         "-D", "FILE_TYPE=TEXT",
         "-P", embed_script],
        check=True,
    )
    print(f"embed_txtfiles: generated {os.path.basename(source_file)}")
