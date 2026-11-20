#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="${ROOT_DIR}/assets"
OUT_FILE="${OUT_DIR}/sample_source.mp4"

DURATION="${1:-45}"
FPS="${2:-30}"

mkdir -p "${OUT_DIR}"

echo "Generating ${DURATION}s 1280x720@${FPS}fps H.264 sample video -> ${OUT_FILE}"
ffmpeg -y -hide_banner -loglevel warning \
  -f lavfi -i "testsrc2=size=1280x720:rate=${FPS}:duration=${DURATION}" \
  -vf "drawtext=text='SRC FRAME %{n}':x=20:y=20:fontsize=28:fontcolor=white:box=1:boxcolor=black@0.6" \
  -c:v libx264 -preset fast -pix_fmt yuv420p -g "${FPS}" -bf 0 -b:v 2500k \
  -movflags +faststart \
  "${OUT_FILE}"

ffprobe -v error -select_streams v:0 \
  -show_entries stream=codec_name,width,height,r_frame_rate,nb_frames,duration \
  -of default=noprint_wrappers=1 "${OUT_FILE}"
echo "Done: ${OUT_FILE}"

