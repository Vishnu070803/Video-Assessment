#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
EVIDENCE_DIR="${ROOT_DIR}/evidence"
REAL_VIDEO="${ROOT_DIR}/../3545482-uhd_3840_2160_30fps.mp4"
SOURCE_VIDEO="${ROOT_DIR}/assets/sample_source.mp4"

DURATION=30
PORT=5000

cd "${ROOT_DIR}"

make

if [[ ! -f "${SOURCE_VIDEO}" ]]; then
  if [[ ! -f "${REAL_VIDEO}" ]]; then
    echo "Missing real input video: ${REAL_VIDEO}" >&2
    exit 1
  fi
  mkdir -p "${ROOT_DIR}/assets"
  echo "Preparing 45s 720p@30fps source clip from ${REAL_VIDEO}..."
  ffmpeg -y -hide_banner -loglevel warning -stream_loop -1 -i "${REAL_VIDEO}" -t 45 \
    -vf "scale=1280:720" -r 30 -c:v libx264 -preset fast -pix_fmt yuv420p -g 30 -bf 0 -b:v 2500k -an \
    -movflags +faststart "${SOURCE_VIDEO}"
fi

rm -rf "${EVIDENCE_DIR}"
mkdir -p "${EVIDENCE_DIR}"

run_case() {
  local name="$1"
  local gop="$2"
  local loss="$3"
  local backlog="$4"
  local fix="$5"
  local extra_rx="$6"

  local case_dir="${EVIDENCE_DIR}/${name}"
  mkdir -p "${case_dir}"

  echo "=== Running ${name} (gop=${gop} loss=${loss} backlog=${backlog}ms fix=${fix}) ==="

  GST_DEBUG="libav:4,h264parse:3,rtpjitterbuffer:3" \
  GST_DEBUG_NO_COLOR=1 \
  GST_DEBUG_FILE="${case_dir}/gst_debug.log" \
  ./udp_receiver \
    -p "${PORT}" \
    -d "$((DURATION + 3))" \
    -l "${loss}" \
    -s 42 \
    -w "${backlog}" \
    -f "${fix}" \
    -c "${case_dir}/metrics.csv" \
    ${extra_rx} \
    > "${case_dir}/receiver.log" 2>&1 &
  local rx_pid=$!

  for _ in $(seq 1 50); do
    if grep -q "\[receiver\] READY" "${case_dir}/receiver.log" 2>/dev/null; then
      break
    fi
    sleep 0.1
  done

  ./udp_sender \
    -i "${SOURCE_VIDEO}" \
    -p "${PORT}" \
    -g "${gop}" \
    -b 2000 \
    -d "${DURATION}" \
    > "${case_dir}/sender.log" 2>&1

  wait "${rx_pid}" || true

  local libav_errs
  libav_errs=$(grep -ciE "concealing|error while decoding MB|missing reference|corrupt" "${case_dir}/gst_debug.log" || true)
  grep "\[receiver\] SUMMARY" "${case_dir}/receiver.log" || true
  echo "  libav_errors=${libav_errs}"
}

# 0. Clean baseline
run_case "00_baseline" 150 0.0 0 none "-o ${EVIDENCE_DIR}/00_baseline/snapshots"

# 1. Backlog before/after
run_case "01_backlog_before" 150 0.0 45 none ""
run_case "02_backlog_after_leaky" 150 0.0 45 leaky ""
run_case "03_backlog_after_optimized" 150 0.0 45 optimized ""

# 2. Packet loss before/after (GOP 150 vs GOP 30)
run_case "04_loss_gop150" 150 0.02 0 none \
  "-o ${EVIDENCE_DIR}/04_loss_gop150/snapshots -r ${EVIDENCE_DIR}/04_loss_gop150/output_gop150.mp4"
run_case "05_loss_gop30" 30 0.02 0 none \
  "-o ${EVIDENCE_DIR}/05_loss_gop30/snapshots -r ${EVIDENCE_DIR}/05_loss_gop30/output_gop30.mp4"

echo "Done. All logs and outputs saved in evidence/."
