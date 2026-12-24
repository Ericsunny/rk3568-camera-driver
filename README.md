# RK3568 室内入口事件录像系统

驱动接入 + 双路事件录像：单颗 IMX415 经 ISP 输出两路图像，主路 1080p30 持续硬编码留证，副路独立进程做人员检测。连续命中时，系统从至少 3 秒前的 IDR 起保存可解码的事件片段，并通过 RTSP/TCP 提供局域网实时预览。

核心设计目标只有一句话：**检测再慢、客户端再卡、进程再崩，都不能丢掉已经发生的事件。**

<!-- TODO: 首屏放一张演示 GIF 或截图（入口场景 + 事件触发 + 网页监控），替换本注释 -->

## 为什么这件事难

把“采集 + 推流”跑通不难，难的是三个互相牵制的问题：

1. **推理不能拖住留证。** NPU 检测与高清编码共享同一颗传感器的输出。缓冲所有权处理不好，轻则丢帧，重则编码链路被检测的节奏绑架。
2. **检测结果会过期。** 副路重启、进程代次变化时，一条旧的阳性结果如果被主路接受，就会误触发录像——事件系统最怕的不是漏报一次，而是长期误报到没人再信它。
3. **录像、预览、交付互相竞争。** 同一份编码输出要同时喂预录环、RTSP 客户端和 MP4 封装。慢客户端、磁盘错误、封装耗时，任何一个都不该拖垮另外两个。

## 系统架构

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

- 主路以 30 FPS 送入 MPP 硬编码，编码包进入预录环并供 RTSP 预览；副路以较低采样率送入独立检测进程，RGA 转色填边后由 RKNN 运行 YOLOv8n。
- 检测进程**只传结果、不传帧**，每条结果携带来源与时间信息，由主路事件状态机决定是否接受。
- 连续命中达到阈值后，事件文件从预录环中至少 3 秒前的 IDR 起写，保证片段可独立解码且包含事发前情。
- 写盘与 MP4 封装交付分离，监督器检查的是本次实例的**实际进度**，而不是进程是否存活。

## 三个关键设计决策

### 1. Publish-after-return：编码包归还后才发布

主路 V4L2 与 MPP 共享 NV12 输入。编码包要等 MPP 归还对应的 task / frame / PTS / buffer、且缓冲成功 QBUF 回采集队列之后，才向预录环和 RTSP 发布；帧的所有权由状态机约束，交出后失败绝不 QBUF。

放弃的是“编码一完成就立刻分发”的最低延迟，换来的是缓冲生命周期可证明、不会把已回收的缓冲发给下游。实现见 [`src/capture/frame.h`](src/capture/frame.h) 与 [`src/recorder/dispatch.c`](src/recorder/dispatch.c)。

### 2. 结果新鲜度校验：旧阳性进不了事件状态机

检测结果按进程代次（generation / epoch）、源帧序号与时间戳匹配，超过 200ms 的结果直接拒绝。副路重启后残留的旧阳性因此无法误触发。

板端注错实验中，主路完成 363/363 帧，57 条构造的旧阳性全部被拒绝，新鲜结果仍能正常触发。实现见 [`src/detect/result_match.h`](src/detect/result_match.h)。

### 3. 交付可靠性闭环：journal + lease + 回执

事件文件写盘与 MP4 封装是两个独立阶段，中间用持久化意图 journal、lease 与回执核验衔接；进程中断后由 reconcile 恢复未完成的交付，而不是靠人工清理半成品。

放弃的是“直接写 MP4”的简单路径，换来的是崩溃后可恢复、交付状态可审计。实现见 [`src/service/reconcile.cpp`](src/service/reconcile.cpp)，背景见[入口交付设计](docs/improvement/entrance-delivery.md)。

## 量化结果

以下均为同板实测，测量口径见[测量契约](docs/improvement/measurement-contract.md)；逐帧数据与原始日志在 `evidence/` 对应目录。

| 指标 | 结果 | 条件 |
|---|---|---|
| 主路规格 | 1080p30 持续编码 + RTSP/TCP 预览 | RK3568 + IMX415 |
| 源帧至接受检测结果 P95 | 60.714 ms → 60.853 ms | 空场正式服务，8×30s 交错窗口；后者为板外一路 RTSP 拉流时 |
| 两进程合计 CPU | 22.65 → 15.09 ms/主路源帧 | 连续扫描改联合监听后，同负载对照 |
| 源帧至接受结果 P95（优化前后） | 104.81 → 76.32 ms | 同上 |
| 旧阳性注错拒绝 | 57/57，主路 363/363 帧完成 | 板端注错轮 |

两点诚实标注：人员对照实验**未证实**上述优化使开录同步提前；检测的 precision / recall 与误报率尚在建立标注回放集评估中，目前只有工程指标、没有算法指标。

终端监测工具 `rkcammon` 可实时查看采集、编码、检测接受率、RGA 负载估算、RKNN 等待与 CPU 后处理时间，RTSP 按连接显示发送环落后、跳帧与 TCP Send-Q；其自身开销与拉流影响均有对照记录。见 [rkcammon 运行说明](tools/README.md#rkcammon-板端实时监控)、[拉流负载数据](evidence/2026-12-09-rkcammon-rtsp-load/README.md) 与[面板开销数据](evidence/2026-12-09-rkcammon-on-off/README.md)。

## 失败模式与降级

| 故障 | 系统行为 | 验证 |
|---|---|---|
| 检测进程崩溃 / 重启 | 主路继续录像与预览，旧结果被新鲜度校验拒绝 | 注错实验（57/57） |
| RTSP 慢客户端 | 每连接独立发送进度，跳帧追赶，不阻塞采集与录像 | rkcammon 面板；CI 双客户端解码 |
| 磁盘接近写满 | 回收进程按容量与文件系统余量清理已交付旧片段，保留标记优先，支持重启续清 | [录像回收](docs/improvement/recording-retention.md) |
| MP4 交付中断 | journal + lease 恢复，监督器按实际进度处理 | CI 交付队列与 journal 中断测试 |
| 断电、冷启动救援、长时间无人值守 | **尚未验证**，不在当前结论范围内 | — |

## 快速开始

已验证环境：RK3568、IMX415、Rockchip Linux 4.19，板上需有匹配的 rkaiq、MPP、RGA、RKNN 与检测模型。先核对[依赖、模型指纹与停止方法](docs/overview/final-system.md)。

```sh
make -j2 entrance
./camera_demo imx415-isp entrance /var/tmp/entrance-run-001
```

运行目录使用一个尚不存在的绝对路径。默认 RTSP 端口 8554，局域网客户端通过 `rtsp://板卡地址:8554/live` 观看；事件交付状态见运行目录下的 `*.delivery.json`。没有人员配合、只想验证文件链路时，使用[手动触发模式](docs/overview/final-system.md)。

当前正式运行组合（录像服务 + 网页监控）与部署配置见[实现、编译与运行边界](docs/improvement/entrance-delivery.md)、[同板性能与正式验收](evidence/2026-12-12-entrance-delivery/README.md)、[本机看板](web/monitor/README.md) 与[部署配置](deploy/entrance30/91-s21.conf)。

## 仓库结构与成熟度

| 目录 | 内容 | 状态 |
|---|---|---|
| `src/` | capture / encode / detect / event / recorder / storage / service / health / preview / config / resource | 主线 |
| `tools/` | 启动器、监督、交付、回收、`rkcammon` 终端监控 | 主线（历史探针脚本待隔离） |
| `driver/` | OV8858 单传感器驱动与 BSP 补丁 | 独立维护 |
| `mini3a/` | 软件 AE/AWB 实验 | 实验，非主线 |
| `zerocopy/` | dmabuf → RGA → NPU 零拷贝实验 | 实验，非主线 |
| `tests/` | 23 个 unit、4 个 integration、1 个 board 测试 | CI 覆盖主机合约、RTSP 双客户端、journal 中断、监督与交付队列 |
| `evidence/` | 带日期的实验与验收记录，含原始数据 | 证据 |

各模块“证明了什么、没证明什么”逐项标注在[源码范围](docs/acceptance/source-status.md)。

## 已知限制

- 强绑定 Rockchip BSP 与 rkaiq / MPP / RGA / RKNN，不是通用 V4L2 相机框架；新 BSP、不同局域网客户端与磁盘保留策略需按部署条件重新验证。
- 不是全链路零拷贝；不证明断电持久性。
- 双摄方案（IMX415 正面 + OV8858 侧面）在[独立候选分支](https://github.com/Ericsunny/rk3568-camera-driver/tree/codex/candidate-ov8858-dual-camera)维护，侧摄短测出现 CSI CRC 后停止，稳定性仍待验证（[短测结果](https://github.com/Ericsunny/rk3568-camera-driver/blob/6cd0ea0b85464c585b9477d73b6dab88a524b227/evidence/2026-11-30-dual-capture/summary.json)）。
- RTSP 面向局域网预览；认证、加密与威胁模型尚未成文，网页监控走 SSH + 回环访问。

## 文档索引

- [架构、所有权与恢复](docs/overview/architecture.md)
- [入口交付设计](docs/improvement/entrance-delivery.md)
- [测量契约](docs/improvement/measurement-contract.md)
- [录像回收](docs/improvement/recording-retention.md)
- [发布验证与测量口径](evidence/2026-11-20-entrance-release/README.md)
- [源码范围与成熟度](docs/acceptance/source-status.md)
- [全部文档](docs/README.md)
