#!/usr/bin/env bash
set -euo pipefail

# Starts a local RTSP loopback stream using mediamtx + ffmpeg.
# Usage: ./scripts/run_rtsp_src.sh [input_mp4] [rtsp_port]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
VIDEO_FILE="${1:-${PROJECT_DIR}/sample_loop.mp4}"
RTSP_PORT="${2:-8554}"
STREAM_URL="rtsp://127.0.0.1:${RTSP_PORT}/cam"

# Generate a 15-second synthetic 30fps test video with burnt-in timestamp & frame counter
if [[ ! -f "${VIDEO_FILE}" ]]; then
    echo "[RTSP-SRC] Generating sample test video: ${VIDEO_FILE}"
    ffmpeg -hide_banner -loglevel error -y \
        -f lavfi -i "testsrc2=size=640x360:rate=30:duration=15" \
        -c:v libx264 -pix_fmt yuv420p -g 30 -b:v 1500k \
        "${VIDEO_FILE}"
fi

# Minimal mediamtx config in project temp dir
MTX_CFG="${PROJECT_DIR}/.mediamtx.yml"
cat > "${MTX_CFG}" <<EOF
rtspAddress: :${RTSP_PORT}
rtmp: no
hls: no
webrtc: no
srt: no
paths:
  all_others:
EOF

cleanup() {
    echo "[RTSP-SRC] Stopping ffmpeg and mediamtx..."
    kill "${FFMPEG_PID:-}" "${MTX_PID:-}" 2>/dev/null || true
    rm -f "${MTX_CFG}"
}
trap cleanup EXIT INT TERM

echo "[RTSP-SRC] Starting mediamtx on port ${RTSP_PORT}..."
mediamtx "${MTX_CFG}" >"${PROJECT_DIR}/.mediamtx.log" 2>&1 &
MTX_PID=$!
sleep 1

echo "[RTSP-SRC] Looping ${VIDEO_FILE} -> ${STREAM_URL} (Ctrl+C to stop)"
ffmpeg -hide_banner -loglevel warning -re -stream_loop -1 -i "${VIDEO_FILE}" \
    -c:v libx264 -preset ultrafast -tune zerolatency -pix_fmt yuv420p -g 30 -b:v 1500k \
    -f rtsp -rtsp_transport tcp "${STREAM_URL}" &
FFMPEG_PID=$!

wait "${FFMPEG_PID}"
