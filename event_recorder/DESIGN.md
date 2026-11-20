# Event-based video recorder design notes

## 1. How the recorder is structured

Reading the RTSP stream and writing MP4 clips are kept in two separate static GStreamer pipelines connected by a GOP-aligned ring buffer in C.

### Pipeline 1: Always-on capture (`src/capture.c`)

`rtspsrc -> rtph264depay -> h264parse -> avdec_h264 -> videoconvert -> videorate (30fps) -> x264enc (CBR, key-int-max=30, bframes=0, tune=zerolatency) -> h264parse (config-interval=-1) -> tee`

- `t1`: `queue (leaky) -> fakesink` keeps the live pipeline running.
- `t2`: `queue (leaky) -> fakesink` reserves a branch for optional preview.
- `t3`: `queue -> appsink` passes each encoded H.264 access unit into `on_new_sample`.

### GOP ring buffer (`src/gop_buffer.c`)

Incoming H.264 `GstBuffer` frames are grouped into `Gop` buckets inside a `GQueue`. Each time `!GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT)` is true (an IDR keyframe), a new `Gop` starts.

After adding a frame, the oldest complete `Gop` is dropped whenever `(latest_pts - second_gop.start_pts) >= 5s` or `buf_bytes > 32 MB`. At 2 Mbps CBR with 1-second GOPs, the buffer holds 5 to 6 GOPs and uses about 1.5 MB of RAM.

I avoided using GStreamer's `queue` with `leaky=downstream` for pre-event history because `queue` drops single buffers. Dropping the leading IDR keyframe leaves broken P-frames behind that cannot decode. Dropping one full GOP at a time ensures every saved clip starts cleanly on an IDR frame with inline SPS/PPS (`config-interval=-1`).

### Pipeline 2: Per-clip writer (`src/recorder.c`)

`appsrc (format=TIME) -> h264parse -> mp4mux -> filesink`

On a trigger, Pipeline 2 is created and immediately fed shallow copies (`gst_buffer_copy`) of all frames in the ring buffer while holding `GMutex`. Holding the lock during this handoff ensures pre-event frames always enter `appsrc` ahead of new live frames in strict time order.

When recording ends, `gst_app_src_end_of_stream()` pushes an EOS event into `appsrc`. Pipeline 2's bus watch waits for `GST_MESSAGE_EOS` so `mp4mux` finishes writing the `moov` header, tears the pipeline down to `GST_STATE_NULL` outside the mutex, and writes the `.json` sidecar file.

## 2. Keyframes, GOP size, and timestamps

### Re-encoding to 1-second GOPs

Stream copying an unknown RTSP camera saves CPU, but pre-event start times depend on whatever GOP length the camera happens to use (often 2 to 5 seconds), and the stream may contain B-frames where `DTS != PTS`. Re-encoding with `x264enc key-int-max=30 bframes=0` at 30 fps produces fixed 1.0-second GOPs with `DTS == PTS`.

### Actual clip start time

Because a playable H.264 MP4 has to start on an IDR frame, and the buffer keeps full GOPs until at least `5.0s` of history remains after dropping the oldest one, the clip start time falls in `[t_trigger - 6.0s, t_trigger - 5.0s]`. Once 5 seconds of video have passed, every clip has at least `5.0s` before the trigger and at most 1 extra GOP (`1.0s`) of lead-in.

### Shifting timestamps to zero

Live buffers from `rtspsrc` carry running pipeline timestamps (for example `PTS = 300s`). When a clip starts, `base_pts` is set to `oldest_gop.start_pts`. Every buffer pushed to `appsrc` is copied with `PTS = buf.pts - base_pts` and `DTS = buf.dts - base_pts`, so each `.mp4` file starts at `00:00.000` while wall-clock times and trigger offsets are saved in `.json`.

## 3. Threads, overlapping events, and source drops

### Locking and state

A single `GMainLoop` handles keyboard input (`g_io_add_watch`), the 10s stop timer (`g_timeout_add`), the 2.5s source heartbeat (`g_timeout_add`), Unix signals, and both pipeline buses. GStreamer's streaming thread runs `on_new_sample`. Shared state transitions through `REC_IDLE -> REC_RECORDING -> REC_FINALIZING -> REC_IDLE` under one `GMutex`.

### Overlapping triggers (`EXTEND`)

If a new trigger arrives during `REC_RECORDING`, the current 10s timer is removed (`g_source_remove`) and a fresh 10s timer is scheduled from the new trigger. All merged event IDs and relative trigger offsets are written to the clip's JSON file.

If a trigger arrives during the short `REC_FINALIZING` EOS flush, `pending_next` is set to `TRUE` so a new clip starts right after Pipeline 2 closes and returns to `REC_IDLE`. The capture ring buffer keeps updating throughout finalization.

### Source loss and crashes

When an RTSP server dies unexpectedly, GStreamer does not always send `GST_MESSAGE_EOS` right away. To catch silent drops, source loss runs whenever Pipeline 1 hits bus `EOS`, bus `ERROR`, or goes 2.5 seconds without a frame (`on_heartbeat`). If a recording is active, the timer is canceled and `EOS` is pushed into `appsrc` so all captured frames are saved with `post_shortfall` recorded.

## 4. Limits

- Video only: `on_pad_added` links only `video/H264` pads from `rtspsrc`. Adding audio would need a second ring buffer and a second `appsrc` pad feeding `mp4mux`.
- CPU usage: Decoding and re-encoding at 30 fps uses noticeable CPU; 4K feeds would need a hardware encoder or a stream-copy path with larger GOP buffers.
- Hard kills: Standard `mp4mux` needs `EOS` to write the `moov` header. Normal exits (`q`, `Ctrl+C`, `SIGTERM`) and source drops flush `EOS`, whereas killing the process with `SIGKILL` leaves an unfinished `.mp4`. Using fragmented MP4 (`mp4mux fragment-duration=1000`) would protect against `SIGKILL` as well.
