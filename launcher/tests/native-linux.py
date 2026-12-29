# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise a native launcher binary or AppImage with no game files, network or display.

python3 tests/native-linux.py src-tauri/target/debug/fefw-launcher
The builder, shader tools and game are fixtures. The real launcher must choose
the Linux target, check the selected dump and run the game without a runner.
"""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile


def write(path, text, executable=False):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    if executable:
        path.chmod(0o755)


def test(binary, root):
    package, data, dump = root / "Linux beta", root / "Player data", root / "Dump ü"
    package.mkdir()
    app = package / "ObeliskChamber-launcher.AppImage"
    shutil.copy2(binary, app)
    tools = package / "tools"
    python = tools / "python/bin/python3"
    python.parent.mkdir(parents=True)
    python.symlink_to(sys.executable)
    for filename in ["libfefw_rt.a", "libfefw_rt.syslibs"]:
        write(tools / "build/sdk" / filename, "fixture")
    write(tools / "build/fefw_build.py", r"""
import json, os, sys, pathlib
assert os.environ["FEFW_TARGET"] == "linux" and "FEFW_ZIG" not in os.environ
if "--exefs" in sys.argv or "--check" not in sys.argv:   # Play checks the installed build without a dump
    assert pathlib.Path(sys.argv[sys.argv.index("--exefs")+1]) == pathlib.Path(os.environ["TEST_DUMP"]) / "exefs"
game = pathlib.Path(sys.argv[sys.argv.index("--game")+1])
if "--check" in sys.argv:
    current = not (game / "stale").exists()
    print(json.dumps({"current": current, "reason": "" if current else "The game files changed"}))
    sys.exit(0 if current else 3)
(game / "build").mkdir(exist_ok=True)
(game / "build/done.json").write_text("{}")
exe = game / "ObeliskChamber"
exe.write_text('#!/bin/sh\nset -eu\ntest "$NXRT_INI" = "$PWD/ObeliskChamber.ini"\ntest "$1" = "two words"\necho direct-launch\n')
exe.chmod(0o755)
""")
    write(tools / "shaders/extract_corpus.py", 'import sys, pathlib\npathlib.Path(sys.argv[sys.argv.index("--out")+1]).mkdir(parents=True)\n')
    write(tools / "shaders/lighting_edit.py", "")
    # Even a translation with no output shaders needs a results header and a status row.
    write(tools / "spirv_harness/spirv_harness", r"""#!/bin/sh
set -eu
mkdir -p "$4"
printf 'hash\tgroup\tstage\tstages_using\tstatus\nfixture\tg\tvs\t1\tunsupported\n' > "$4/results.tsv"
""", True)
    (dump / "exefs").mkdir(parents=True)
    (dump / "romfs").mkdir()
    for name in ["main", "sdk", "rtld", "subsdk0", "subsdk1", "subsdk2"]:
        (dump / "exefs" / name).write_bytes(b"NSO0" + bytes(100))
    env = dict(os.environ, APPIMAGE_EXTRACT_AND_RUN="1", RECOMPLAUNCHER="1",
               RECOMPLAUNCHER_DATA=str(data), NXRT_FS_ROMFS_FILES="0",
               TEST_DUMP=str(dump), FEFW_TARGET="windows", FEFW_ZIG="/missing")
    for name in ["APPIMAGE", "APPDIR", "NXRT_FS_SAVE_DIR", "NXRT_FS_MODS"]:
        env.pop(name, None)

    def run(*args, ok=True):
        result = subprocess.run([app, *args], cwd=root, env=env, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, timeout=90)
        assert (result.returncode == 0) == ok, result.stdout
        return result.stdout

    setup = ("--prepare", "--game", dump)
    play = ("--play", "two words")
    original = data / "save/account/legacy"
    write(original, "untouched")
    # Minimal format-1 base package with one empty directory. If extraction
    # starts, it replaces the previous unpack even though Setup later fails.
    archive = root / "replacement.nup"
    header, toc = bytearray(0x80), bytearray(0x30 + 0x40 + 0x18)
    struct.pack_into("<4s4xQQ", header, 0, b"NUP\x01", len(header), len(toc))
    struct.pack_into("<Q", header, 0x40, len(header) + len(toc))
    struct.pack_into("<4sIQQQ", toc, 0, b"TOC\x01", 1, 1, 0, len(toc))
    archive.write_bytes(header + toc)
    previous = data / "nup_dump/base/romfs/previous"
    write(previous, "keep")
    for windows_file in [data / "ObeliskChamber.exe", package / "fefw_rt.dll", tools / "build/sdk/fefw_rt.lib"]:
        write(windows_file, "fixture")
        assert "mixed with a Windows build" in run(*setup, ok=False)
        assert "mixed with a Windows build" in run("--prepare", "--game", archive, ok=False)
        assert previous.read_text() == "keep"
        assert not (data / "nup_dump/.nup_done").exists()
        assert not list(data.glob("*.layout")) and not (data / "save.lock").exists()
        assert original.read_text() == "untouched"
        windows_file.unlink()

    dll = data / "mods/Mixed/exefs/Plugin.DLL"
    write(dll, "fixture")
    write(data / "mods/Mixed/romfs/data", "keep")
    assert "Plugin.DLL" in run(*setup, ok=False)
    assert not (data / "build").exists()
    shutil.move(data / "mods/Mixed", root / "Mixed")
    assert "Ready to play" in run(*setup)
    assert "Already built" in run(*setup)
    assert not (package / "ObeliskChamber.ini").exists()
    assert "Z:/" not in (data / "ObeliskChamber.ini").read_text()
    assert "direct-launch" in run(*play)
    (data / "stale").touch()
    assert "Set up" in run(*play, ok=False)
    shutil.move(root / "Mixed", data / "mods/Mixed")
    assert "Plugin.DLL" in run(*play, ok=False)
    assert (data / "mods/Mixed/romfs/data").read_text() == "keep"
    shutil.move(data / "mods/Mixed", root / "Mixed")
    game = data / "ObeliskChamber"
    shutil.copy2("/bin/sh", game)   # not sleep: where the coreutils are one program, a copy under another name does nothing
    with subprocess.Popen([game, "-c", "read line"], stdin=subprocess.PIPE) as child:
        try:
            assert "game is running" in run(*setup, ok=False)
        finally:
            child.terminate()
    print("Native prepare, repeat, play, stale build and mixed-mod refusal passed")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="oc-linux-") as folder:
        test(Path(sys.argv[1]).resolve(), Path(folder))
