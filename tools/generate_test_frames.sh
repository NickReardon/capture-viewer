#!/usr/bin/env bash
# Regenerates the synthetic frames in tests/data with the FFmpeg command-line tool.
# A capture card's MJPEG is a baseline JPEG with 4:2:2 chroma and full range, so the test frame is too.
set -euo pipefail

data_dir="$(cd "$(dirname "$0")/.." && pwd)/tests/data"
mkdir -p "$data_dir"

# Flat mid gray: full range Y, Cb and Cr all decode to 128.
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "color=c=0x808080:s=64x32" -frames:v 1 \
    -pix_fmt yuvj422p -c:v mjpeg -q:v 2 -f mjpeg "$data_dir/still_gray_64x32_422.mjpg"
