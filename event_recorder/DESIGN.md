# Design Note: Event-Based Video Recorder

## 1. Architecture Overview
The application decouples live video ingestion from clip writing into **two static GStreamer pipelines** bridged by a lightweight, thread-safe, GOP-aligned ring buffer in C:

1. **Pipeline 1 (Always-On Capture & Normalization)**
   `rtspsrc -> rtph264depay -> h264parse -> avdec_h264 -> videoconvert -> videorate (30fps) -> x264enc (CBR, key-int-max=30, bframes=0, tune=zerolatency) -> h264parse (config-interval=-1) -> tee`
   - `t1`: `queue (leaky) -> fakesink` (keeps live graph flowing)
   - `t2`: `queue (leaky) -> fakesink` (or live preview with `--preview`)
   - `t3`: `queue -> appsink` (pushes encoded H.264 access units to `on_capture_frame`)

2. **Bounded GOP Ring Buffer (`src/gop_buffer.c`)**
   - Groups incoming compressed H.264 `GstBuffer`s into `Gop` buckets (`GQueue` of `GPtrArray`).
   - A new `Gop` starts whenever `!GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT)` (IDR keyframe).
   - **Retention Bound**: After appending a frame, the oldest *complete* `Gop` is evicted while `(latest_pts - second_gop.start_pts) >= 5s` (or if `buf_bytes > 32 MB`). At 2 Mbps CBR with 1s GOPs, memory usage stays bounded at ~1.5 MB (5–6 GOPs).
   - **Why not `GstQueue(leaky=downstream)`?** GStreamer's `queue` evicts individual buffers, which drops the leading IDR keyframe and leaves orphaned P-frames. Grouping at the GOP level guarantees every clip starts cleanly on an IDR keyframe with inline SPS/PPS (`config-interval=-1`).

3. **Pipeline 2 (Per-Clip Static Recording Pipeline, `src/recorder.c`)**
   `appsrc (format=TIME) -> h264parse -> mp4mux -> filesink`
   - Created on trigger, seeded immediately with shallow-copied (`gst_buffer_copy`) buffers from the GOP ring buffer while holding `GMutex` to guarantee strict monotonic ordering before live frames follow.
   - Finalized cleanly by calling `gst_app_src_end_of_stream()`. Pipeline 2's bus watch waits for `GST_MESSAGE_EOS` (ensuring `mp4mux` writes the `moov` atom), tears Pipeline 2 down to `GST_STATE_NULL` outside the mutex, and writes a companion `.json` report.

## 2. Keyframes, Re-encoding & Clip Timing
- **Why Re-encode to Fixed 1s GOPs (vs Stream Copy)**:
  - Stream copying an arbitrary RTSP camera avoids decode/encode CPU, but leaves start-time granularity at the mercy of the camera's GOP interval (e.g., 2–5s) and may contain B-frames (`DTS != PTS`).
  - Re-encoding with `x264enc key-int-max=30 bframes=0` at 30fps produces deterministic **1.0-second GOPs** with `DTS == PTS`.
- **Effect on Actual Start Time**:
  - Every playable H.264 MP4 must begin on an IDR keyframe. Because we keep whole GOPs until remaining history exceeds `5.0s`, the actual clip start time falls in **`[t_trigger - 6.0s, t_trigger - 5.0s]`** (guaranteed $\ge 5.0\text{s}$ pre-event once 5s of stream has elapsed, with at most 1 GOP / 1.0s of extra lead-in).
- **Timestamp Rebasing**:
  - Live `rtspsrc` buffers carry pipeline running timestamps (e.g., `PTS = 300s`).
  - On trigger, `base_pts` is locked to `oldest_gop.start_pts`. Every buffer pushed to `appsrc` is shallow-cloned with `PTS = buf.pts - base_pts` (and `DTS = buf.dts - base_pts`), so every saved `.mp4` starts cleanly at **`00:00.000`** while wall-clock and relative trigger offsets are recorded in `.json`.

## 3. Concurrency, Overlap Policy & Edge Cases
- **Single `GMainLoop` + Single `GMutex`**:
  - GStreamer's streaming thread invokes `on_capture_frame`; the GLib main loop handles keyboard I/O (`g_io_add_watch`), the 10s watchdog (`g_timeout_add`), the 2.5s source heartbeat (`g_timeout_add`), Unix signals, and both pipeline buses.
  - `RecState` transitions atomically under `GMutex`: `REC_IDLE -> REC_RECORDING -> REC_FINALIZING -> REC_IDLE`.
- **Overlap Policy (`EXTEND`)**:
  - A trigger arriving during `REC_RECORDING` removes the current watchdog (`g_source_remove`) and schedules a fresh 10s timeout from the new trigger, logging all merged event IDs and relative trigger offsets in the clip's JSON metadata.
  - A trigger arriving during the brief `REC_FINALIZING` EOS flush sets `pending_next = TRUE`, immediately starting a new clip once `REC_IDLE` is reached (the GOP ring buffer never stopped updating during finalization).
- **Source Loss / Crash Handling**:
  - Abrupt RTSP server crashes do not always emit immediate `GST_MESSAGE_EOS`. Therefore, source loss is triggered by **any** of: Pipeline 1 bus `EOS`, bus `ERROR`, or a 2.5s frame-arrival heartbeat timeout.
  - If a recording is active, the watchdog is canceled and `EOS` is injected into `appsrc` immediately so all captured footage is saved playably with `post_shortfall_sec` reported.

## 4. Assumptions & Known Limitations
- **Video-only core scope**: Audio streams in the RTSP source are ignored (`on_rtspsrc_pad_added` links only `video/H264`). Adding audio requires a parallel audio `appsink` buffer and dual-pad `appsrc` feeding `mp4mux`.
- **CPU Re-encoding**: Decoding and re-encoding at 30fps consumes moderate CPU; high-resolution streams (4K) would benefit from hardware codecs or stream-copy mode with larger GOP-aligned pre-buffers.
- **Process Crash Resilience**: Standard `mp4mux` requires `EOS` to write the `moov` atom. Clean app shutdown (`q`, `Ctrl+C`, `SIGTERM`) and RTSP source loss both flush `EOS`; only a `SIGKILL` of the recorder process itself would leave an unfinalized `.mp4` (mitigable by enabling fragmented MP4 via `mp4mux fragment-duration=1000`).

