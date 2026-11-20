# Event-Based Video Recorder (C11 / GStreamer)

A minimal, cleanly split C application (`~550` lines total across 5 focused source files + 1 shared header) that continuously reads an RTSP video stream into a bounded GOP-aligned pre-event ring buffer and saves playable `.mp4` clips spanning **~5 seconds before** and **10 seconds after** keyboard-triggered events.

## Features
- **Static Capture Pipeline**: `rtspsrc -> rtph264depay -> h264parse -> avdec_h264 -> videoconvert -> videorate -> x264enc (CBR, 30fps, 1s GOP) -> h264parse -> tee` (`t1`/`t2` fakesinks + `t3` `appsink`).
- **Bounded GOP Ring Buffer**: Groups encoded H.264 frames into complete GOPs (`GQueue` of `Gop`) so eviction never orphans P-frames and memory stays bounded (~1.5 MB for 6s at 2 Mbps, 32 MB hard cap).
- **Decoupled Static Recording Pipeline**: Per-clip `appsrc -> h264parse -> mp4mux -> filesink` with PTS/DTS rebased to `00:00.000`, clean `EOS` teardown, and companion `.json` timing metadata.
- **Overlap Policy (`EXTEND`)**: Re-triggering during an active recording extends the 10-second watchdog from the latest trigger and logs all merged events.
- **Edge Cases**: Rejects triggers when source is down; saves available `<5s` history with `pre_shortfall`; catches source EOF/error/2.5s heartbeat timeout mid-recording, flushes `EOS` for a playable MP4, and reports `post_shortfall`.

## Dependencies (Ubuntu Linux)
- `gcc`, `make`, `pkg-config`
- `gstreamer-1.0` (>= 1.20), `gstreamer-app-1.0`, `glib-2.0`
- GStreamer plugins: `gst-plugins-base`, `gst-plugins-good`, `gst-plugins-bad`, `gst-plugins-ugly`, `gst-libav`
- Test tools: `ffmpeg`, `ffprobe`, `mediamtx`

## Build & Run
```bash
make

# Terminal 1: start local RTSP loopback source
./scripts/run_rtsp_src.sh

# Terminal 2: run recorder (defaults: rtsp://127.0.0.1:8554/cam  ./clips)
./event_recorder [rtsp_url] [output_dir]
```

### Controls (press key + Enter)
| Key | Action |
| :--- | :--- |
| `e` | Trigger event (starts recording or extends active 10s watchdog) |
| `s` | Print live status (source, state, buffered duration, GOP count, MB) |
| `q` or `Ctrl+C` | Flush EOS on any active clip and exit cleanly |

## Automated Verification
```bash
./scripts/verify_all.sh
```

## Layout
- [Makefile](Makefile) — Build rule
- [src/app.h](src/app.h) — Shared `#define` configuration, `App`/`Rec`/`Gop` structs, and module prototypes
- [src/gop_buffer.c](src/gop_buffer.c) — Bounded GOP-aligned ring buffer
- [src/recorder.c](src/recorder.c) — Pipeline 2 (`appsrc -> mp4mux`), PTS rebasing, EOS teardown, JSON report
- [src/events.c](src/events.c) — Trigger state machine, 10s watchdog, overlap extension, and 2.5s heartbeat
- [src/capture.c](src/capture.c) — Pipeline 1 (`rtspsrc -> x264enc -> tee -> appsink`)
- [src/main.c](src/main.c) — Keyboard stdin watch, Unix signals, `GMainLoop`, cleanup
- [scripts/run_rtsp_src.sh](scripts/run_rtsp_src.sh) — `mediamtx` + `ffmpeg` RTSP loopback helper
- [scripts/verify_all.sh](scripts/verify_all.sh) — 5-scenario test & `ffprobe` validation script
- [DESIGN.md](DESIGN.md) — Architecture note, keyframe/timing analysis, assumptions, and limitations
