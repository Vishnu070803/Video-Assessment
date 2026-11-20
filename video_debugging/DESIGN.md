# Video Corruption and Delay Notes

## 1. Initial Analysis

The stream has two separate issues: sometimes frames turn blocky or incomplete, and other times the video is clear but several seconds behind. I do not assume they come from the same root cause. When video is clear and late, packets are arriving fine and getting queued somewhere. When frames are blocky, data is getting lost or decoded with the wrong parameters.

### Why frames can look blocky or incomplete

- IDR or P frame packets getting lost on the network. With H.264 over UDP there are no retransmits, and P frames depend on earlier frames. Losing even one UDP packet inside an IDR or P frame corrupts that frame and the error carries forward until the next clean IDR.
- Higher bitrates split each frame into more UDP packets. That makes large bursts (especially on IDR frames) more likely to overflow buffers and increases the chance that at least one packet of a frame goes missing. IP fragmentation (UDP payloads larger than the path MTU, usually ~1472 bytes) also makes this worse because losing one fragment drops the whole datagram.
- Drops on the sender side before the packets even hit the network. For example, if someone puts a leaky `queue` between the encoder and `rtph264pay`, backpressure causes it to drop encoded IDR or P frames blindly, which breaks the reference chain for everything after it.
- Receiver decode or render limits getting crossed at higher resolution or bitrate. Slow decoding on its own causes lag, not blockiness, but if backpressure stalls the thread reading from `udpsrc`, the OS UDP receive buffer (`SO_RCVBUF`) fills up and starts dropping packets before the decoder sees them.
- Long keyframe intervals (GOP). A long GOP does not cause packet loss, but it keeps corruption visible for seconds while the decoder waits for the next IDR.

**Two real-world cases we have actually seen and fixed in GStreamer pipelines:**

1. Stale cached SPS/PPS between `h264parse` and `rtph264pay`: when `h264parse` sits right in front of `rtph264pay`, they can negotiate `stream-format=avc` instead of `byte-stream`. In `avc` mode, `rtph264pay` caches the initial SPS/PPS from caps and does not update them even when updated SPS/PPS arrive in later IDR keyframes (for example, after a hardware VPU reinits mid-stream). It keeps injecting the old cached SPS/PPS and breaks decoding on the receiver. We resolved this by either placing a capsfilter (`video/x-h264,stream-format=byte-stream,alignment=au`) between `h264parse` and `rtph264pay`, or removing/moving `h264parse` (for example placing it before `appsink` instead), so `rtph264pay` works on `byte-stream` and pulls the live SPS/PPS directly from the real video buffer.
2. Memory stride misalignment between hardware and software elements: using certain combinations of hardware and software GStreamer elements can cause pixel row stride misalignment (hardware DMA buffers with aligned strides read by a software element expecting tightly packed rows). This shows up as blocky frames and noticeably jumping frames even when the network and bitstream are fine. We resolved this by inserting a safe element like `videoconvert` at the boundary or ensuring proper DMA memory alignment on both the sender and receiver hardware elements.

### Why the picture can be clear but several seconds behind

- Slow application processing on the receiver with an unbounded or large queue. If decoding, OSD drawing, or analytics takes longer than the frame period (33.3 ms for 30 fps) and frames sit in a non-leaky `queue`, nothing gets dropped so the picture stays clean while lag grows every second.
- Stressed encoder or sender pipeline. If CPU load on the sender slows down encoding while raw frames queue up ahead of the encoder, delay builds on the sender side. Default `x264enc` settings like lookahead (`rc-lookahead`) and B-frames also add buffering unless tuned for low latency (`tune=zerolatency`, `bframes=0`).
- Fallback to TCP (if RTSP is in the path). If a client silently falls back from UDP to TCP, any lost packet on the network gets requested again and TCP waits for the retransmit. Newer valid frames stack up behind it, so the picture stays clear while delay keeps growing over time.
- Large static buffers along the path, such as an oversized `SO_RCVBUF` holding seconds of compressed video when the reader is slightly slow, a high `rtpjitterbuffer` `latency` setting, multi-threaded decoder buffering, demuxer pre-buffering, or network bufferbloat.
- Clock drift between sender and receiver when `sync=true` paces frames on the local clock without dropping late frames or slaving the clock.

---

## 2. How I Would Isolate the Real Cause

Before changing anything on a live system, I would separate packet loss, decoder issues, and slow app processing with a few targeted checks:

1. Check for packet loss first:
   - Look at RTP sequence gaps using `rtpjitterbuffer` stats (`num-lost`, `num-late`) or a quick `tcpdump`/`tshark` capture on the UDP port.
   - Check H.264 slice headers (`frame_num` increments per reference frame and resets on IDR) to confirm if reference P frames are missing.
   - Check kernel UDP drop counters on the receiver (`nstat -az UdpInErrors UdpRcvbufErrors` or `netstat -su`). Rising `UdpRcvbufErrors` means the receiver dropped packets locally in the OS socket buffer rather than on the network.
2. Isolate decoder vs bitstream problems:
   - Tee the encoded H.264 stream on the sender right before `udpsink` and on the receiver right before the decoder (`rtph264depay ! h264parse`).
   - Verify the buffer caps (`byte-stream` vs `avc`) and check that SPS/PPS match the active video parameters.
   - Turn on decoder logs (`GST_DEBUG=libav:4,h264parse:3`). If the sender and receiver bitstreams match (no RTP loss, valid headers) and decode fine in a reference decoder like `ffplay`, yet the app still shows blocky frames, the problem is in the decoder or downstream stride/format conversion.
3. Isolate slow receiver processing and queueing:
   - Log frame rate right after decoding (`rx_fps`) and right before display (`disp_fps`). If `rx_fps > disp_fps`, downstream processing is too slow.
   - Watch `current-level-buffers` on internal `queue` elements and run `GST_TRACERS="latency;stats"` to see which element is holding frames.
   - Check per-thread CPU (`top -H`) on both sender and receiver, and verify with `ss`/`tcpdump` that the stream is actually still on UDP and did not fall back to TCP.

---

## 3. Local Reproduction Setup

The two hardware cases mentioned above (VPU reinit stale SPS/PPS and DMA stride misalignment) require actual VPU/DMA hardware to trigger realistically. For this CPU-only local setup, I stuck to controlled UDP packet loss (for corruption) and a toggleable `cairooverlay` processing stall (for delay) because both are easy to enable/disable and repeat with identical results on any machine. In `src/sender.c`, I still enforce `video/x-h264,stream-format=byte-stream,alignment=au` with `config-interval=-1` between `h264parse` and `rtph264pay` as good practice so SPS/PPS are sent inline with every IDR frame.

I wrote two small C programs using GStreamer and Cairo (`src/sender.c` and `src/receiver.c`) so everything runs locally on CPU with no extra dependencies:

- `udp_sender` reads a 45s 720p@30fps H.264 clip (`assets/sample_source.mp4`), adds a `clockoverlay`, paces frames in real time with `identity sync=true`, encodes with `x264enc tune=zerolatency speed-preset=ultrafast bframes=0`, enforces `video/x-h264,stream-format=byte-stream,alignment=au` with `config-interval=-1`, and sends RTP over UDP to `127.0.0.1:5000`.
- `udp_receiver` receives UDP/RTP, decodes with `avdec_h264`, passes frames through a `queue` (`proc_q`) into `cairooverlay`, and logs `rx_fps`, `disp_fps`, receiver-side delay (`delay`), queue level, drops, RTP lost count, and IDR recovery time every second.
- Both faults are toggled from command-line flags on the same binary:
  - Receiver backlog (`-w 45`): when `-w 0`, the `cairooverlay` draw callback just returns immediately. When `-w 45` is set, it draws a small HUD and holds the callback for 45 ms per frame (longer than the 33.3 ms budget for 30 fps).
  - Packet loss (`-l 0.02 -s 42`): a pad probe right on `udpsrc` drops 2% of RTP packets using a fixed seed (`42`) after an initial 150-packet warmup so the receiver locks onto the first IDR cleanly before loss begins.

---

## 4. Experiment Results (Before vs After)

All runs used the same 720p@30fps clip at 2000 kbps for 30 seconds. Raw CSVs, logs, PNG snapshots, and recorded MP4 clips are in [evidence/](evidence/).

| Case | Config | Steady Rx FPS | Steady Disp FPS | Avg Delay (ms) | Max Delay (ms) | Max Queue | Queue Drops | RTP Lost | `libav` Errors | Avg Recovery (s) | Max Recovery (s) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `00_baseline` | No fault, `gop=150` | 28.8 | 28.8 | 18.2 | 135.6 | 0 | 0 | 0 | 0 | — | — |
| `01_backlog_before` | `45 ms` OSD, unbounded queue | 30.0 | 16.6 | 7300.8 | 14597.5 | 413 | 0 | 0 | 0 | — | — |
| `02_backlog_after_leaky` | `45 ms` OSD, `leaky=downstream` (`max=2`) | 29.0 | 16.1 | 115.1 | 170.8 | 2 | 411 | 0 | 0 | — | — |
| `03_backlog_after_optimized` | Optimized callback (`-f optimized`) | 28.8 | 28.8 | 15.7 | 38.8 | 1 | 0 | 0 | 0 | — | — |
| `04_loss_gop150` | `2%` RTP loss, `gop=150` (5 s IDR) | 30.0 | 30.0 | 18.7 | 117.4 | 1 | 0 | 151 | 94 | 4.88 | 4.93 |
| `05_loss_gop30` | `2%` RTP loss, `gop=30` (1 s IDR) | 29.0 | 29.1 | 18.2 | 114.7 | 2 | 0 | 152 | 120 | 1.77 | 4.77 |

### Backlog: Delay Over Time (`metrics.csv`)

With the 45 ms `cairooverlay` stall and an unbounded queue (`01_backlog_before`), `libav_errors` stayed `0` (picture stayed clear), `rx_fps` stayed at `30.0`, `disp_fps` dropped to `16.6`, and delay climbed steadily:

- `t=1s`: `235 ms` (`q=11`)
- `t=5s`: `1902 ms` (`q=63`)
- `t=10s`: `4146 ms` (`q=130`)
- `t=15s`: `6311 ms` (`q=196`)
- `t=20s`: `8557 ms` (`q=263`)
- `t=25s`: `10788 ms` (`q=330`)
- `t=30s`: `13122 ms` (`q=400`, peaking at `14.6 s`)

Switching `proc_q` (after `avdec_h264`, on decoded raw frames) to `max-size-buffers=2 leaky=downstream` (`02_backlog_after_leaky`) kept delay flat around `110–117 ms` for the entire run (`411` stale raw frames dropped, `0` decoder errors). Optimizing out the slow callback (`03_backlog_after_optimized`) brought delay back down to `15.7 ms` and restored full display FPS.

### Packet Loss: Decoder Errors and Recovery (`GOP 150` vs `GOP 30`)

At 2% RTP drop with `gop=150` (`04_loss_gop150`), `rtpjitterbuffer` reported `151` lost packets and `avdec_h264` logged `94` concealment errors, for example:

```text
INFO libav :0:: concealing 880 DC, 880 AC, 880 MV errors in P frame
```

Latency stayed flat at `18.7 ms` (so packet loss did not cause lag), while blocky artifacts persisted for an average of `4.88 s` (`4.93 s` max) waiting for a clean IDR (`2` clean IDRs in 30 s).

Shortening the keyframe interval to `gop=30` (`05_loss_gop30`) under the same 2% drop rate (`152` lost packets) let `13` clean IDRs through and cut average recovery time from `4.88 s` down to `1.77 s` while keeping latency at `18.2 ms`.

Visual snapshots and recordings are saved in `evidence/`:
- Clean baseline: [frame_0090.png](evidence/00_baseline/snapshots/frame_0090.png)
- Blocky frames under 2% loss and IDR recovery: [04_loss_gop150/snapshots/](evidence/04_loss_gop150/snapshots/) and [output_gop150.mp4](evidence/04_loss_gop150/output_gop150.mp4)
- Faster recovery with `gop=30`: [05_loss_gop30/snapshots/](evidence/05_loss_gop30/snapshots/) and [output_gop30.mp4](evidence/05_loss_gop30/output_gop30.mp4)

---

## 5. Conclusions, Trade-Offs, and Limitations

### What is confirmed vs what is still a hypothesis

- Confirmed locally: a 45 ms per-frame slowdown behind an unbounded queue produces clean video that drifts >14 s behind in 30 s; putting a small `leaky=downstream` queue after decoding caps delay at ~115 ms with no corruption; 2% UDP/RTP loss produces `libav` concealment errors and visible blockiness while latency stays low (~18 ms); shortening GOP from 150 to 30 cuts average recovery time from 4.88 s to 1.77 s.
- Still hypotheses for the original scenario: without captures and logs from the real setup, we cannot say for sure whether the original corruption came from network drops, `SO_RCVBUF` overflow, stale `avc` SPS/PPS caching, or stride issues, or whether the original lag came from receiver processing, encoder load, oversized buffers, or TCP fallback.

### Trade-offs and limitations

- Leaky queue after the decoder keeps live delay low without corrupting H.264 references, but it trades away display smoothness (16.1 fps instead of 30 fps) whenever processing falls behind. Also, a leaky queue should only be placed on raw frames (before encode or after decode), never on compressed H.264 NALUs.
- Shorter GOP (`gop=30` vs `gop=150`) recovers much faster from UDP loss, but frequent IDR frames take more bits at the same bitrate and do not stop packets from dropping (`120` vs `94` concealment events because larger IDRs mean slightly more packets can get hit). If an IDR itself loses a packet, recovery still waits for the next clean IDR.
- Reliable transport (TCP or SRT) avoids blocky frames when packets drop, but retransmissions add delay and can create the exact multi-second lag we want to avoid in live video.
- Running on localhost (`127.0.0.1`) is great for repeatable tests, but it does not reproduce real Wi-Fi jitter, router bufferbloat, MTU fragmentation drops, or hardware VPU/DMA quirks.
