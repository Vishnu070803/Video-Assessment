#!/usr/bin/env bash
set -euo pipefail

# Automated verification suite for video_converter using the real UHD input video
# and format/codec variants derived from it.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${PROJECT_DIR}"

REAL_VIDEO="../3545482-uhd_3840_2160_30fps.mp4"
IN_DIR="./test_inputs"
OUT_DIR="./test_outputs"
rm -rf "${IN_DIR}" "${OUT_DIR}"
mkdir -p "${IN_DIR}" "${OUT_DIR}"

if [[ ! -f "${REAL_VIDEO}" ]]; then
    echo "Missing real input video: ${REAL_VIDEO}" >&2
    exit 1
fi

echo "=== Preparing Test Inputs from ${REAL_VIDEO} ==="
# 1. 4:3 (640x480) VP8 + Opus in WebM (tests audio + aspect ratio fit)
ffmpeg -hide_banner -loglevel error -y -t 5 -i "${REAL_VIDEO}" \
    -vf "scale=640:480:force_original_aspect_ratio=decrease,pad=640:480:(ow-iw)/2:(oh-ih)/2" \
    -c:v libvpx -b:v 800k -c:a libopus -b:a 96k \
    "${IN_DIR}/input_audio_4x3.webm"

# 2. 16:9 (854x480) MPEG-4 silent in AVI (tests no-audio + even rounding fit into 640x480 -> 640x360)
ffmpeg -hide_banner -loglevel error -y -t 5 -i "${REAL_VIDEO}" \
    -vf "scale=854:480" -an -c:v mpeg4 -q:v 5 \
    "${IN_DIR}/input_silent_16x9.avi"

# 3. 720p H.264 + AAC in MP4 (tests --copy remux with DTS preserved)
ffmpeg -hide_banner -loglevel error -y -t 5 -i "${REAL_VIDEO}" \
    -vf "scale=1280:720" -c:v libx264 -pix_fmt yuv420p -c:a aac -b:a 128k \
    "${IN_DIR}/input_h264_aac.mp4"

# 4. Same H.264+AAC in MKV (tests --copy fallback because MKV omits DTS)
ffmpeg -hide_banner -loglevel error -y -i "${IN_DIR}/input_h264_aac.mp4" -c copy \
    "${IN_DIR}/input_h264_aac.mkv"

# 5. Non-media text file (tests unsupported input rejection)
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
echo "=== [TEST 2] Real 4K UHD MP4 (3840x2160) -> 1280x720 & 640x480 ==="
./video_converter "${REAL_VIDEO}" "${OUT_DIR}/out_4k_to_720p.mp4" 1280x720
./video_converter "${REAL_VIDEO}" "${OUT_DIR}/out_4k_to_640x480.mp4" 640x480

echo ""
echo "=== [TEST 3] WebM (VP8 640x480 4:3 + Opus) -> MP4 fit inside 1280x720 ==="
./video_converter "${IN_DIR}/input_audio_4x3.webm" "${OUT_DIR}/out_audio_4x3.mp4" 1280x720

echo ""
echo "=== [TEST 4] AVI (MPEG-4 854x480 16:9, NO audio) -> MP4 fit inside 640x480 ==="
./video_converter "${IN_DIR}/input_silent_16x9.avi" "${OUT_DIR}/out_silent_16x9.mp4" 640x480

echo ""
echo "=== [TEST 5] Quality Comparison (low / medium / high) ==="
for q in low medium high; do
    ./video_converter "${IN_DIR}/input_h264_aac.mp4" "${OUT_DIR}/out_q_${q}.mp4" 640x480 --quality "${q}"
done

echo ""
echo "=== [TEST 6] Stream Copy (--copy) on 4K/720p MP4 vs oversized/MKV fallback ==="
./video_converter "${REAL_VIDEO}" "${OUT_DIR}/out_4k_copy.mp4" 3840x2160 --copy
./video_converter "${REAL_VIDEO}" "${OUT_DIR}/out_4k_copy_fallback.mp4" 1280x720 --copy
./video_converter "${IN_DIR}/input_h264_aac.mp4" "${OUT_DIR}/out_copy.mp4" 1280x720 --copy
./video_converter "${IN_DIR}/input_h264_aac.mkv" "${OUT_DIR}/out_mkv_fallback.mp4" 1280x720 --copy

echo ""
echo "=== [TEST 7] FFPROBE Verification (H.264, yuv420p, AAC, moov faststart) ==="
for mp4 in "${OUT_DIR}/out_4k_to_720p.mp4" "${OUT_DIR}/out_audio_4x3.mp4" "${OUT_DIR}/out_silent_16x9.mp4" "${OUT_DIR}/out_4k_copy.mp4" "${OUT_DIR}/out_copy.mp4"; do
    echo "--- ${mp4} ---"
    ffprobe -v error \
        -show_entries format=format_name,duration,size:stream=codec_type,codec_name,profile,pix_fmt,width,height,r_frame_rate,sample_rate \
        -of default=noprint_wrappers=1 "${mp4}"
    python3 -c "
data = open('${mp4}', 'rb').read(65536)
moov = data.find(b'moov')
mdat = data.find(b'mdat')
print(f'faststart_check: moov@{moov}, mdat@{mdat} ->', 'PASS (moov before mdat)' if (moov != -1 and (mdat == -1 or moov < mdat)) else 'FAIL')
"
done
