#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Internal to make-release-linux.sh --native. Only ever populate a fresh package.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SDK=$1 STAGE=$2 PKG=$3
# Check before staging the SDK. Ubuntu 22.04's glslangValidator is a different build.
for tool in spirv-cross glslang; do
    command -v "$tool" >/dev/null || {
        echo "Missing $tool on PATH. Build the native shader tools as described in docs/BUILDING.md." >&2
        exit 1
    }
done
mkdir "$PKG" "$STAGE/sdk" "$STAGE/sdk/licenses"

# Take the runtime and its licences only. The SDK may be inside a developer's
# build directory. Never copy that tree or accept a Windows import library.
for file in fefw_rt_api.h fefw_stub.cpp fefw_hle.cpp fefw_fma.c fefw_hle_build.h; do
    diff -q --strip-trailing-cr "$ROOT/game-build/fefw/src/$file" "$SDK/$file"
    cp "$SDK/$file" "$STAGE/sdk/"
done
test -s "$SDK/libfefw_rt.syslibs"
ar t "$SDK/libfefw_rt.a" > "$STAGE/runtime-members"
grep -q 'fefw_main.cpp.o' "$STAGE/runtime-members" || { echo "The native runtime is missing fefw_main.cpp.o" >&2; exit 1; }
# The assembler records absolute source names in ELF file symbols. Remove
# those and the debug sections from the staged archive only, keeping the
# symbols and relocations the player's final link needs.
objcopy --strip-debug --enable-deterministic-archives "$SDK/libfefw_rt.a" "$STAGE/sdk/libfefw_rt.a"
ar t "$STAGE/sdk/libfefw_rt.a" | cmp "$STAGE/runtime-members" -
cp "$SDK/libfefw_rt.syslibs" "$STAGE/sdk/"
cp -r "$ROOT/game-build/fefw/third_party/zstd" "$STAGE/sdk/"
cp "$SDK"/licenses/LICENSE.*.txt "$STAGE/sdk/licenses/"
for file in "$SDK"/licenses/PATENTS.*.txt; do
    if [ -f "$file" ]; then cp "$file" "$STAGE/sdk/licenses/"; fi
done
"$ROOT/game-build/scripts/stage_release_linux.sh" "$STAGE/sdk" "$PKG"
cp "$ROOT/game-build/release/BUNDLED_TOOLS-linux-native.txt" "$PKG/licenses/BUNDLED_TOOLS.txt"

# Include Linux executables for the lighting edit, together with the notices
# from the distribution that provided them.
mkdir "$PKG/tools/shaders/bin"
for tool in spirv-cross glslang; do
    binary=$(command -v "$tool")
    install -m755 "$binary" "$PKG/tools/shaders/bin/$tool"
    package=$tool
    if [ "$tool" = glslang ]; then package=glslang-tools; fi
    cp "$(dirname "$binary")/../share/doc/$package/copyright" "$PKG/licenses/LICENSE.$tool.txt"
done
test -s "$PKG/fonts/DejaVuSans.ttf"
test -s "$PKG/locales/zh.ini"

# Keep the common manifest's input and preference schema. The managed
# install owns the tools, while the generated game and saves live in data.
python3 - "$ROOT/recomplauncher.json" "$PKG/recomplauncher.json" <<'PY'
import json, pathlib, sys
source, dest = map(pathlib.Path, sys.argv[1:])
m = json.loads(source.read_text(encoding="utf-8").replace("{install}", "{data}"))
del m["system"]["windows"]
for step in ("prepare", "start"):
    m[step]["program"] = ["ObeliskChamber-launcher.AppImage"]
m["prepare"]["done"] = ["{data}/ObeliskChamber"]
m["settings"] = [s for s in m["settings"] if s["id"] != "frame_gen"]
scaler = next(s for s in m["settings"] if s["id"] == "upscaler")
scaler["help"] = "Choose built-in temporal smoothing or bilinear scaling."
scaler["choices"] = [c for c in scaler["choices"] if c["set"]["dlss/upscaler"] in ("taau", "bilinear")]
dest.write_text(json.dumps(m, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
PY
