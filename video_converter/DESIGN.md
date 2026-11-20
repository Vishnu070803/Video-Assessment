# Design Note: Video Conversion Tool

## 1. Architecture Overview
The tool is split into three minimal C modules sharing [src/app.h](src/app.h):

1. **Inspection & Geometry ([src/probe.c](src/probe.c))**
   - Uses `GstDiscoverer` (`gstreamer-pbutils-1.0`) to inspect container duration, video codec, dimensions, pixel aspect ratio (PAR), frame rate, and audio codec/presence *before* building the pipeline.
   - Fails fast with clear messages and a non-zero exit code on missing files, non-media files, or audio-only inputs.
   - Re-runs on the output MP4 after completion to verify playability and print an Input-vs-Output comparison table.

2. **Conversion Pipeline ([src/convert.c](src/convert.c))**
   - **Re-encode mode**:
     `filesrc -> decodebin`
     - Video: `queue -> videoconvert -> videoscale -> video/x-raw,format=I420,width=W,height=H,pixel-aspect-ratio=1/1 -> x264enc (pass=qual, quantizer=CRF) -> video/x-h264,profile=main -> h264parse -> mp4mux.video_0`
     - Audio *(only added if `in.has_audio`)*: `queue -> audioconvert -> audioresample -> avenc_aac (128 kbps) -> aacparse -> mp4mux.audio_0`
     - Muxer: `mp4mux faststart=true -> filesink`
   - **Stream-copy mode (`--copy`, when eligible)**:
     `filesrc -> parsebin` -> `h264parse` (+ `aacparse` if audio present) -> `mp4mux faststart=true -> filesink`.
   - **Failure safety**: On pipeline `ERROR` or `SIGINT`/`SIGTERM`, any partial output file is immediately `unlink()`ed so an incomplete MP4 is never reported as a valid output.

## 2. Aspect Ratio, Rounding & Padding Policy
- **Display Aspect Ratio (DAR)**: Calculated as $\text{DAR} = \frac{W_{\text{in}} \cdot \text{PAR}_{\text{num}}}{H_{\text{in}} \cdot \text{PAR}_{\text{den}}}$, accounting for non-square pixels before normalizing output to square pixels (`pixel-aspect-ratio=1/1`).
- **Fit Without Stretching**: Compares input DAR against the target box aspect ratio (`max_w / max_h`):
  - If $\text{DAR} \ge \text{target\_ar}$ (width-limited): sets $W = \text{max\_w}$, $H = \text{round}(\text{max\_w} / \text{DAR})$.
  - Else (height-limited): sets $H = \text{max\_h}$, $W = \text{round}(\text{max\_h} \cdot \text{DAR})$.
- **Even-Number Rounding**: H.264 `YUV 4:2:0` (`I420`) subsamples chroma by 2 horizontally and vertically, requiring even dimensions. Target bounds are floored to even (`req & ~1`), and computed dimensions are rounded to the nearest even integer (`(val + 1) & ~1`) clamped within `[2, max]`.
- **Padding Choice**: **No artificial black-bar letterboxing/pillarboxing** is added; the clip fits strictly inside the requested `WxH` box at its true aspect ratio (e.g., 4:3 `640x480` fitted into `1280x720` produces `960x720`; 16:9 `854x480` fitted into `640x480` produces `640x360`). *(If fixed-canvas letterboxing is ever required, set `videoscale add-borders=true` with `width=req_w,height=req_h` in [src/convert.c](src/convert.c).)*

## 3. Browser Playback & A/V Synchronisation
- **Browser Compatibility**:
  - Video: `H.264` **Main Profile** + **`YUV 4:2:0` (`I420`)** — avoids 10-bit / 4:4:4 profiles that browsers reject.
  - Audio: **AAC-LC** (`avenc_aac` + `aacparse`).
  - Container: **`mp4mux faststart=true`** relocates the `moov` index atom ahead of `mdat` so browsers (Chrome, Firefox, Edge, Safari) can play and seek immediately without downloading the entire file.
  - Verification: Verified via `ffprobe` codec/profile/`pix_fmt` inspection and binary atom check (`moov` offset `<` `mdat` offset), conforming to Chromium/Chrome & Firefox HTML5 `<video>` H.264+AAC playback specifications.
- **Audio/Video Sync**: Both branches share `decodebin`'s demuxer timestamps (`PTS`). Dedicated `queue` elements decouple video/audio encoding so neither stream stalls preroll, and `mp4mux` interleaves packets strictly by `PTS`. When an input has no audio, the audio branch is omitted completely so `mp4mux` never stalls waiting for an audio pad.

## 4. When Stream Copying Is Possible vs When Re-encoding Is Required
- **Stream copy (remuxing without re-encoding)** is valid **only when**:
  1. The source container preserves explicit **DTS** (`MP4`/`MOV`, `MPEG-TS`, `FLV`) — containers like Matroska (`.mkv`) omit DTS, which can corrupt B-frame timing if remuxed blindly into `mp4mux`,
  2. The video elementary stream is already **H.264** (`video/x-h264`),
  3. Its resolution already fits within the requested `WxH` box with even dimensions and square pixels (`PAR 1:1`), AND
  4. Audio is absent or already **AAC** (`audio/mpeg`, MPEG-2/4).
  - *Benefit*: Near-instant execution (~10–50x faster than transcoding) with zero generation quality loss.
- **Re-encoding is required whenever**:
  - Video codec differs (e.g., VP8, VP9, AV1, HEVC, MPEG-4 Part 2),
  - Video must be scaled down/normalized (resolution exceeds `WxH`, odd dimensions, non-square PAR, or non-`I420` pixel format),
  - Audio codec differs (e.g., Opus, Vorbis, PCM, MP3, AC-3), or
  - User explicitly changes encoding quality/bitrate/profile.

## 5. Assumptions & Limitations
- Selects the **first** video stream and **first** audio stream; secondary audio tracks and subtitle streams are ignored.
- Uses software CPU encoding (`x264enc`, `avenc_aac`); hardware encoders (`vaapih264enc`, `nvh264enc`) can be swapped into [src/convert.c](src/convert.c) if GPU acceleration is needed.
- Stream-copy eligibility checks codec and resolution (`H.264` + `AAC`); exotic H.264 profiles (e.g., 10-bit High 4:4:4) in an input file would require re-encoding rather than `--copy` for universal browser playback.
