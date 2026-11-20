# Video Systems Assessment

This repository contains three C11 and GStreamer projects covering event-based RTSP recording, MP4 video conversion, and UDP video corruption and delay debugging.

All automated checks and sample outputs use the 4K UHD source clip [3545482-uhd_3840_2160_30fps.mp4](3545482-uhd_3840_2160_30fps.mp4) (`3840x2160`, H.264 + AAC, 29.97 fps, 13.31s) directly or via format variants built from it.

## Projects

### 1. Event-based video recorder (`event_recorder/`)

Continuously reads a live RTSP H.264 stream into a bounded, GOP-aligned ring buffer and saves playable `.mp4` clips covering roughly 5 seconds before and 10 seconds after keyboard triggers, with `EXTEND` overlap handling and clean EOS flushing on source loss.

- Setup and usage: [event_recorder/README.md](event_recorder/README.md)
- Design notes: [event_recorder/DESIGN.md](event_recorder/DESIGN.md)
- Automated verification: [event_recorder/scripts/verify_all.sh](event_recorder/scripts/verify_all.sh)
- Saved evidence: [event_recorder/test_verification.log](event_recorder/test_verification.log) and [event_recorder/test_clips/](event_recorder/test_clips/)

### 2. Video conversion tool (`video_converter/`)

Command-line converter that probes inputs with `GstDiscoverer` and writes browser-ready MP4 files (`H.264` Main profile, `I420`, `AAC`, `mp4mux faststart=true`) while preserving aspect ratio without padding, handling silent inputs, supporting `--quality` presets and `--copy` remuxing when eligible, and removing incomplete files on failure.

- Setup and usage: [video_converter/README.md](video_converter/README.md)
- Design notes: [video_converter/DESIGN.md](video_converter/DESIGN.md)
- Automated verification: [video_converter/scripts/verify_all.sh](video_converter/scripts/verify_all.sh)
- Saved evidence: [video_converter/test_verification.log](video_converter/test_verification.log) and [video_converter/test_outputs/](video_converter/test_outputs/)

### 3. Video corruption and delay investigation (`video_debugging/`)

Local UDP/RTP sender and receiver testbed built with GStreamer and Cairo to separate and reproduce receiver processing backlogs (fixed with a bounded `leaky=downstream` raw-frame queue and callback optimization) and 2% UDP packet loss (comparing 5-second `gop=150` against 1-second `gop=30` IDR recovery).

- Setup and usage: [video_debugging/README.md](video_debugging/README.md)
- Design notes and results: [video_debugging/DESIGN.md](video_debugging/DESIGN.md)
- Automated verification: [video_debugging/scripts/run_tests.sh](video_debugging/scripts/run_tests.sh)
- Saved evidence: [video_debugging/evidence/](video_debugging/evidence/)

## Quick start (Ubuntu Linux)

Install build tools, GStreamer 1.0 plugins, Cairo, and FFmpeg (plus `mediamtx` on `PATH` for `event_recorder` RTSP loopback testing):

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
  libglib2.0-dev libcairo2-dev gstreamer1.0-tools gstreamer1.0-plugins-base \
  gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly \
  gstreamer1.0-libav gstreamer1.0-x ffmpeg python3
```

Build and run verification for each project:

```bash
# 1. Event recorder
cd event_recorder && make && ./scripts/verify_all.sh

# 2. Video converter
cd ../video_converter && make && ./scripts/verify_all.sh

# 3. Video debugging
cd ../video_debugging && make && bash scripts/run_tests.sh
```

## Development and AI role

All core engineering work in this repository was done by the developer: analyzing the problem scenarios, designing the architectures and GStreamer pipelines, handling edge cases (keyframe alignment, timestamp rebasing, overlap extension, source loss, aspect-ratio rounding, stream-copy safety checks, and backlog vs packet-loss isolation), resolving issues, and writing the technical documentation.

AI assistance was used in a limited supporting role:
- Refactoring and tightening the developer's documentation for clarity and consistency.
- Restructuring the C source files for better readability and to avoid boilerplate bugs (consistent `goto` resource cleanup, `switch` dispatch, smaller helper functions, and null/bounds guards).
- Running automated build and edge-case verification across all three test suites in Docker and checking MP4 browser playback in Chrome.
