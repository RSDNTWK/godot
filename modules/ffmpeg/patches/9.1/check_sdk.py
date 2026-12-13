#!/usr/bin/env python3
"""Check an isolated FFmpeg 9.1 SDK against a known-good target configuration."""

import argparse
import hashlib
import json
import re
import shlex
from pathlib import Path


def read_flags(sdk):
    config = (sdk / "config.h").read_text(encoding="utf-8")
    prefix = "#define FFMPEG_CONFIGURATION "
    raw = next((line[len(prefix) :] for line in config.splitlines() if line.startswith(prefix)), None)
    if raw is None:
        raise ValueError(f"Missing FFMPEG_CONFIGURATION in {sdk / 'config.h'}")
    flags = shlex.split(json.loads(raw))
    # Build paths and compiler locations change with the staging directory.
    paths = ("--prefix=", "--pkg-config=", "--cc=", "--cxx=", "--ar=", "--ranlib=", "--nm=", "--strip=", "--sysroot=")
    settings = set()
    for flag in flags:
        if flag.startswith(("--extra-cflags=", "--extra-ldflags=")):
            name, options = flag.split("=", 1)
            for value in shlex.split(options):
                if not value.startswith(("-I", "-L")):
                    settings.add(name + "=" + value)
        elif not flag.startswith(paths):
            settings.add(flag)
    components = (sdk / "config_components.h").read_text(encoding="utf-8")
    enabled = set(re.findall(r"^#define CONFIG_(\w+) 1$", components, re.MULTILINE))
    features = set(re.findall(r"^#define ((?:HAVE|CONFIG)_\w+) 1$", config, re.MULTILINE))
    return settings, enabled, features


def check(reference, sdk):
    if sdk == reference or sdk in reference.parents or reference in sdk.parents:
        raise ValueError("Use separate SDK trees for the candidate and the reference.")
    manifest = json.loads((sdk / "build-manifest.json").read_text(encoding="utf-8"))
    if manifest["ffmpeg_source_commit"] != "74e4393595cf2b5857f0da925c4e0dd74ea306e5":
        raise ValueError("Expected the FFmpeg n9.1 source revision.")
    if manifest["dav1d_source_commit"] != "6c7bee685677fd997a431302be4fea8ea4017606":
        raise ValueError("Expected the dav1d 1.5.5 source revision.")
    if '#define FFMPEG_VERSION "9.1"' not in (sdk / "include/libavutil/ffversion.h").read_text(encoding="utf-8"):
        raise ValueError("FFmpeg installed headers do not report 9.1.")

    old_flags, old_components, old_features = read_flags(reference)
    flags, components, features = read_flags(sdk)
    if flags != old_flags:
        raise ValueError(f"Changed configure settings: {sorted(flags ^ old_flags)}")
    if old_components - components:
        raise ValueError(f"Missing components: {sorted(old_components - components)}")
    fixed = {"HAVE_PTHREADS", "HAVE_W32THREADS", "CONFIG_GPL", "CONFIG_NONFREE", "CONFIG_VULKAN_STATIC"}
    if fixed & (features ^ old_features):
        raise ValueError(f"Changed runtime settings: {sorted(fixed & (features ^ old_features))}")
    backends = "LIBDAV1D AMF CUDA CUVID D3D11VA D3D12VA DXVA2 NVDEC LIBVPL QSV VAAPI VDPAU VULKAN MEDIACODEC JNI"
    missing = {"CONFIG_" + backend for backend in backends.split()} & (old_features - features)
    if missing:
        raise ValueError(f"Missing backends: {sorted(missing)}")

    windows = "--toolchain=msvc" in flags
    files = ["deps/lib/libdav1d.a"]
    if "--enable-libvpl" in flags:
        files.append("deps/lib/vpl_static.lib" if windows else "deps/lib/libvpl.a")
    for lib in ("avformat", "avcodec", "avutil", "swresample", "swscale"):
        files.append(f"lib/{lib}.lib" if windows else f"lib/lib{lib}.a")
    for path in files:
        record = manifest["artifacts"][path]
        expected = record["sha256"] if isinstance(record, dict) else record
        if hashlib.sha256((sdk / path).read_bytes()).hexdigest() != expected:
            raise ValueError(f"Library digest mismatch: {path}")
    print(f"{manifest['target']} retained {len(old_components)} components. Verified {len(files)} library hashes.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path, help="Previous SDK for this platform, CPU and threading mode")
    parser.add_argument("candidate", type=Path, help="Separate staged SDK with its build-manifest.json")
    args = parser.parse_args()
    try:
        check(args.reference.resolve(strict=True), args.candidate.resolve(strict=True))
    except (KeyError, OSError, ValueError) as exc:
        parser.error(str(exc))
