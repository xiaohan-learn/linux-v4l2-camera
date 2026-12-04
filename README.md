# Linux V4L2 Camera

基于 **RK3568 开发板** 的摄像头采集项目，含两个阶段：

- **v1_capture**：V4L2 mmap 零拷贝采集 → YUYV 整数定点转 RGB → libjpeg 存 jpg；支持真假帧源切换、采集与编码线程解耦。
- **v2_h264_rtsp**：MPP 硬件编码 H.264 → 本地存 mp4 或 RTP over UDP 网络实时推流。

两个阶段均已在真机验证通过。

---

## 特性

| 特性 | 说明 |
|------|------|
| **V4L2 mmap 零拷贝采集** | 标准 8 步 ioctl 流程，内核缓冲直接映射到用户态，避免逐帧 read 的拷贝开销 |
| **真假帧源切换** | `acquire_frame` / `release_frame` 抽象为接口，`FAKE_CAPTURE` 条件编译切换；无硬件时可验证整条数据流，上板只改宏 |
| **采集 / 处理解耦** | `image_proc.c` 只处理"一块 YUYV 缓冲 + 宽高"，与帧源无关，换设备不改业务代码 |
| **多线程生产者消费者** | 采集线程与编码存盘线程经 4 槽环形队列解耦，存图不阻塞采集；100 帧稳定性测试无丢帧，valgrind 零泄漏 |
| **MPP 硬件编码 H.264** | 用 Rockchip VPU（`mpph264enc`）替代软件编码，CPU 占用低；YUYV→NV12 转换后送编码器 |
| **网络实时推流** | RTP over UDP + SDP 描述文件，PC 端 VLC 实时收流；脚本参数化，换设备/IP 不改代码 |

---

## 硬件平台

- **板子**：正点原子 AtomPi-CA1（RK3568 四核 A55，2GB + 32GB eMMC，Debian 5.10 内核）
- **摄像头**：UVC 免驱 USB 摄像头，`/dev/video9`，支持 YUYV 640×480@30fps
- **验证**：2026-11-30 真机跑通，`./multi_real` 拍出 5 张 640×480 jpg

---

## 采集流程

```
open → VIDIOC_QUERYCAP → VIDIOC_S_FMT → VIDIOC_REQBUFS
     → VIDIOC_QUERYBUF + mmap → VIDIOC_QBUF(全部入队) → VIDIOC_STREAMON
     → 循环{ VIDIOC_DQBUF → 处理 → VIDIOC_QBUF } → VIDIOC_STREAMOFF → munmap → close
```

两个关键处理：
- `VIDIOC_S_FMT` 后读回驱动实际格式（驱动可能改写请求的分辨率/像素格式）
- `VIDIOC_DQBUF` 取帧处理后必须 `VIDIOC_QBUF` 归还，否则缓冲耗尽后采集阻塞

---

## 图像处理

- **YUYV → RGB**：整数定点运算，系数 ×256、结果右移 8 位，避开浮点（适配无 FPU 平台），精度损失 ≤ 1/256
- **libjpeg 编码**：`jpeg_create_compress → jpeg_std_error → jpeg_stdio_dest → 填参数 → set_defaults/quality → start → 逐行 write_scanlines → finish/destroy`

---

## 编译运行

依赖：`libjpeg-dev`

```bash
sudo apt install -y libjpeg-dev
cd v1_capture

# 假帧模式（默认，无需硬件）：输出 th_00.jpg ~ th_04.jpg 测试彩条
gcc -Wall -Wextra -pthread multi_camera.c image_proc.c -o multi -ljpeg
./multi

# 真帧模式（接 UVC 摄像头）：输出真实场景 jpg
gcc -Wall -Wextra -pthread -DFAKE_CAPTURE=0 multi_camera.c image_proc.c -o multi_real -ljpeg
./multi_real
```

或在仓库根目录用 Makefile：

```bash
make multi         # 假帧
make multi_real    # 真帧
make clean
```

换设备只需修改 `multi_camera.c` 顶部的 `DEV_NODE` 宏，处理链无需改动。

### v2：H.264 硬编码与网络推流

```bash
cd v2_h264_rtsp
chmod +x *.sh

# 存 mp4（默认 640x480 / 150 帧）
./capture_to_mp4.sh

# 网络推流（参数为接收端 PC 的 IP）
./stream_udp.sh 192.168.1.5
# PC 端：复制 m5.sdp.example 为 m5.sdp，改 c=IN IP4 为 PC 的 IP，VLC 打开
```

详细参数与管线原理见 `v2_h264_rtsp/README.md`。

---

## 目录结构

```
.
├── README.md
├── Makefile
├── .gitignore
├── v1_capture/
│   ├── multi_camera.c   # V4L2 采集 + 帧源接口 + 生产者消费者
│   ├── image_proc.c     # YUYV→RGB + libjpeg 编码（+ 假帧源）
│   └── image_proc.h     # 处理模块公共接口
└── v2_h264_rtsp/
    ├── README.md        # 硬编码与推流说明
    ├── capture_to_mp4.sh   # 采集 → H.264 硬编 → 存 mp4
    ├── stream_udp.sh       # 采集 → H.264 硬编 → RTP over UDP 推流
    └── m5.sdp.example      # PC 端 VLC 收流用的 SDP 模板
```

---

## 演进路线

| 版本 | 内容 | 状态 |
|------|------|------|
| v1_capture | V4L2 mmap 采集 → YUYV转RGB → libjpeg 存 jpg + 真假帧源 + 多线程 | ✅ 完成（真机验证） |
| v2_h264_rtsp | MPP H.264 硬编码 → 存 mp4 / RTP over UDP 网络推流 | ✅ 完成（真机验证） |

---

## 已知问题

- 真机画面在暖色灯光下略偏暖。经白纸 + 黑色物体对照验证：白区接近纯白、黑区接近纯黑，确认 YUV→RGB 转换系数正常（非 full-range/limited-range 不匹配），偏色来自环境光与摄像头自动白平衡。
- UDP 裸流在 WiFi 下偶有花屏（丢包所致）。缓解：VLC 网络缓存调至 3000-5000ms、降低推流码率、或改用 RTSP over TCP。
