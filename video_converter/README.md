# Video Conversion Tool (C11 / GStreamer)

A minimal, reliable C command-line tool that converts diverse input video containers/codecs into browser-playable **MP4 (`H.264` Main Profile / `YUV 4:2:0` + `AAC` + `faststart`)** while preserving aspect ratio, maintaining A/V sync, handling silent inputs, and reporting live progress.

## Features
- **Browser-Ready MP4**: Outputs `H.264` (`profile=main`, `format=I420`, `PAR 1:1`), `AAC` (`128 kbps` when audio is present), and `mp4mux faststart=true` (`moov` atom placed before `mdat` for instant browser playback/seeking).
- **Aspect-Ratio Preserving Fit**: Scales proportionally to fit within the requested `WxH` bounding box without stretching or artificial black-bar padding, rounding to even dimensions required by `YUV 4:2:0`.
- **Audio & Silent Inputs**: Automatically detects audio via `GstDiscoverer`; transcodes audio to AAC preserving presentation timestamps (A/V sync), or omits the audio branch cleanly when input has no audio.
- **Progress & Safe Error Handling**: Live percentage progress, non-zero exit codes on missing/corrupt/unsupported inputs or bad arguments, and automatic cleanup of partial output files on failure or `Ctrl+C`.
- **Optional Features Included**:
  - `--copy`: Stream-copies (remuxes without re-encoding) when the input is already `H.264` (+ `AAC` or silent) and fits inside the requested resolution; otherwise explains why and re-encodes.
  - `--quality low|medium|high`: Selects `x264enc` CRF (`28` / `23` / `18`) to trade off file size and conversion time.

## Dependencies (Ubuntu Linux)
- `gcc` (C11), `make`, `pkg-config`
- `gstreamer-1.0` (>= 1.20), `gstreamer-pbutils-1.0`, `glib-2.0`
- GStreamer plugins: `gst-plugins-base`, `gst-plugins-good` (`mp4mux`), `gst-plugins-bad` (`h264parse`, `aacparse`), `gst-plugins-ugly` (`x264enc`), `gst-libav` (`avenc_aac`, decoders)
- Verification tools: `ffmpeg`, `ffprobe`

## Build & Run
```bash
make

# Basic conversion (fits inside 1280x720, medium quality)
./video_converter input.webm output.mp4 1280x720

# Optional quality preset
./video_converter input.webm output_high.mp4 1280x720 --quality high

# Optional stream copy (remuxes if already compliant H.264 + AAC/silent)
./video_converter input.mkv output_copy.mp4 1280x720 --copy
```

## Automated Verification
Generates diverse test inputs (WebM VP8+Opus 4:3, silent AVI MPEG-4 16:9, H.264+AAC MKV, corrupt file) and runs error tests, conversion comparisons, quality comparisons, stream-copy tests, and `ffprobe` + `faststart` checks:
```bash
./scripts/verify_all.sh
```

## Project Layout
- [Makefile](Makefile) — Build configuration
- [src/app.h](src/app.h) — Shared structs (`Config`, `MediaInfo`) and prototypes
- [src/probe.c](src/probe.c) — `GstDiscoverer` inspection, aspect-ratio fit/rounding math, stream-copy check
- [src/convert.c](src/convert.c) — GStreamer re-encode & stream-copy pipelines, progress polling, error/signal cleanup
- [src/main.c](src/main.c) — CLI parsing, validation, and before/after comparison table
- [DESIGN.md](DESIGN.md) — Technical note covering aspect-ratio rounding/padding, browser compatibility, stream copy vs re-encoding, and A/V sync
