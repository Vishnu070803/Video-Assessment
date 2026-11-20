# Video Corruption and Delay Investigation

Small C + GStreamer testbed to reproduce and fix H.264-over-UDP video issues locally:
- clear video drifting several seconds behind live (receiver processing backlog)
- blocky / incomplete frames from UDP packet loss (with GOP 150 vs GOP 30 recovery comparison)

Read [DESIGN.md](DESIGN.md) for the initial analysis, investigation steps, before/after results, and trade-offs.

---

## Requirements

Tested on Ubuntu Linux (CPU-only):
- `gcc`, `make`, `pkg-config`
- GStreamer 1.20 (`libgstreamer1.0-dev`, `gstreamer1.0-tools`, `plugins-base`, `plugins-good`, `plugins-bad`, `plugins-ugly`, `libav`)
- Cairo dev headers (`libcairo2-dev`)
- `ffmpeg` (only used once to generate the local sample clip)

Install on Ubuntu/Debian:
```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential pkg-config libgstreamer1.0-dev libcairo2-dev \
  gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
  gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav ffmpeg
```

---

## Build and Run All Tests

From inside `video_debugging/`:

```bash
# Build udp_sender and udp_receiver
make

# Generate 45s 720p@30fps H.264 test file (assets/sample_source.mp4)
bash scripts/generate_sample_video.sh

# Run all 6 before/after cases and save logs/CSVs/snapshots/MP4s under evidence/
bash scripts/run_tests.sh
```

---

## Running Sender and Receiver Manually

Start `udp_receiver` first in terminal 1, then `udp_sender` in terminal 2. Pass `-v` to `udp_receiver` if you want a live video window instead of headless `fakesink`.

Baseline (faults disabled):
```bash
# Terminal 1
./udp_receiver -p 5000 -d 33 -l 0.0 -w 0 -f none

# Terminal 2
./udp_sender -i assets/sample_source.mp4 -p 5000 -g 150 -b 2000 -d 30
```

Receiver backlog (Before vs After):
```bash
# Before fix: 45 ms per-frame Cairo OSD work + unbounded queue (delay climbs >14s)
./udp_receiver -p 5000 -d 33 -w 45 -f none -c /tmp/backlog_before.csv

# After fix A: bounded leaky queue after decoder (delay stays ~115 ms)
./udp_receiver -p 5000 -d 33 -w 45 -f leaky -c /tmp/backlog_leaky.csv

# After fix B: optimized callback (delay ~16 ms, full 30 fps)
./udp_receiver -p 5000 -d 33 -w 45 -f optimized -c /tmp/backlog_opt.csv
```

Controlled packet loss (GOP 150 vs GOP 30):
```bash
# Receiver with 2% deterministic RTP loss (seed 42) and libav logs
GST_DEBUG="libav:4,h264parse:3,rtpjitterbuffer:3" \
  ./udp_receiver -p 5000 -d 33 -l 0.02 -s 42 -o /tmp/snaps -r /tmp/out.mp4

# Sender before (5s GOP)
./udp_sender -i assets/sample_source.mp4 -p 5000 -g 150 -b 2000 -d 30

# Sender after (1s GOP for faster IDR recovery)
./udp_sender -i assets/sample_source.mp4 -p 5000 -g 30 -b 2000 -d 30
```

---

## Equivalent `gst-launch-1.0` Commands

Sender:
```bash
gst-launch-1.0 -e \
  filesrc location=assets/sample_source.mp4 ! qtdemux ! h264parse ! avdec_h264 ! \
  videoconvert ! videorate ! video/x-raw,framerate=30/1 ! \
  clockoverlay time-format="SEND %H:%M:%S" halignment=right valignment=top shaded-background=true ! \
  videoconvert ! video/x-raw,format=I420 ! identity sync=true ! \
  x264enc tune=zerolatency speed-preset=ultrafast bitrate=2000 key-int-max=150 bframes=0 byte-stream=true ! \
  h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au ! \
  rtph264pay pt=96 config-interval=-1 mtu=1400 ! \
  udpsink host=127.0.0.1 port=5000 sync=false async=false
```

Receiver (with `netsim` packet loss and bounded leaky queue):
```bash
GST_DEBUG="libav:4" gst-launch-1.0 \
  udpsrc port=5000 buffer-size=2097152 \
  caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H264,payload=96" ! \
  netsim drop-probability=0.02 ! \
  rtpjitterbuffer latency=50 drop-on-latency=true ! \
  rtph264depay ! h264parse ! avdec_h264 max-threads=1 output-corrupt=true ! \
  videoconvert ! queue max-size-buffers=2 leaky=downstream ! autovideosink sync=false qos=false
```

---

## Files

- [Makefile](Makefile) — builds `udp_sender` and `udp_receiver`
- [src/sender.c](src/sender.c) — live-paced H.264/RTP/UDP sender
- [src/receiver.c](src/receiver.c) — UDP receiver with fault toggles, fixes, and logging
- [scripts/generate_sample_video.sh](scripts/generate_sample_video.sh) — generates `assets/sample_source.mp4`
- [scripts/run_tests.sh](scripts/run_tests.sh) — runs all before/after cases into `evidence/`
- [DESIGN.md](DESIGN.md) — analysis, investigation plan, results, and trade-offs
- [evidence/](evidence/) — raw logs, per-second CSVs, PNG snapshots, and recorded MP4s
