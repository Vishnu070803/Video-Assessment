# Video conversion tool design notes

## 1. How the tool is structured

The codebase is split across three small C modules sharing [src/app.h](src/app.h).

### Input probing and geometry ([src/probe.c](src/probe.c))

Before building a GStreamer pipeline, `probe_file` uses `GstDiscoverer` (`gstreamer-pbutils-1.0`) to read the container type, duration, video codec, width, height, pixel aspect ratio (PAR), frame rate, and audio codec. Missing files, non-media files, and audio-only files fail right away with a clear error message and non-zero exit code. After conversion finishes, `probe_file` runs on the output MP4 to confirm it is readable and print the before/after summary table.

### Conversion pipelines ([src/convert.c](src/convert.c))

In re-encode mode, the pipeline runs:

```text
filesrc -> decodebin
  video -> queue -> videoconvert -> videoscale
        -> video/x-raw,format=I420,width=W,height=H,pixel-aspect-ratio=1/1
        -> x264enc (pass=qual, quantizer=CRF) -> video/x-h264,profile=main -> h264parse -> mp4mux.video_0
  audio -> queue -> audioconvert -> audioresample -> avenc_aac (128 kbps) -> aacparse -> mp4mux.audio_0  (only if has_audio)
mp4mux faststart=true -> filesink
```

In stream-copy mode (`--copy`, when eligible), it swaps `decodebin` and the encoders for `filesrc -> parsebin -> h264parse (+ aacparse) -> mp4mux faststart=true -> filesink`.

If a pipeline error or `SIGINT`/`SIGTERM` happens mid-run, `unlink()` deletes the incomplete output file so a broken MP4 is never left behind.

## 2. Scaling, aspect ratio, and even dimensions

### Keeping true proportions

Some inputs have non-square pixels (`PAR != 1:1`), so the display aspect ratio is computed first:

$$\text{DAR} = \frac{W_{\text{in}} \cdot \text{PAR}_{\text{num}}}{H_{\text{in}} \cdot \text{PAR}_{\text{den}}}$$

Comparing `DAR` to the target box ratio (`max_w / max_h`) picks the limiting side:
- If $\text{DAR} \ge \text{target\_ar}$ (width-limited): $W = \text{max\_w}$ and $H = \text{round}(\text{max\_w} / \text{DAR})$.
- Otherwise (height-limited): $H = \text{max\_h}$ and $W = \text{round}(\text{max\_h} \cdot \text{DAR})$.

The pipeline sets `pixel-aspect-ratio=1/1` on the scaled output so browsers do not need to stretch non-square pixels.

### Even rounding and no black bars

H.264 YUV 4:2:0 (`I420`) stores chroma at half width and half height, so both dimensions must be even. The target bounds are rounded down to even (`req & ~1`), and the scaled width and height are rounded to the nearest even integer (`(val + 1) & ~1`) clamped inside `[2, max]`.

I chose not to pad outputs with black bars (`letterbox` or `pillarbox`). Instead, the output fits strictly inside the requested `WxH` box at its natural aspect ratio (for example, 4:3 `640x480` in `1280x720` becomes `960x720`, and 16:9 `854x480` in `640x480` becomes `640x360`). Fixed-canvas padding can be enabled if needed by adding `add-borders=true` on `videoscale` with `width=req_w,height=req_h` in [src/convert.c](src/convert.c).

## 3. Browser playback and A/V sync

### Browser compatibility

- Video: H.264 Main profile (`profile=main`) with 8-bit YUV 4:2:0 (`I420`), avoiding 10-bit or 4:4:4 formats that browsers reject.
- Audio: AAC-LC (`avenc_aac` + `aacparse`).
- Faststart MP4: `mp4mux faststart=true` writes the `moov` index atom before `mdat` so Chrome, Firefox, Edge, and Safari can start playing and seeking before downloading the entire file.

Every test output was checked with `ffprobe` (`codec_name`, `profile`, `pix_fmt`), a binary header scan confirming `moov` sits ahead of `mdat`, and HTML5 `<video>` playback in Google Chrome 157 (`readyState=4`, `out_4k_to_720p.mp4`, `out_audio_4x3.mp4`, `out_silent_16x9.mp4`, and `out_copy.mp4` all loaded and played with no media errors). Full conversion tables and `ffprobe` checks are saved in [test_verification.log](test_verification.log).

### Keeping audio and video in sync

Both branches keep the demuxer timestamps (`PTS`) from `decodebin`. Placing a `queue` on each branch keeps video and audio encoding from blocking each other during preroll, and `mp4mux` interleaves packets by `PTS`. When an input has no audio track, the audio branch is omitted so `mp4mux` does not hang waiting for an audio pad that never arrives.

## 4. Stream copy vs re-encoding

Remuxing without re-encoding (`--copy`) runs 10 to 50 times faster with zero quality loss, but it is only safe when all four checks pass:
1. The source container stores explicit `DTS` (`MP4`/`MOV`, `MPEG-TS`, or `FLV`). Matroska (`.mkv`) leaves out `DTS`, which can break B-frame ordering if copied straight into `mp4mux`.
2. Video is already H.264 (`video/x-h264`).
3. Input width and height already fit inside `WxH`, are even, and use square pixels (`PAR 1:1`).
4. Audio is absent or already AAC (`audio/mpeg`, MPEG-2 or MPEG-4).

If any check fails, the tool prints the reason and falls back to re-encoding. Re-encoding is always needed when changing video or audio codecs (such as VP8, Opus, MPEG-4, or Vorbis), scaling down, fixing odd dimensions or non-square PAR, or applying a CRF quality preset.

## 5. Limits

- Multi-track files: Only the first video stream and first audio stream are kept; extra audio tracks and subtitles are ignored.
- CPU encoding: Uses `x264enc` and `avenc_aac` on CPU; hardware encoders (`vaapih264enc`, `nvh264enc`) can be swapped into [src/convert.c](src/convert.c) if needed.
- Stream-copy profiles: `--copy` checks codec (`H.264` + `AAC`) and dimensions, so an input encoded in an unsupported H.264 profile (like 10-bit High 4:4:4) would still need re-encoding without `--copy` for browser playback.
