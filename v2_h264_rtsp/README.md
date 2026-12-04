# v2 · H.264 硬编码与网络推流

基于 Rockchip MPP 的 H.264 硬件编码，以及 GStreamer 实现的两种输出：本地存 mp4、网络实时推流。

## 功能

| 脚本 | 作用 | 输出 |
|------|------|------|
| `capture_to_mp4.sh` | 摄像头采集 → MPP 硬编 → 封装 mp4 | `/tmp/capture.mp4`（可播放） |
| `stream_udp.sh` | 摄像头采集 → MPP 硬编 → RTP over UDP | `udp://<PC_IP>:1234`（实时流） |

## 依赖

板端（RK3568 / Debian）：
```bash
sudo apt install -y gstreamer1.0-tools gstreamer1.0-plugins-good gstreamer1.0-plugins-bad
```

确认关键插件存在：
```bash
gst-inspect-1.0 mpph264enc    # Rockchip MPP H.264 编码器
gst-inspect-1.0 rtph264pay    # RTP 打包
gst-inspect-1.0 videoconvert  # 色彩空间转换
ls -l /dev/mpp_service        # VPU 设备节点
```

PC 端：VLC media player（用于收流验证）。

## 用法一：存 mp4

```bash
./capture_to_mp4.sh
# 或指定参数
./capture_to_mp4.sh /dev/video9 640 480 150 /tmp/out.mp4

# 验证
file /tmp/capture.mp4      # JPEG? 不，应为 ISO Media, MP4
```

`num-buffers=150` 让采集自动结束；`-e` 发送 EOS 使 mp4mux 写入文件头——直接 Ctrl+C 会得到无法播放的坏文件。

## 用法二：网络实时推流

**1. 确认网络**：板子和 PC 在同一网段，PC 能 ping 通板子。

**2. 板子推流**（脚本第一个参数是 PC 的 IP）：
```bash
./stream_udp.sh 192.168.1.5
```

**3. PC 端建 SDP 文件**：复制 `m5.sdp.example` 为 `m5.sdp`，改两行：
```
c=IN IP4 <PC 的 IP>          ← 改成实际 IP
m=video 1234 RTP/AVP 96      ← 端口对应脚本的 port 参数
```

**4. VLC 打开 `m5.sdp`** → 播放，即可实时看到摄像头画面。

## 管线原理

```
v4l2src(device=/dev/video9)
  → video/x-raw,format=YUY2,640x480       # UVC 摄像头输出 YUY2
  → videoconvert                           # YUY2 → NV12（MPP 要求）
  → mpph264enc(bps,gop,rc-mode=cbr)        # VPU 硬件编码 H.264
  → h264parse
  → rtph264pay(config-interval=1,pt=96)    # 打包 RTP，关键帧带 SPS/PPS
  → udpsink(host=PC_IP,port=1234)          # UDP 发送
```

- **为什么转 NV12**：YUY2 是打包格式（每像素 2 字节），MPP 编码器要求 NV12（YUV420 半平面）；`videoconvert` 做转换。这也是 Rockchip RGA 模块的典型用途。
- **为什么硬编码**：软编码（x264enc）在四核 A55 上编 720p 会让 CPU 占用飙升、设备发热；`mpph264enc` 走专用 VPU，CPU 占用很低。
- **config-interval=1**：每个关键帧携带 SPS/PPS 参数集，否则接收端中途加入时无法解码（黑屏）。

## 输出方式说明

当前网络推流是 **RTP over UDP 裸流 + SDP 描述文件**，没有 RTSP 会话控制（SETUP/PLAY/PAUSE）。

若板子装有 `rtspclientsink`（`gst-inspect-1.0 rtspclientsink` 验证），可把管线的 `udpsink` 换成：
```
! rtspclientsink location=rtsp://<server>:8554/<path>
```
即成为完整 RTSP 推流——数据面的 RTP 打包部分相同，只多了会话控制层。

## 已知问题

- **UDP 裸流偶有花屏**：WiFi 环境 UDP 丢包所致。缓解：VLC 网络缓存调至 3000-5000ms、降低 `bps`、或改用 RTSP over TCP。
- **板子系统时间未同步**：mp4 文件显示的时间戳可能是出厂日期，不影响文件内容。
