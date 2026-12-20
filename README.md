# RK3568 室内入口事件录像与实时预览

[最新验证](docs/improvement/preview-player-20261220.md)记录录像包校验、高清降档和播放器实测。双档预览仅在[独立实验](experiments/preview/README.md)中启用，不改变默认 RTSP 服务。

主线使用单颗 IMX415。传感器经 ISP 输出两路图像，mainpath 持续编码 1080p 视频，selfpath 提供人员检测输入。连续命中时主路保存可解码的前情片段，并通过 RTSP/TCP 提供局域网预览。

```mermaid
flowchart LR
  S[IMX415] --> ISP[CSI-2 / ISP]
  ISP --> M[主路 1080p NV12]
  ISP --> D[副路 640×360 NV12]
  D --> W[独立检测进程 · RGA / RKNN]
  W -->|带来源的结果消息| E[主路事件状态机]
  M --> H[MPP H.264 编码]
  H --> R[预录环] --> E
  H --> T[RTSP/TCP]
  E --> F[事件文件] --> MP[MP4 交付]
```

## #68 上的重构版本

当前运行组合为 S21 录像服务和独立的 S22 网页监控。IMX415 以 30 FPS 送入主路，副路以 latest15 采样。主路确认 MPP 归还输入并成功回队后才发布编码包。检测只传结果，按来源和时间匹配。写盘与 MP4 交付分离，监督器检查本次实例的实际进度。

[实现、编译与运行边界](docs/improvement/entrance-delivery.md) · [同板性能、正式验收与日志](evidence/2026-12-12-entrance-delivery/README.md) · [本机看板](web/monitor/README.md) · [部署配置](deploy/entrance30/91-s21.conf)

## #62 上的原构建入口

已验证环境为 RK3568、IMX415、Rockchip Linux 4.19.232 #62，板上已有匹配的 rkaiq、MPP、RGA、RKNN 与模型。先核对[依赖、模型指纹与停止方法](docs/overview/final-system.md)。在仓库根目录执行：

```sh
make -j2 entrance
./camera_demo imx415-isp entrance /var/tmp/entrance-run-001
```

使用一个尚不存在的绝对目录。默认 RTSP 端口为 8554，客户端通过 `rtsp://板卡地址:8554/live` 观看。事件交付状态见运行目录的 `*.delivery.json`。需要无人员配合验证文件链路时，使用[手动触发模式](docs/overview/final-system.md)。

## 终端监测与历史数据

在 Linux 上运行 `make rkcammon`，然后在板端执行 `./rkcammon --unit entrance30.service`。面板每秒显示采集、编码、检测接受率、RGA 负载估算、RKNN 等待和 CPU 后处理时间。RTSP 按连接显示发送环落后、跳帧和 TCP Send-Q。客户端布局已在 #68 的指定录像 ELF 上核验。[运行说明与权限](tools/README.md#rkcammon-板端实时监控)

在 #68 空场正式服务上，保持面板开启，交错采集 8 个 30 秒窗口。板外一路 RTSP/TCP 拉流时，源帧到主路接受检测结果的 P95 从 60.714 变为 60.853 ms，P99 从 62.881 变为 63.758 ms。[测量口径与逐帧数据](evidence/2026-12-09-rkcammon-rtsp-load/README.md) · [面板自身开销](evidence/2026-12-09-rkcammon-on-off/README.md)

## 双摄候选方案

需要第二个视角时，IMX415 正面与 OV8858 侧面的双摄启动器、专属回归及侧摄取帧实验由独立候选分支维护。#68 侧摄短测收到 7/180 帧，出现 CSI CRC 后停止；双摄并采稳定性仍待验证。主线保留 OV8858 单传感器驱动、接入工具和历史记录。[双摄候选分支](https://github.com/Ericsunny/rk3568-camera-driver/tree/codex/candidate-ov8858-dual-camera) · [短测结果](https://github.com/Ericsunny/rk3568-camera-driver/blob/6cd0ea0b85464c585b9477d73b6dab88a524b227/evidence/2026-11-30-dual-capture/summary.json)

## 核心实现与证据

| 工程问题 | 实现与验证 |
|---|---|
| 推理不应拖住高清留证 | 主路 V4L2 与 MPP 共享 NV12 输入，MPP 归还对应缓冲后再 QBUF。副路 RGA 转色、填边到 640×640 RGB，再由独立进程执行 YOLOv8n。 |
| 算完了，主路何时能用结果 | 同负载下，连续扫描使两进程合计 CPU 从 22.65 降至 15.09 ms/主路源帧。随后联合监听使源帧至主路接受结果的 P95 从 104.81 降至 76.32 ms。人员对照未证实开录同步提前。 |
| 副路重开，旧阳性可能误触发 | 检查进程代次、源帧与时间戳。已有板端注错轮主路完成 363/363 帧，57 条构造的旧阳性均被拒绝，新鲜结果仍能触发。 |
| 录像与观看竞争同一编码输出 | 事件文件从 IDR 起写，监督器调度封装和校验。RTSP 客户端独立维护发送进度；磁盘错误和慢连接分别处理。 |
| 录像盘接近写满时怎样保留新证据 | 可选 C++ 回收进程按容量和文件系统余量处理已交付的旧片段，支持保留标记与重启续清。[启动方法与板端验证](docs/improvement/recording-retention.md) |

[架构、所有权与恢复](docs/overview/architecture.md) · [发布验证与测量口径](evidence/2026-11-20-entrance-release/README.md) · [文档索引](docs/README.md)

同板短测和故障注入均有记录。新 BSP、不同局域网客户端、长时间无人值守和磁盘保留策略需按部署条件验证。仓库中的其他传感器驱动、早期双缓冲程序与原生模型输入实验各有独立的[源码范围](docs/acceptance/source-status.md)。
