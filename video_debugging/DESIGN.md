# Video corruption and delay notes

## 1. The two failure cases

The stream shows two different problems: frames sometimes look blocky or half-drawn, and at other times the picture is clear but several seconds behind live. They usually have different causes, so they should be checked separately.

### Blocky or broken frames

When frames turn blocky or distorted, the main suspects are lost packets, broken H.264 parameters, or buffer layout mismatches.

- UDP packet loss: H.264 frames are split across multiple RTP packets. UDP does not resend missing packets, so losing even one packet breaks that frame. If the lost packet belonged to an IDR or a reference P-frame, every frame after it stays broken until the next clean IDR arrives.
- High bitrate and IP fragmentation: Higher bitrates pack more UDP packets into each frame, especially on large IDR frames. Larger bursts fill socket buffers faster and raise the chance of a drop. If a UDP packet is larger than the path MTU (about 1472 bytes), IP splits it into fragments, and losing one fragment drops the whole datagram.
- Drops on the sender: Putting a leaky `queue` between the encoder and `rtph264pay` lets backpressure drop encoded frames blindly. Dropping a keyframe or reference frame breaks decoding for all frames that depend on it.
- Slow receiver blocking `udpsrc`: Slow decoding on its own causes lag, not blockiness. However, if backpressure stalls the thread reading from `udpsrc`, the OS UDP receive buffer (`SO_RCVBUF`) fills up and drops packets before GStreamer reads them.
- Long GOP intervals: A long gap between keyframes does not cause packet loss, but it keeps blockiness on screen for seconds while the decoder waits for the next IDR.

Two GStreamer issues we have run into before can also cause broken video even with zero packet loss:

1. Old SPS/PPS cached between `h264parse` and `rtph264pay`: When `h264parse` sits right before `rtph264pay`, they can pick `stream-format=avc` instead of `byte-stream`. In `avc` mode, `rtph264pay` saves the first SPS/PPS from caps and ignores new SPS/PPS sent on later IDR frames (for example after a hardware encoder resets). Sending stale SPS/PPS breaks decoding on the receiver. We fixed this by putting a `video/x-h264,stream-format=byte-stream,alignment=au` capsfilter between `h264parse` and `rtph264pay`, or by moving `h264parse` elsewhere so `rtph264pay` reads live SPS/PPS from `byte-stream` buffers.
2. Row stride mismatch between hardware and software elements: Hardware DMA buffers often pad each row of pixels to a memory boundary, while software elements expect tightly packed rows. Mixing them without conversion causes blocky or jumping video even when the bitstream is valid. Placing `videoconvert` at the boundary or matching DMA alignment on both sides fixes it.

### Clear video falling behind live

When the picture stays sharp but drifts behind real time, frames are piling up in a queue instead of being dropped.

- Slow receiver work with a large or unbounded queue: If decoding, drawing overlays, or running analytics takes longer than the 33.3 ms frame budget at 30 fps, frames pile up inside any non-leaky `queue`. Nothing is lost, so the image looks clean while delay grows every second.
- Slow encoding on the sender: Heavy CPU load can slow down encoding so raw frames pile up ahead of the encoder. Default `x264enc` options like lookahead and B-frames also add delay unless turned off with `tune=zerolatency` and `bframes=0`.
- Falling back to TCP: If an RTSP stream switches from UDP to TCP, lost packets are resent and newer frames wait behind them. The picture stays clean, while delay climbs.
- Oversized buffers along the path: A huge `SO_RCVBUF`, a high `rtpjitterbuffer` `latency`, multi-threaded decoder queues, demuxer pre-buffering, or network bufferbloat can all hold seconds of video.
- Clock mismatch: Using `sync=true` without dropping late frames or slaving the clock can also make playback drift behind.

In short, packet loss usually breaks the picture, while slow processing or large queues usually add delay. Both can happen at once, so each needs its own check.

## 2. Isolating the cause

Before tuning pipeline flags, I would narrow down the problem with three checks.

### Check for packet loss

- Read `rtpjitterbuffer` stats (`num-lost`, `num-late`) or run `tcpdump`/`tshark` on the UDP port to look for RTP sequence gaps.
- Inspect H.264 slice headers (`frame_num` counts up per reference frame and resets at IDR) to see if reference frames are missing.
- Check OS UDP drop counters on the receiver with `nstat -az UdpInErrors UdpRcvbufErrors` or `netstat -su`. Rising `UdpRcvbufErrors` means the local socket buffer overflowed.

### Check the bitstream and decoder

- Save the H.264 stream on the sender right before `udpsink` and on the receiver right after `rtph264depay ! h264parse`.
- Compare caps (`byte-stream` vs `avc`) and verify that SPS/PPS match the stream.
- Turn on decoder logs with `GST_DEBUG=libav:4,h264parse:3`. If both bitstreams match with no RTP loss and play fine in `ffplay`, the bug is in the decoder setup or downstream stride conversion.

### Check queues and processing speed

- Log FPS right after decoding (`rx_fps`) and right before display (`disp_fps`). If `rx_fps` stays higher than `disp_fps`, frames are piling up downstream.
- Watch `current-level-buffers` on each `queue` and run `GST_TRACERS="latency;stats"` to see which element holds frames.
- Check per-thread CPU with `top -H` on both machines, and check `ss` or `tcpdump` to make sure the stream is still using UDP rather than TCP.

## 3. Local test setup

The hardware bugs above (encoder reset stale SPS/PPS and DMA stride mismatch) need real VPU/DMA hardware to reproduce properly. For this CPU-only testbed, I built two small C programs (`src/sender.c` and `src/receiver.c`) that use controlled UDP packet loss and a toggleable `cairooverlay` delay so every test repeats cleanly on any Linux machine.

### Sender (`udp_sender`)

`udp_sender` reads a 45s 720p@30fps H.264 clip (`assets/sample_source.mp4`), stamps a `clockoverlay` on each frame, paces output in real time with `identity sync=true`, encodes with `x264enc tune=zerolatency speed-preset=ultrafast bframes=0`, enforces `video/x-h264,stream-format=byte-stream,alignment=au` with `config-interval=-1` so SPS/PPS travel with every IDR, and sends RTP over UDP to `127.0.0.1:5000`.

### Receiver (`udp_receiver`)

`udp_receiver` reads UDP/RTP packets, decodes with `avdec_h264`, sends decoded frames through a queue (`proc_q`) into `cairooverlay`, and prints `rx_fps`, `disp_fps`, receiver delay, queue depth, queue drops, RTP loss, and IDR recovery time once per second.

Both faults are controlled by flags on `udp_receiver`:
- Backlog (`-w 45`): With `-w 0`, the `cairooverlay` callback returns right away. With `-w 45`, it draws a small text box and sleeps to hold each frame for 45 ms, exceeding the 33.3 ms budget for 30 fps.
- Packet loss (`-l 0.02 -s 42`): A pad probe on `udpsrc` drops 2% of RTP packets using seed `42` after letting the first 150 packets through so the decoder locks onto the first IDR before drops start.

## 4. Test results

All six runs used a 45-second 720p@30fps clip built from `../3545482-uhd_3840_2160_30fps.mp4`, sent at 2000 kbps for 30 seconds. Raw logs, CSV files, PNG frames, and recorded MP4s are saved in [evidence/](evidence/).

| Case | Config | Rx Frames | Disp Frames | Avg Delay (ms) | Max Delay (ms) | Max Queue | Queue Drops | RTP Lost | `libav` Errors | Clean IDRs | Avg Recovery (s) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `00_baseline` | No fault, `gop=150` | 759 | 759 | 110.8 | 757.0 | 8 | 0 | 0 | 0 | 5 | - |
| `01_backlog_before` | `45 ms` OSD, unbounded queue | 768 | 449 | 5510.5 | 11587.9 | 334 | 0 | 0 | 0 | 5 | - |
| `02_backlog_after_leaky` | `45 ms` OSD, `leaky=downstream` (`max=2`) | 770 | 441 | 113.4 | 147.0 | 2 | 329 | 0 | 0 | 5 | - |
| `03_backlog_after_optimized` | Optimized callback (`-f optimized`) | 768 | 768 | 13.5 | 28.2 | 1 | 0 | 0 | 0 | 5 | - |
| `04_loss_gop150` | `2%` RTP loss, `gop=150` (5 s IDR) | 765 | 765 | 96.7 | 496.8 | 14 | 0 | 210 | 142 | 0 | - |
| `05_loss_gop30` | `2%` RTP loss, `gop=30` (1 s IDR) | 882 | 882 | 49.4 | 316.8 | 6 | 0 | 222 | 180 | 4 | 7.52 |

### Backlog and rising delay

With the 45 ms `cairooverlay` sleep and an unbounded queue (`01_backlog_before`), `libav` errors stayed at `0` and steady `rx_fps` stayed around `30.0`, while `disp_fps` fell to `17.0` and delay grew steadily:

| Time | Delay | Queue depth |
| --- | ---: | ---: |
| 1 s | 183.2 ms | 8 |
| 5 s | 1808.9 ms | 60 |
| 10 s | 4032.9 ms | 126 |
| 15 s | 6208.3 ms | 192 |
| 20 s | 8369.1 ms | 255 |
| 25 s | 10521.9 ms | 321 |
| 26 s | 10773.7 ms | 334 |

Delay peaked at `11.59 s` (`11587.9 ms` at `t=27s`). Switching `proc_q` (after `avdec_h264`, on raw decoded frames) to `max-size-buffers=2 leaky=downstream` (`02_backlog_after_leaky`) kept delay flat around 110 to 118 ms for the whole run, dropping `329` old raw frames with `0` decoder errors. Removing the slow callback work (`03_backlog_after_optimized`) brought average delay down to `13.5 ms` across all `768` frames.

### Packet loss and IDR recovery

At 2% RTP drop with `gop=150` (`04_loss_gop150`), `rtpjitterbuffer` counted `210` lost packets and `avdec_h264` logged `142` concealment warnings. Because each 5-second IDR spans many RTP packets, none of the IDRs arrived untouched (`clean_idrs=0`) during the 30-second run once loss began, leaving blockiness visible for long stretches while average delay stayed under `97 ms`.

Lowering the keyframe interval to `gop=30` (`05_loss_gop30`) under the same 2% drop rate (`222` lost packets) let `4` clean IDRs through after warmup (`3` full recoveries averaging `7.52 s`, `12.89 s` max), with average delay at `49.4 ms`.

Saved images and clips:
- Clean baseline frame: [frame_0090.png](evidence/00_baseline/snapshots/frame_0090.png)
- GOP 150 corruption and recovery: [04_loss_gop150/snapshots/](evidence/04_loss_gop150/snapshots/) and [output_gop150.mp4](evidence/04_loss_gop150/output_gop150.mp4)
- GOP 30 faster recovery: [05_loss_gop30/snapshots/](evidence/05_loss_gop30/snapshots/) and [output_gop30.mp4](evidence/05_loss_gop30/output_gop30.mp4)

## 5. Conclusions and limits

The local runs show both behaviors clearly:
- A 45 ms per-frame slowdown behind an unbounded queue keeps the picture clear while pushing playback over 11.5 seconds behind in 27 seconds. A small `leaky=downstream` queue after decoding caps delay around 113 ms at the cost of lower display FPS (~17 fps instead of 30 fps).
- Leaky queues belong on raw frames (before encode or after decode), never on compressed H.264 frames where dropping a reference frame breaks later frames.
- A 2% UDP drop rate causes `libav` concealment errors (`142` to `180` warnings) and visible blockiness while keeping queue latency low. Shortening GOP from 150 to 30 increases clean IDR opportunities (`4` clean IDRs vs `0`), though more IDRs take slightly more bits and can still lose packets themselves.
- Reliable transports like TCP or SRT avoid blockiness on packet loss, but retransmits add delay and can cause the exact multi-second lag we want to avoid in live video.
- Loopback testing on `127.0.0.1` repeats cleanly, but it does not reproduce real Wi-Fi jitter, router bufferbloat, MTU drops, or hardware VPU/DMA quirks. Finding the exact cause on a live device still requires packet captures, `GST_DEBUG` logs, and queue checks on that system.
