#!/usr/bin/env bash
set -euo pipefail

# Starts a local RTSP loopback stream using mediamtx + ffmpeg.
# Usage: ./scripts/run_rtsp_src.sh [input_mp4] [rtsp_port]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
REAL_VIDEO="${PROJECT_DIR}/../3545482-uhd_3840_2160_30fps.mp4"
VIDEO_FILE="${1:-${PROJECT_DIR}/sample_loop.mp4}"
RTSP_PORT="${2:-8554}"
STREAM_URL="rtsp://127.0.0.1:${RTSP_PORT}/cam"

if [[ ! -f "${VIDEO_FILE}" ]]; then
    if [[ ! -f "${REAL_VIDEO}" ]]; then
        echo "[RTSP-SRC] Missing input video: ${REAL_VIDEO}" >&2
        exit 1
    fi
    echo "[RTSP-SRC] Preparing 720p loopback clip from ${REAL_VIDEO}: ${VIDEO_FILE}"
    ffmpeg -hide_banner -loglevel error -y -i "${REAL_VIDEO}" \
        -vf "scale=1280:720" -r 30 -c:v libx264 -preset fast -pix_fmt yuv420p -g 30 -b:v 2000k -an \
        "${VIDEO_FILE}"
fi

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
