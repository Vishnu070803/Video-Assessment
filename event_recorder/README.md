# Event-based video recorder

This C11 tool reads a live RTSP stream into a GOP-aligned ring buffer and saves playable `.mp4` clips covering roughly 5 seconds before and 10 seconds after each keyboard trigger.

See [DESIGN.md](DESIGN.md) for the pipeline layout, keyframe and timestamp details, locking, and limits.

## Overview

- Always-on capture pipeline: `rtspsrc -> rtph264depay -> h264parse -> avdec_h264 -> videoconvert -> videorate -> x264enc (CBR, 30fps, 1s GOP) -> h264parse -> tee` (`t1`/`t2` fakesinks and `t3` `appsink`).
- GOP ring buffer: Stores encoded H.264 frames grouped by GOP (`GQueue` of `Gop`) so old frames are dropped one full GOP at a time rather than leaving broken P-frames behind. Memory stays around ~1.5 MB for 6s at 2 Mbps, with a 32 MB cap.
- Separate clip pipeline: Each event opens `appsrc -> h264parse -> mp4mux -> filesink`, shifts PTS/DTS so the clip starts at `00:00.000`, sends `EOS` so `mp4mux` writes the `moov` header, and saves a `.json` timing file beside the video.
- Overlap behavior (`EXTEND`): Pressing `e` while a recording is already running resets the 10-second timer from the new trigger and adds the event to the same clip's `.json` file.
- Failure handling: Triggers are ignored when the source is down. Triggers within the first 5 seconds save whatever history is buffered and note `pre_shortfall`. If the stream drops mid-recording (bus EOS, bus error, or a 2.5s frame timeout), `EOS` is flushed so the partial MP4 stays playable and `post_shortfall` is reported.

## Dependencies (Ubuntu Linux)

- `gcc`, `make`, `pkg-config`
- `gstreamer-1.0` (>= 1.20), `gstreamer-app-1.0`, `glib-2.0`
- GStreamer plugins: `gst-plugins-base`, `gst-plugins-good`, `gst-plugins-bad`, `gst-plugins-ugly`, `gst-libav`
- Test tools: `ffmpeg`, `ffprobe`, `mediamtx`

## Build and run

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
| `e` | Trigger event (starts recording or extends the 10s timer) |
| `s` | Print live status (source state, buffered seconds, GOP count, MB) |
| `q` or `Ctrl+C` | Finish any active clip with EOS and exit |

## Automated checks

```bash
./scripts/verify_all.sh
```

## Files

- [Makefile](Makefile): build rules
- [src/app.h](src/app.h): shared constants, `App`/`Rec`/`Gop` structs, and function declarations
- [src/gop_buffer.c](src/gop_buffer.c): GOP-aligned pre-event ring buffer
- [src/recorder.c](src/recorder.c): clip recording pipeline (`appsrc -> mp4mux`), timestamp shifting, EOS teardown, JSON output
- [src/events.c](src/events.c): trigger state handling, 10s timer, overlap extension, and 2.5s heartbeat
- [src/capture.c](src/capture.c): RTSP capture pipeline (`rtspsrc -> x264enc -> tee -> appsink`)
- [src/main.c](src/main.c): keyboard input watch, Unix signals, `GMainLoop`, and cleanup
- [scripts/run_rtsp_src.sh](scripts/run_rtsp_src.sh): `mediamtx` + `ffmpeg` RTSP loopback helper
- [scripts/verify_all.sh](scripts/verify_all.sh): 5-case test and `ffprobe` check script
- [test_verification.log](test_verification.log): saved test run log, clip timing summaries, and `ffprobe`/JSON checks
- [test_clips/](test_clips/): sample MP4 clips and JSON timing files from the 5 verification cases
- [DESIGN.md](DESIGN.md): design notes, keyframe timing, thread locking, and limits
