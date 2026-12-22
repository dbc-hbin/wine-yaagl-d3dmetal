# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
# ─── How to run ───
# Invoked by build-wine-arm64.py on its private Wine staging tree.
"""Collect the native ARM64 runtime inputs before installing signed GPTK files."""

from __future__ import annotations

import re
import shutil
import subprocess
from collections.abc import Callable
from pathlib import Path
from typing import Final

LoadCommands = Callable[[Path], tuple[list[str], list[str], str | None]]

# Wine creates these elements at runtime, outside the Mach-O dependency graph.
PLUGINS: Final = (
    "coreelements app playback typefindfunctions audioconvert audioresample "
    "audioparsers videoconvertscale videofilter videoparsersbad deinterlace "
    "isomp4 avi asf matroska mpegpsdemux mpegtsdemux wavparse id3demux "
    "libav applemedia mpg123 faad opus ogg vorbis flac vpx theora jpeg png x264"
).split()


def _directory(package: str, variable: str = "libdir") -> Path:
    value = subprocess.check_output(
        ["pkg-config", f"--variable={variable}", package], text=True,
    ).strip()
    if not Path(value).is_absolute():
        raise FileNotFoundError(f"Missing {package} {variable}: {value!r}")
    return Path(value)


def _dependencies(source: Path, read_commands: LoadCommands) -> list[Path]:
    """Resolve load commands at their original locations, before relocation."""
    dependencies, rpaths, _ = read_commands(source)
    paths = []
    for name in dependencies:
        if name.startswith(("/usr/lib/", "/System/")):
            continue
        if name.startswith("@rpath/"):
            suffix = name.removeprefix("@rpath/")
            candidates = [Path(p.replace("@loader_path", str(source.parent))) / suffix for p in rpaths]
            path = next((p for p in candidates if p.is_absolute() and p.is_file()), None)
            if path is None:
                raise FileNotFoundError(f"Unresolved {name} in {source}")
        else:
            path = Path(name.replace("@loader_path", str(source.parent)))
            if not path.is_absolute():
                raise FileNotFoundError(f"Unsupported {name} in {source}")
        paths.append(path)
    return paths


def bundle(tree: Path, obj: Path, read_commands: LoadCommands) -> None:
    """Copy the selected plugins, dlopen libraries and their transitive dependencies."""
    lib = tree / "lib"
    unix = lib / "wine/aarch64-unix"
    pending = [unix / "winegstreamer.so", unix / "winedmo.so"]
    plugins = _directory("gstreamer-1.0", "pluginsdir")
    scanner = _directory("gstreamer-1.0", "pluginscannerdir") / "gst-plugin-scanner"
    inputs = {tree / "libexec/gstreamer-1.0" / scanner.name: scanner}
    for plugin in PLUGINS:
        name = f"libgst{plugin}.dylib"
        inputs[lib / "gstreamer-1.0" / name] = plugins / name

    config = (obj / "include/config.h").read_text()
    sonames = dict(re.findall(r'^#define SONAME_LIB(\w+) "([^/"]+\.dylib)"$', config, re.M))
    for key, package in (("FREETYPE", "freetype2"), ("GNUTLS", "gnutls"), ("SDL2", "sdl2")):
        name = sonames[key]
        inputs[lib / name] = _directory(package) / name
    # sdl2-compat loads SDL3 by filename rather than an LC_LOAD_DYLIB entry.
    if b"@loader_path/libSDL3.dylib" in inputs[lib / sonames["SDL2"]].read_bytes():
        inputs[lib / "libSDL3.dylib"] = _directory("sdl3") / "libSDL3.dylib"

    pending.extend(inputs.values())
    while pending:
        source = pending.pop()
        for path in _dependencies(source, read_commands):
            if path.is_relative_to(tree):
                continue
            target = lib / path.name
            if target not in inputs:
                inputs[target] = path
                pending.append(path)
            elif not inputs[target].samefile(path):
                raise FileExistsError(f"Conflicting dependencies: {inputs[target]} and {path}")

    for target, source in inputs.items():
        if target.exists() or target.is_symlink():
            raise FileExistsError(target)
        subprocess.run(["lipo", source, "-verify_arch", "arm64"], check=True)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        target.chmod(0o755 if source == scanner else 0o644)
