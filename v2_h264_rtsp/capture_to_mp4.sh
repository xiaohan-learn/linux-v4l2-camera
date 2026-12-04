#!/bin/sh
# capture_to_mp4.sh — 从 UVC 摄像头采集，MPP 硬件编码 H.264，封装成 mp4
#
# 用法:
#   ./capture_to_mp4.sh [device] [width] [height] [frames] [output]
#   ./capture_to_mp4.sh                          # 全部用默认值
#   ./capture_to_mp4.sh /dev/video9 640 480 150 /tmp/out.mp4
#
# 默认值:
#   device=/dev/video9  width=640  height=480  frames=150  output=/tmp/capture.mp4
#
# 管线说明:
#   v4l2src      从 USB 摄像头采集（UVC 免驱，输出 YUY2）
#   videoconvert YUY2 -> NV12（MPP 编码器要求 NV12 输入）
#   mpph264enc   Rockchip VPU 硬件编码 H.264（非软件 x264enc，CPU 占用低）
#   h264parse    码流解析，配合 mp4mux 封装
#   mp4mux       H.264 裸流封装成 mp4（VLC 可直接播放）
#   -e           发送 EOS，使 mp4mux 写入文件头（moov）；直接 Ctrl+C 会得到坏文件

set -e

DEV="${1:-/dev/video9}"
W="${2:-640}"
H="${3:-480}"
FRAMES="${4:-150}"
OUT="${5:-/tmp/capture.mp4}"

if [ ! -e "$DEV" ]; then
    echo "error: device $DEV not found" >&2
    echo "check: ls /dev/video* and v4l2-ctl --list-devices" >&2
    exit 1
fi

echo "capture: $DEV ${W}x${H}, ${FRAMES} frames -> $OUT"
gst-launch-1.0 -e \
    v4l2src device="$DEV" num-buffers="$FRAMES" \
    ! "video/x-raw,format=YUY2,width=${W},height=${H}" \
    ! videoconvert \
    ! "video/x-raw,format=NV12" \
    ! mpph264enc \
    ! h264parse \
    ! mp4mux \
    ! filesink location="$OUT"

echo "done: $OUT"
echo "check: ls -l $OUT && file $OUT"
