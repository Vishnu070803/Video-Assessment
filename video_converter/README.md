# Video conversion tool

A C11 command-line tool built with GStreamer that converts video files into browser-playable MP4 (H.264 Main profile, YUV 4:2:0, AAC audio, faststart) while keeping the original aspect ratio and A/V sync, handling silent videos, and showing progress.

See [DESIGN.md](DESIGN.md) for details on scaling math, browser playback checks, stream copy vs re-encoding, and A/V sync.

## Features

- Browser-ready MP4 output: Encodes video as H.264 (`profile=main`, `format=I420`, `PAR 1:1`), audio as AAC (`128 kbps` when present), and muxes with `mp4mux faststart=true` so the `moov` header comes before `mdat` for fast browser startup and seeking.
- Aspect-ratio fit: Scales proportionally inside the target `WxH` box without stretching or adding black bars, rounding width and height to even numbers as required by YUV 4:2:0.
- Audio and silent clips: Inspects inputs with `GstDiscoverer`, encodes audio to AAC while keeping timestamps aligned for A/V sync, or skips the audio branch completely when the input has no audio.
- Progress and cleanup: Prints live percentage progress, exits non-zero on missing, unreadable, or invalid inputs, and deletes partial output files on errors or `Ctrl+C`.
- `--copy`: Remuxes without re-encoding if the input is already H.264 (+ AAC or silent) and fits inside the target `WxH` box; otherwise explains why it cannot stream-copy and re-encodes instead.
- `--quality low|medium|high`: Sets `x264enc` CRF to `28`, `23`, or `18` to trade off file size against quality.

## Dependencies (Ubuntu Linux)

- `gcc` (C11), `make`, `pkg-config`
- `gstreamer-1.0` (>= 1.20), `gstreamer-pbutils-1.0`, `glib-2.0`
- GStreamer plugins: `gst-plugins-base`, `gst-plugins-good` (`mp4mux`), `gst-plugins-bad` (`h264parse`, `aacparse`), `gst-plugins-ugly` (`x264enc`), `gst-libav` (`avenc_aac`, decoders)
- Test tools: `ffmpeg`, `ffprobe`

## Build and run

```bash
make

# Basic conversion (fits inside 1280x720, medium quality)
./video_converter input.webm output.mp4 1280x720

# Quality preset
./video_converter input.webm output_high.mp4 1280x720 --quality high

# Stream copy (remuxes if already compliant H.264 + AAC or silent)
./video_converter input.mkv output_copy.mp4 1280x720 --copy
```

## Automated checks

`verify_all.sh` uses `../3545482-uhd_3840_2160_30fps.mp4` directly and creates format variants from it (WebM VP8+Opus 4:3, silent AVI MPEG-4 16:9, H.264+AAC MP4 and MKV, plus a corrupt text file) to check error exits, conversions, quality presets, stream-copy fallback, and `ffprobe` + `faststart` output:

```bash
./scripts/verify_all.sh
```

## Files

- [Makefile](Makefile): build configuration
- [src/app.h](src/app.h): shared `Config` and `MediaInfo` structs and declarations
- [src/probe.c](src/probe.c): `GstDiscoverer` probing, aspect-ratio fit math, and stream-copy check
- [src/convert.c](src/convert.c): GStreamer re-encode and stream-copy pipelines, progress timer, and cleanup
- [src/main.c](src/main.c): CLI parsing, checks, and before/after summary table
- [test_verification.log](test_verification.log): full test output, input/output comparison tables, and `ffprobe`/`faststart` checks
- [test_inputs/](test_inputs/) and [test_outputs/](test_outputs/): sample inputs derived from `../3545482-uhd_3840_2160_30fps.mp4` and converted MP4 outputs
- [DESIGN.md](DESIGN.md): design notes on scaling, browser playback, stream copy, and A/V sync
