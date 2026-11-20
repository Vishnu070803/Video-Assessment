# Video systems assessment

This repository holds three C11 and GStreamer projects covering event-based RTSP recording, MP4 video conversion, and UDP video corruption and delay debugging.

All test runs and sample outputs use [3545482-uhd_3840_2160_30fps.mp4](3545482-uhd_3840_2160_30fps.mp4) (`3840x2160`, H.264 + AAC, 29.97 fps, 13.31s) directly or through format variants made from it.

## Projects

### 1. Event-based video recorder (`event_recorder/`)

`event_recorder` reads a live RTSP H.264 stream into a bounded, GOP-aligned ring buffer and saves playable `.mp4` clips covering about 5 seconds before and 10 seconds after keyboard triggers. It extends active clips on overlapping triggers (`EXTEND`) and flushes EOS if the RTSP source drops mid-recording.

- Setup and usage: [event_recorder/README.md](event_recorder/README.md)
- Design notes: [event_recorder/DESIGN.md](event_recorder/DESIGN.md)
- Test script: [event_recorder/scripts/verify_all.sh](event_recorder/scripts/verify_all.sh)
- Saved evidence: [event_recorder/test_verification.log](event_recorder/test_verification.log) and [event_recorder/test_clips/](event_recorder/test_clips/)

### 2. Video conversion tool (`video_converter/`)

`video_converter` probes input files with `GstDiscoverer` and writes browser-ready MP4 files (`H.264` Main profile, `I420`, `AAC`, `mp4mux faststart=true`). It keeps the original aspect ratio without adding black bars, handles silent videos, supports `--quality` presets and `--copy` remuxing when safe, and deletes partial outputs on failure.

- Setup and usage: [video_converter/README.md](video_converter/README.md)
- Design notes: [video_converter/DESIGN.md](video_converter/DESIGN.md)
- Test script: [video_converter/scripts/verify_all.sh](video_converter/scripts/verify_all.sh)
- Saved evidence: [video_converter/test_verification.log](video_converter/test_verification.log) and [video_converter/test_outputs/](video_converter/test_outputs/)

### 3. Video corruption and delay investigation (`video_debugging/`)

`video_debugging` is a local UDP/RTP sender and receiver testbed built with GStreamer and Cairo. It reproduces receiver processing backlogs (fixed with a bounded `leaky=downstream` raw-frame queue and callback cleanup) and 2% UDP packet loss (comparing 5-second `gop=150` against 1-second `gop=30` IDR recovery).

- Setup and usage: [video_debugging/README.md](video_debugging/README.md)
- Design notes and results: [video_debugging/DESIGN.md](video_debugging/DESIGN.md)
- Test script: [video_debugging/scripts/run_tests.sh](video_debugging/scripts/run_tests.sh)
- Saved evidence: [video_debugging/evidence/](video_debugging/evidence/)

## Quick start (Ubuntu Linux)

Install the build tools, GStreamer 1.0 plugins, Cairo, and FFmpeg (plus `mediamtx` on `PATH` for `event_recorder` RTSP loopback testing):

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
  libglib2.0-dev libcairo2-dev gstreamer1.0-tools gstreamer1.0-plugins-base \
  gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly \
  gstreamer1.0-libav gstreamer1.0-x ffmpeg python3
```

Build and run the checks for each project:

```bash
# 1. Event recorder
cd event_recorder && make && ./scripts/verify_all.sh

# 2. Video converter
cd ../video_converter && make && ./scripts/verify_all.sh

# 3. Video debugging
cd ../video_debugging && make && bash scripts/run_tests.sh
```

## How this repo was built

I analyzed the use cases, designed the system architectures and GStreamer pipelines, worked through the edge cases (keyframe alignment, timestamp rebasing, overlapping triggers, source drops, aspect-ratio rounding, stream-copy checks, and isolating backlog vs packet loss), resolved the bugs, and wrote the original documentation.

AI tools were used only to refactor the documentation wording, restructure the C code for readability and fewer boilerplate bugs (such as shared `goto` cleanup paths, `switch` dispatch, smaller helper functions, and null checks), and run the automated Docker and Chrome checks across edge cases.
