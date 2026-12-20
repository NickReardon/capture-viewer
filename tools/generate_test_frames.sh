#!/usr/bin/env bash
# Regenerates the synthetic test files in tests/data with the FFmpeg command-line tool.
# The files are small enough to commit, so CI runners without the FFmpeg CLI can use them.
set -euo pipefail

data_dir="$(cd "$(dirname "$0")/.." && pwd)/tests/data"
mkdir -p "$data_dir"
ffmpeg_quiet=(ffmpeg -hide_banner -loglevel error -y)

# Flat mid gray: full range Y, Cb and Cr all decode to 128.
# A capture card's MJPEG is a baseline JPEG with 4:2:2 chroma and full range, so the test frame is too.
"${ffmpeg_quiet[@]}" -f lavfi -i "color=c=0x808080:s=64x32" -frames:v 1 \
    -pix_fmt yuvj422p -c:v mjpeg -q:v 2 -f mjpeg "$data_dir/still_gray_64x32_422.mjpg"

# Replay files: half a second of a moving test pattern, as a device's raw and MJPEG modes deliver it.
# The NV12 file carries a 1 kHz stereo tone, as a capture card's audio interface would.
"${ffmpeg_quiet[@]}" -f lavfi -i "testsrc2=s=64x36:r=30" -f lavfi -i "sine=f=1000:r=48000" -t 0.5 \
    -pix_fmt nv12 -c:v rawvideo -c:a pcm_s16le -ac 2 "$data_dir/replay_nv12_64x36_30fps_tone.avi"
"${ffmpeg_quiet[@]}" -f lavfi -i "testsrc2=s=64x36:r=30" -t 0.5 \
    -pix_fmt yuyv422 -c:v rawvideo "$data_dir/replay_yuy2_64x36_30fps.avi"
"${ffmpeg_quiet[@]}" -f lavfi -i "testsrc2=s=64x36:r=60" -t 0.5 \
    -pix_fmt yuvj422p -c:v mjpeg -q:v 3 "$data_dir/replay_mjpeg_64x36_60fps.avi"

# A tenth of a second, for the unplug and replug test: with --replay-end lost each end of the file is a lost
# device, so 50 cycles take seconds, not minutes. Raw YUY2, because Linux CI builds have no FFmpeg for MJPEG.
"${ffmpeg_quiet[@]}" -f lavfi -i "testsrc2=s=64x36:r=60" -t 0.1 \
    -pix_fmt yuyv422 -c:v rawvideo "$data_dir/replay_yuy2_64x36_60fps_short.avi"
# 30 fps MJPEG for frame-rate checks on Windows CI, whose WARP software renderer cannot hold 60 fps
# in the 1280x720 window (issue #62).
"${ffmpeg_quiet[@]}" -f lavfi -i "testsrc2=s=64x36:r=30" -t 0.5 \
    -pix_fmt yuvj422p -c:v mjpeg -q:v 3 "$data_dir/replay_mjpeg_64x36_30fps.avi"
