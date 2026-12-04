#!/bin/sh
# stream_udp.sh — 从摄像头采集，MPP 硬编码 H.264，通过 RTP over UDP 推到 PC
#
# 用法:
#   ./stream_udp.sh <PC_IP> [device] [width] [height] [bps] [port]
#   ./stream_udp.sh 192.168.1.5                        # 全部用默认值
#   ./stream_udp.sh 192.168.1.5 /dev/video9 640 480 1000000 1234
#
# 参数:
#   PC_IP   接收端（PC）IP 地址，必填
#   device  摄像头节点，默认 /dev/video9
#   width   宽，默认 640
#   height  高，默认 480
#   bps     目标码率，默认 1000000（1Mbps）
#   port    UDP 端口，默认 1234
#
# 管线说明:
#   v4l2src -> videoconvert(YUY2->NV12) -> mpph264enc(VPU 硬编) -> h264parse
#   -> rtph264pay(打包 RTP) -> udpsink(发到 PC 的 UDP 端口)
#
#   rtph264pay config-interval=1：每个关键帧都带 SPS/PPS，
#   否则接收端中途加入时无法解码，画面黑屏。
#
# 接收端（PC）用同目录的 m5.sdp.example 改好 IP 后，VLC 打开即可收流。
# 注意：这是 RTP over UDP 裸流，没有 RTSP 会话控制（PLAY/PAUSE/SETUP）。
#       若板子装有 rtspclientsink，可把 udpsink 换成 rtspclientsink
#       location=rtsp://<server>/<path>，即成为完整 RTSP 推流，数据面 RTP 部分相同。

set -e

PC_IP="$1"
if [ -z "$PC_IP" ]; then
    echo "usage: $0 <PC_IP> [device] [width] [height] [bps] [port]" >&2
    echo "example: $0 192.168.1.5" >&2
    exit 1
fi

DEV="${2:-/dev/video9}"
W="${3:-640}"
H="${4:-480}"
BPS="${5:-1000000}"
PORT="${6:-1234}"

if [ ! -e "$DEV" ]; then
    echo "error: device $DEV not found" >&2
    exit 1
fi

echo "stream: $DEV ${W}x${H} @ ${BPS}bps -> udp://${PC_IP}:${PORT}"
echo "receiver: VLC open m5.sdp (set c=IN IP4 ${PC_IP}, m=video ${PORT} RTP/AVP 96)"
echo "press Ctrl+C to stop"

gst-launch-1.0 \
    v4l2src device="$DEV" \
    ! "video/x-raw,format=YUY2,width=${W},height=${H},framerate=30/1" \
    ! videoconvert \
    ! mpph264enc bps="$BPS" gop=30 rc-mode=cbr \
    ! h264parse \
    ! rtph264pay config-interval=1 pt=96 \
    ! udpsink host="$PC_IP" port="$PORT"
