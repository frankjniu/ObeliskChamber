#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the native package's lighting helpers on Ubuntu 22.04. No system install.
set -euo pipefail
[ "$#" -eq 1 ] || { echo "usage: $0 <output prefix>" >&2; exit 2; }
prefix=$(realpath -m "$1")
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"

# The Ubuntu source archives provide the upstream code and distribution notices.
fetch() {
    local file=$1 hash=$2 project=${1%%_*}
    curl -fsSL --retry 3 "https://archive.ubuntu.com/ubuntu/pool/universe/${project:0:1}/$project/$file" -o "$file"
    echo "$hash  $file" | sha256sum -c -
    mkdir -p "$project"
    case "$file" in
        *.orig.tar.gz) tar -xf "$file" -C "$project" --strip-components=1 ;;
        *.debian.tar.xz) tar -xf "$file" -C "$project" debian/copyright ;;
    esac
}
fetch glslang_15.1.0.orig.tar.gz 4bdcd8cdb330313f0d4deed7be527b0ac1c115ff272e492853a6e98add61b4bc
fetch glslang_15.1.0-2~ubuntu0.24.04.2.debian.tar.xz 4a1421f9f57bcf573236dfbdee520db44b9a55d2dd9935773b09fe192ca2d5e4
fetch spirv-cross_2021.01.15+1.3.239.0.orig.tar.gz be1267736db2960a44a89875f680e015062e6f172ff6996633a882b93a088cf3
fetch spirv-cross_2021.01.15+1.3.239.0-1build1.debian.tar.xz 3a89d4de66478af5a578fc506036242c8b4df73b404e4374ff1837c25244ebb8

# SPIRV-Cross normally embeds the current time in its version string.
export SOURCE_DATE_EPOCH=0
export CXXFLAGS="${CXXFLAGS:-} -ffile-prefix-map=$work=."
cmake -G Ninja -S glslang -B glslang-build -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
    -DENABLE_OPT=OFF -DGLSLANG_TESTS=OFF -DGLSLANG_ENABLE_INSTALL=OFF
cmake --build glslang-build --target glslang-standalone -j "${NX_JOBS:-8}"
cmake -G Ninja -S spirv-cross -B cross-build -DCMAKE_BUILD_TYPE=Release \
    -DSPIRV_CROSS_FORCE_PIC=ON -DSPIRV_CROSS_CLI=ON -DSPIRV_CROSS_ENABLE_TESTS=OFF
cmake --build cross-build --target spirv-cross -j "${NX_JOBS:-8}"
install -Dm755 -s glslang-build/StandAlone/glslang "$prefix/bin/glslang"
install -Dm755 -s cross-build/spirv-cross "$prefix/bin/spirv-cross"
install -Dm644 glslang/debian/copyright "$prefix/share/doc/glslang-tools/copyright"
install -Dm644 spirv-cross/debian/copyright "$prefix/share/doc/spirv-cross/copyright"
