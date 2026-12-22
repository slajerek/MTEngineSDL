# macOS Video Codec Bundle

MTEngineSDL builds VPX and Opus video playback dependencies into one macOS static archive for app targets that compile or link engine video code.

## Why This Exists

the game app currently compiles MTEngineSDL video sources directly from `src/Engine/Video/`. Those sources use libvpx for VP9 decode and libopus for Opus audio decode.

The previous macOS app project linked arm64-only archives from `other/lib/libvpx/macos-arm64/` and `other/lib/libopus/macos-arm64/`. That works for arm64 but fails for `x86_64` because the linker ignores the arm64 objects and leaves VPX/Opus symbols unresolved.

## Build Script

The Xcode project runs `platform/MacOS/build-video_codecs.sh` in the `Build video_codecs` pre-build phase.

The script downloads pinned upstream sources into:

- `other/lib/video-codecs/downloads/`
- `other/lib/video-codecs/src/`

It builds per-architecture static libraries under `other/lib/video-codecs/build/`, stages libraries under `other/lib/video-codecs/install/`, and packages the final universal archive at:

- `$MT_CAPS_LIBS_DIR/libmt_video_codecs.a`

The cache stamp is:

- `$MT_CAPS_LIBS_DIR/libmt_video_codecs.stamp`

### FFmpeg is a second, dynamic output

FFmpeg is deliberately **not** merged into `libmt_video_codecs.a`: LGPL-2.1 #6
requires that a user be able to relink the work with a modified copy of the
library, and a static archive forecloses that outright, so a dylib is the only
form in which the obligation is even *addressable*.

**It does not, by itself, discharge that obligation, and this document used to
say it did.** That sentence was wrong and it was load-bearing -- it appeared in
five places across this programme and was the stated reason a store build was
thought compliant. Inside a signed, notarised, library-validated store bundle
the user cannot replace the dylib: the hardened runtime rejects it. #6(b)'s
replaceability is removed by the distribution channel, not by the link mode. The
resolution is not a better link mode but no FFmpeg at all in anything
distributed -- which is what `MT_ENABLE_FFMPEG=0` exists to produce, and why
FFmpeg is `commercial_safe: false` in the vocabulary. See
`MTEngineSDLDummyApp/claude/MEDIA-CODECS-PROGRESS.md` (items 3.2, 3.4, 3.5, C.9).

A dylib remains the right form for the **private, non-distributed** build this
script serves. The five libraries are built
into `other/lib/video-codecs/install/lib/` and **also staged next to the
archive**:

- `$MT_CAPS_LIBS_DIR/lib{avutil,avcodec,avformat,swscale,swresample}.dylib`
  (the SONAME symlink is copied as a symlink, since the install names were
  normalised to `@rpath/<soname>`)

An app that compiles `CVideoSourceFFmpeg` therefore needs BOTH halves of this
script's output. The freshness check covers both: a valid stamp with no staged
dylib triggers a rebuild rather than a silent skip.

Consumers link them by explicit path -- `$(MT_CAPS_LIBS_DIR)/libavcodec.dylib`
in `OTHER_LDFLAGS`, not `-lavcodec`. MEASURED, and the reason is not style: with
`$(HOMEBREW_PREFIX)/lib` on the search path, `-lavcodec` resolved to Homebrew's
FFmpeg 63 instead of this build's 61, and the linked binary carried absolute
`/opt/homebrew/...` paths to libraries nobody audited. `ld` records the file's
own `LC_ID_DYLIB`, so linking by path still yields `@rpath/libavcodec.61.dylib`.

The app then copies them into `Contents/Frameworks` and sets
`LD_RUNPATH_SEARCH_PATHS = @executable_path/../Frameworks`. A Copy Files phase
cannot be used for this: it needs `PBXFileReference`s, and a file reference is a
fixed path -- which is exactly what `$MT_CAPS_LIBS_DIR` no longer has.

## Included Codecs

- `libvpx-1.15.2`
- `opus-1.5.2`

The script verifies the final archive is universal `arm64` + `x86_64` and contains the VPX/Opus symbols used by `CVideoPlayer`.

### What the FFmpeg dylibs contain, per mode (2026-10-16)

The FFmpeg policy lives in `tools/mtcaps/vocabulary.json` (`MT_CAP_VIDEO_PLAYBACK.ffmpeg`) and reaches
the script as `MT_FFMPEG_DECODERS` / `_PARSERS` / `_DEMUXERS` / `_DECODERS_WITHHELD` plus
`MT_FFMPEG_BUILD_MODE`. The two modes treat those lists differently:

| Mode | Who gets it | Components | Guard |
|---|---|---|---|
| `commercial` | every DISTRIBUTED build (store and public/free tier) | exactly the listed demuxers, decoders and parsers, three bitstream filters | `require_ffmpeg_exact_set` + withheld decoders confirmed absent + symbol scan |
| `full` | `MT_PRIVATE_BUILD=1` only (never distributed) | every demuxer, decoder, parser and bitstream filter FFmpeg has, plus the system zlib | `require_ffmpeg_superset`: the lists are a floor |

Both modes: decode-only (no encoders, muxers, filters, devices or network protocols; only the `file`
protocol), and LGPL only -- `require_ffmpeg_lgpl_only` asserts `CONFIG_GPL 0` and `CONFIG_NONFREE 0`.
In numbers, `full` is about 350 demuxers and 510 decoders against `commercial`'s 7 and 21.

**AV1 is dav1d, in both modes.** FFmpeg's own `av1` decoder is hardware-only, so the script builds
dav1d 1.5.1 (BSD-2, royalty-free codec) as a static library per arch and configures FFmpeg with
`--enable-libdav1d`; it ends up inside `libavcodec`, not as a file of its own. dav1d is built with
meson, which runs from its pinned release tarball (`python3 meson.py`) -- never installed. The script
asks for `ninja`, `pkg-config` and `python3` up front, next to `nasm`. `PKG_CONFIG_LIBDIR` is pinned
to the arch's own prefix so a Homebrew or MacPorts dav1d can never be found.

The trigger was a folder of Flash videos saved as `.avi`: they played in `ffmpeg` and failed in the
app with "cannot open container", because the private build had exactly the seven demuxers the store
build has.

## Headers

the game app and engine video sources continue to include the checked-in headers from:

- `src/Engine/Libs/libvpx/`
- `src/Engine/Libs/libopus/`

The generated `other/lib/video-codecs/` tree is build/cache output, not an app header dependency.

## Consumer Apps

macOS apps that compile or link MTEngineSDL video code must link:

- `$MT_CAPS_LIBS_DIR/libmt_video_codecs.a`

The archive must appear after `libMTEngineSDL.a` in the app target's Frameworks/link phase, matching the other engine-provided static bundles.

Do not link the old arm64-only `other/lib/libvpx/macos-arm64/libvpx.a` or `other/lib/libopus/macos-arm64/libopus.a` archives directly in app targets.

## Manual Build

```bash
./platform/MacOS/build-video_codecs.sh
```

To clean generated build/install outputs while keeping downloaded archives:

```bash
./platform/MacOS/build-video_codecs.sh clean
```
