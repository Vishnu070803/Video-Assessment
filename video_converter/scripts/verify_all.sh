#!/usr/bin/env bash
set -euo pipefail

# Automated verification suite for video_converter:
#  1. Error handling (missing file, unsupported non-media file, invalid resolution)
#  2. Input WITH audio (WebM: VP8 4:3 640x480 + Opus -> MP4 H.264 960x720? fit inside 1280x720 = 960x720 + AAC)
#  3. Input WITHOUT audio (AVI: MPEG-4 16:9 854x480 silent -> MP4 H.264 fit inside 640x480 = 640x360, no audio)
#  4. Optional: Quality comparison (low vs medium vs high -> size & time)
#  5. Optional: Stream copy (--copy on already-compliant H.264+AAC MKV vs non-compliant WebM fallback)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${PROJECT_DIR}"

IN_DIR="./test_inputs"
OUT_DIR="./test_outputs"
rm -rf "${IN_DIR}" "${OUT_DIR}"
mkdir -p "${IN_DIR}" "${OUT_DIR}"

echo "=== Generating Test Inputs ==="
# Input 1: 4:3 (640x480) VP8 + Opus in WebM (not browser-MP4 compatible; tests audio + aspect ratio fit)
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "testsrc2=size=640x480:rate=25:duration=5" \
    -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=5" \
    -c:v libvpx -b:v 800k -c:a libopus -b:a 96k \
    "${IN_DIR}/input_audio_4x3.webm"

# Input 2: 16:9 (854x480) MPEG-4 silent in AVI (tests no-audio + even rounding fit into 640x480 -> 640x360)
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "testsrc2=size=854x480:rate=30:duration=5" \
    -an -c:v mpeg4 -q:v 5 \
    "${IN_DIR}/input_silent_16x9.avi"

# Input 3: Already H.264 (640x360) + AAC in MP4 (tests --copy fast remux with DTS preserved)
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "testsrc2=size=640x360:rate=30:duration=5" \
    -f lavfi -i "sine=frequency=660:sample_rate=44100:duration=5" \
    -c:v libx264 -pix_fmt yuv420p -c:a aac -b:a 128k \
    "${IN_DIR}/input_h264_aac.mp4"

# Input 4: Same H.264+AAC in MKV (tests --copy safely falling back because MKV omits DTS)
ffmpeg -hide_banner -loglevel error -y -i "${IN_DIR}/input_h264_aac.mp4" -c copy \
    "${IN_DIR}/input_h264_aac.mkv"

# Input 5: Non-media text file (tests unsupported input rejection)
echo "not a video file" > "${IN_DIR}/corrupt.txt"

echo ""
echo "=== [TEST 1] Error Handling (expect non-zero exit codes) ==="
set +e
./video_converter "${IN_DIR}/does_not_exist.mp4" "${OUT_DIR}/err1.mp4" 1280x720
echo "  missing file exit=$?"
./video_converter "${IN_DIR}/corrupt.txt" "${OUT_DIR}/err2.mp4" 1280x720
echo "  unsupported file exit=$?"
./video_converter "${IN_DIR}/input_silent_16x9.avi" "${OUT_DIR}/err3.mp4" badres
echo "  bad resolution exit=$?"
set -e

echo ""
echo "=== [TEST 2] WebM (VP8 640x480 4:3 + Opus) -> MP4 fit inside 1280x720 ==="
./video_converter "${IN_DIR}/input_audio_4x3.webm" "${OUT_DIR}/out_audio_4x3.mp4" 1280x720

echo ""
echo "=== [TEST 3] AVI (MPEG-4 854x480 16:9, NO audio) -> MP4 fit inside 640x480 ==="
./video_converter "${IN_DIR}/input_silent_16x9.avi" "${OUT_DIR}/out_silent_16x9.mp4" 640x480

echo ""
echo "=== [TEST 4] Optional: Quality Comparison (low / medium / high) ==="
for q in low medium high; do
    ./video_converter "${IN_DIR}/input_audio_4x3.webm" "${OUT_DIR}/out_q_${q}.mp4" 640x480 --quality "${q}"
done

echo ""
echo "=== [TEST 5] Optional: Stream Copy (--copy) on MP4 (eligible) vs MKV (safe fallback) ==="
./video_converter "${IN_DIR}/input_h264_aac.mp4" "${OUT_DIR}/out_copy.mp4" 1280x720 --copy
./video_converter "${IN_DIR}/input_h264_aac.mkv" "${OUT_DIR}/out_mkv_fallback.mp4" 1280x720 --copy

echo ""
echo "=== [TEST 6] FFPROBE Verification (H.264, yuv420p, AAC, moov faststart) ==="
for mp4 in "${OUT_DIR}/out_audio_4x3.mp4" "${OUT_DIR}/out_silent_16x9.mp4" "${OUT_DIR}/out_copy.mp4"; do
    echo "--- ${mp4} ---"
    ffprobe -v error \
        -show_entries format=format_name,duration,size:stream=codec_type,codec_name,profile,pix_fmt,width,height,r_frame_rate,sample_rate \
        -of default=noprint_wrappers=1 "${mp4}"
    # Verify faststart: moov atom appears before mdat atom
    python3 -c "
data = open('${mp4}', 'rb').read(65536)
moov = data.find(b'moov')
mdat = data.find(b'mdat')
print(f'faststart_check: moov@{moov}, mdat@{mdat} ->', 'PASS (moov before mdat)' if (moov != -1 and (mdat == -1 or moov < mdat)) else 'FAIL')
"
done
