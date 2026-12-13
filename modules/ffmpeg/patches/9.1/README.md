# FFmpeg 9.1 SDK candidate

Use upstream FFmpeg tag `n9.1` at `74e4393595cf2b5857f0da925c4e0dd74ea306e5`
and dav1d tag `1.5.5` at `6c7bee685677fd997a431302be4fea8ea4017606`.
Keep the FFmpeg 9.0.2 and dav1d 1.5.4 production SDKs intact while testing.
Build each candidate into a separate prefix and select it with `ffmpeg_dir`.

## Build

From the engine root, set `FFMPEG_SRC` to a fresh LF checkout of the pinned tag.
The series references four unchanged patches from the parent directory.
Use the whole series in order, including on hosts that only compile a subset.

```sh
set -eu
patches="$PWD/modules/ffmpeg/patches/9.1"
test "$(git -C "$FFMPEG_SRC" rev-parse HEAD)" = 74e4393595cf2b5857f0da925c4e0dd74ea306e5
while IFS= read -r patch; do
    git -C "$FFMPEG_SRC" apply "$patches/$patch"
done < "$patches/series"
printf '%s\n' 9.1 > "$FFMPEG_SRC/FF_VERSION"
```

`FF_VERSION` prevents an unpacked source tree inside the engine from
reporting the enclosing Godot Git tag. The HLS port preserves the custom
HTTPS opener and declared UTC discontinuities across demuxer reopens.
The ARM32 selector preserves 9.1's slice alignment in the point-filter path.

Build dav1d with Meson in release mode using `--default-library=static`,
`-Denable_tools=false -Denable_tests=false -Denable_examples=false`.
Select the same architecture, threading and CRT as the engine. Use
`-Db_vscrt=mt` on MSVC. Point pkg-config at the new dav1d headers and archive.
Replay the target's existing `FFMPEG_CONFIGURATION` from `config.h`, replacing
build, dependency and install paths. Check `config_components.h` for lost
codecs, parsers, demuxers and accelerators. Use `make install V=1` on Windows
to keep Make's per-header logging within the shell command length limit.
Install headers and static libraries together with the matching dav1d,
desktop oneVPL where enabled, and dependency licenses.

## Selecting a development SDK

The staged root in this checkout is `build/migration48/ffmpeg91/sdk`.
Resolve it to an absolute path before passing the directory to SCons.
Keep separate output and build-cache directories for each version.

| Target | SDK path below the staged root | Configuration |
| --- | --- | --- |
| Windows x86-64 | `windows-x86_64-msvc` | Static MSVC CRT, hardware decoders, static oneVPL |
| Linux x86-64 | `linux-x86_64` | Godot Linux sysroot, glibc 2.34 baseline, libva 2.14 compatibility headers |
| Android ARM32 | `android-arm32` | NDK 29 API 28, MediaCodec, FFmpeg `--disable-asm` retained |
| Android ARM64 | `android-arm64` | NDK 29 API 28, MediaCodec, ARM64 assembly |
| Web | `web` | Emscripten 6.0.13, matching `web/threads` and `web/nothreads` subdirectories |

Web takes the parent directory because the PCM worker always links the
non-threaded libraries. Use the Linux production sysroot build as the Linux
reference rather than a host Arch build. Each candidate's
`build-manifest.json` records its source revisions, target and library
SHA-256 hashes. Run the following check on each pair of SDKs before
changing a build's `ffmpeg_dir`. For Web, check both subdirectories.

```sh
python modules/ffmpeg/patches/9.1/check_sdk.py "$REFERENCE_SDK" "$CANDIDATE_SDK"
```

## Qualification scope

The 9.0.2 production baseline covers Windows x86-64, Linux x86-64,
Android ARM32/ARM64 and both Web threading modes. The device results in
the [older patch notes](../README.md) belong to that version.

The 9.1 Windows x86-64 SDK retained all 42 decoders, 11 demuxers, 38
accelerators and 55 distinct codec/device/method combinations. SDK checks
covered software H.264 and AV1, paired HLS fixture timelines and seeking,
and nine PCM reference cases with deadline and memory-limit checks.
The HLS inputs used local fixtures through the custom I/O callback.
Hardware availability and end-to-end network playback need separate tests.
Vulkan decoding is enabled. The optional swscale SPIR-V path is unavailable
with the supplied headers.

The Linux SDK retained all 104 enabled components. Its software decode and
HLS seek probes ran against the glibc 2.34 loader and libva 2.14 libraries.
The Windows and Linux HLS checks each decoded 482 video frames and 899 audio
frames. Both hosts matched all nine PCM reference lengths with a maximum
sample difference of one 16-bit unit.

Both Android SDKs retained all 61 enabled components and linked shared
NDK probes with 16 KiB segment alignment and no link errors. On a
Nokia XR20, both 32-bit and 64-bit standalone probes decoded H.264 and AV1
in software, sought through the discontinuous HLS fixtures and passed all
nine PCM references, memory limits and deadlines. The probes used local
media and exercised neither MediaCodec execution nor the network.

Both Web SDKs retained all 44 enabled components. Decoder probes linked
against each variant and matched all nine PCM references under Node.
The dedicated PCM worker uses the non-threaded SDK in both export modes.
In Edge 159 it matched all nine references and rejected undersized output
buffers with cross-origin isolation enabled and disabled. Emscripten
6.0.13 warned that the installed Binaryen was 134 instead of 133.

A successful SDK probe alone does not qualify a Godot editor or export template.
