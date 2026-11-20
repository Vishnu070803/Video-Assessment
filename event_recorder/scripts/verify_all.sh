#!/usr/bin/env bash
set -euo pipefail

# End-to-end automated verification for event_recorder:
#  1. Source unavailable rejection
#  2. Trigger with <5s pre-event history (pre shortfall reported)
#  3. Normal event (~5-6s pre + 10s post)
#  4. Overlapping events (extended clip: ~5-6s pre + 4s + 10s post)
#  5. Source killed mid-recording (playable clip + post shortfall reported)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${PROJECT_DIR}"

OUT_DIR="./test_clips"
LOG_FILE="./test_verification.log"
FIFO="/tmp/.event_recorder_test_fifo_$$"
RTSP_PORT=8554

rm -rf "${OUT_DIR}" "${LOG_FILE}" "${FIFO}"
mkdir -p "${OUT_DIR}"
mkfifo "${FIFO}"

cleanup() {
    exec 3>&- 2>/dev/null || true
    kill "${REC_PID:-}" "${SRC_PID:-}" 2>/dev/null || true
    pkill -P "${SRC_PID:-999999}" 2>/dev/null || true
    rm -f "${FIFO}"
}
trap cleanup EXIT INT TERM

echo "=== [TEST 1] Source Unavailable Rejection ==="
(sleep 1; echo "e"; sleep 1; echo "q") | ./event_recorder "rtsp://127.0.0.1:8599/none" "${OUT_DIR}" | tee -a "${LOG_FILE}"

echo ""
echo "=== Starting RTSP Loopback Source ==="
./scripts/run_rtsp_src.sh "./sample_loop.mp4" "${RTSP_PORT}" >"./.rtsp_src.log" 2>&1 &
SRC_PID=$!
for _ in $(seq 1 120); do
    if grep -q "Looping " "./.rtsp_src.log" 2>/dev/null; then
        break
    fi
    sleep 0.25
done
sleep 2

echo "=== Starting Event Recorder ==="
./event_recorder "rtsp://127.0.0.1:${RTSP_PORT}/cam" "${OUT_DIR}" < "${FIFO}" | tee -a "${LOG_FILE}" &
REC_PID=$!
exec 3>"${FIFO}"

# Wait until capture reports stream active
for _ in $(seq 1 40); do
    if grep -q "Stream active" "${LOG_FILE}" 2>/dev/null; then
        break
    fi
    sleep 0.25
done

echo ""
echo "=== [TEST 2] Early Trigger (<5s history: waiting 2.5s after stream active) ==="
sleep 2.5
echo "e" >&3
sleep 12

echo ""
echo "=== [TEST 3] Ordinary Event (full 5-6s pre-event buffer) ==="
echo "s" >&3
sleep 0.5
echo "e" >&3
sleep 12

echo ""
echo "=== [TEST 4] Overlapping Events (trigger, wait 4s, trigger again -> extend) ==="
echo "e" >&3
sleep 4
echo "e" >&3
sleep 12

echo ""
echo "=== [TEST 5] Source Killed Mid-Recording (trigger, wait 4s, kill RTSP source) ==="
echo "e" >&3
sleep 4
echo "[VERIFY] Killing RTSP source now..."
pkill -P "${SRC_PID}" 2>/dev/null || true
kill "${SRC_PID}" 2>/dev/null || true
sleep 5

echo "q" >&3
exec 3>&-
wait "${REC_PID}" || true

echo ""
echo "============================================================"
echo " FFPROBE VERIFICATION OF SAVED CLIPS"
echo "============================================================"
for mp4 in "${OUT_DIR}"/*.mp4; do
    echo "--- Clip: ${mp4} ---"
    ffprobe -v error -select_streams v:0 \
        -show_entries format=duration,size:stream=codec_name,width,height,r_frame_rate,start_time \
        -of default=noprint_wrappers=1 "${mp4}"
    first_kf=$(ffprobe -v error -select_streams v:0 -read_intervals "%+#1" \
        -show_entries frame=key_frame,pkt_pts_time -of csv=p=0 "${mp4}")
    echo "first_frame(key_frame,pts_time)=${first_kf}"
    json="${mp4%.mp4}.json"
    if [[ -f "${json}" ]]; then
        cat "${json}"
    fi
    echo ""
done

