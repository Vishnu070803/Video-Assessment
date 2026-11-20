# Video corruption and delay testbed

This C and GStreamer testbed reproduces two H.264-over-UDP video problems locally:
- clear video falling several seconds behind live because of slow receiver work
- blocky or broken frames caused by UDP packet loss, comparing a 150-frame GOP against a 30-frame GOP

See [DESIGN.md](DESIGN.md) for the full notes, test setup, results, and limits.

## Requirements

Tested on Ubuntu Linux (CPU only):
- `gcc`, `make`, `pkg-config`
- GStreamer 1.20 (`libgstreamer1.0-dev`, `gstreamer1.0-tools`, `plugins-base`, `plugins-good`, `plugins-bad`, `plugins-ugly`, `libav`)
- Cairo headers (`libcairo2-dev`)
- `ffmpeg` (used once to build the sample video)

Install command on Ubuntu or Debian:

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential pkg-config libgstreamer1.0-dev libcairo2-dev \
  gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
  gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav ffmpeg
```

## Build and run all tests

From inside `video_debugging/`:

```bash
# Build udp_sender and udp_receiver
make

# Run all 6 test cases (creates assets/sample_source.mp4 from ../3545482-uhd_3840_2160_30fps.mp4 if missing)
# and saves logs, CSVs, snapshots, and MP4s under evidence/
bash scripts/run_tests.sh
```

## Running sender and receiver by hand

Start `udp_receiver` in terminal 1, then start `udp_sender` in terminal 2. Add `-v` to `udp_receiver` if you want a live video window instead of `fakesink`.

Clean baseline (no faults):

```bash
# Terminal 1
./udp_receiver -p 5000 -d 33 -l 0.0 -w 0 -f none

# Terminal 2
./udp_sender -i assets/sample_source.mp4 -p 5000 -g 150 -b 2000 -d 30
```

Receiver backlog test:

```bash
# Unbounded queue with 45 ms per-frame Cairo work (delay climbs past 14 s)
./udp_receiver -p 5000 -d 33 -w 45 -f none -c /tmp/backlog_before.csv

# Bounded leaky queue after the decoder (delay stays near 115 ms)
./udp_receiver -p 5000 -d 33 -w 45 -f leaky -c /tmp/backlog_leaky.csv

# Fast callback with no artificial sleep (delay around 16 ms, full 30 fps)
./udp_receiver -p 5000 -d 33 -w 45 -f optimized -c /tmp/backlog_opt.csv
```

Packet loss test (GOP 150 vs GOP 30):

```bash
# Receiver dropping 2% of RTP packets with seed 42
GST_DEBUG="libav:4,h264parse:3,rtpjitterbuffer:3" \
  ./udp_receiver -p 5000 -d 33 -l 0.02 -s 42 -o /tmp/snaps -r /tmp/out.mp4

# 5-second GOP on the sender
./udp_sender -i assets/sample_source.mp4 -p 5000 -g 150 -b 2000 -d 30

# 1-second GOP on the sender for faster recovery
./udp_sender -i assets/sample_source.mp4 -p 5000 -g 30 -b 2000 -d 30
```

## Equivalent `gst-launch-1.0` pipelines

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

Receiver (with 2% packet loss via `netsim` and a leaky queue):

```bash
GST_DEBUG="libav:4" gst-launch-1.0 \
  udpsrc port=5000 buffer-size=2097152 \
  caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H264,payload=96" ! \
  netsim drop-probability=0.02 ! \
  rtpjitterbuffer latency=50 drop-on-latency=true ! \
  rtph264depay ! h264parse ! avdec_h264 max-threads=1 output-corrupt=true ! \
  videoconvert ! queue max-size-buffers=2 leaky=downstream ! autovideosink sync=false qos=false
```

## Files

- [Makefile](Makefile): builds `udp_sender` and `udp_receiver`
- [src/sender.c](src/sender.c): live-paced H.264/RTP/UDP sender
- [src/receiver.c](src/receiver.c): UDP receiver with fault flags, fixes, and per-second logging
- [scripts/run_tests.sh](scripts/run_tests.sh): prepares `assets/sample_source.mp4` from `../3545482-uhd_3840_2160_30fps.mp4` and runs all 6 test cases into `evidence/`
- [DESIGN.md](DESIGN.md): investigation notes, test results, and trade-offs
- [evidence/](evidence/): logs, CSV files, PNG frames, and recorded MP4s
