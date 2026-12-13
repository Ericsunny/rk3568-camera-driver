# IMX415 入口录像重构版

[版本和验收数据](../../evidence/2026-12-12-entrance-delivery/README.md) · [网页操作](../../web/monitor/README.md) · [S21 单元覆盖](../../deploy/entrance30/91-s21.conf)

## 运行组合

#68 上的 S21 录像服务使用单颗 IMX415、rkisp 双路、1080p30、GOP 15 和 eMMC。S22 仅增加独立网页监控路径。原终端命令保持 S21。旧构建仍可独立编译。重构目标通过 ENTRANCE_NEXT 选择新路径，入口与部分厂商适配保留在 tools/evrec.c。

| 问题 | 约束和处理 | 源码入口 |
| --- | --- | --- |
| 谁能复用图像 | 主路取 NV12 后将 DMA-BUF 借给 MPP，编码包先暂存。核对归还的任务、帧、缓冲和 PTS，确认 QBUF 成功后才写预录环并送预览。错误路径先关闭编码器再释放采集池 | [帧状态](../../src/capture/frame.c) · [输入归还](../../src/encode/mpp_session.c) · [发布](../../src/recorder/dispatch.c) · [析构顺序](../../src/recorder/main.cpp) |
| 如何避免使用旧阳性 | 副进程独占 640×360 副路，按相位选帧，RGA 处理后先回队再推理。主路保留 16 槽，检查检测代次、采集轮次、驱动序号和时间戳。200 ms 之外拒绝。只允许可核对的主动跳帧延续连击 | [选帧](../../src/detect/worker.c) · [节奏](../../src/detect/sampling.h) · [匹配](../../src/detect/result_match.c) · [接收](../../src/detect/selfpath.c) |
| 哪段视频能开录 | 阈值 0.45，连续三次命中。倒查连续媒体时间，找至少 3 秒前的可解码起点。前情不足或卷不可写会显式拒绝。后录 2 秒，单段目标上限 30 秒，到期等 IDR 轮转，超时结束 | [前情](../../src/event/preroll.c) · [策略](../../src/event/policy.c) |
| 断在交付中途怎么办 | 两个写段槽、受限队列和独立交付。三份原始文件进入持久化意图，恢复时检查现存文件、摘要和回执。完成以核对后的 delivery.json 为准。保留冲突现场 | [写线程](../../src/storage/segment_writer.c) · [意图](../../src/storage/journal.c) · [恢复](../../src/service/reconcile.cpp) |
| 怎样确认启动成功 | 校验包和输入源，核对同一实例的主路、有效检测、卷、预录和实际 RTSP 解码。正式服务端口 8554。网页通过 SSH 按需读取快照，仅在电脑回环地址提供服务 | [就绪](../../src/health/readiness.h) · [检查器](../../tools/camera_ready.cpp) · [快照](../../src/health/status.h) · [网关](../../web/monitor/server.mjs) |

## 构建和回归

在 Linux 上从仓库根目录执行。主机需要 C/C++17 编译工具链、FFmpeg 和 ffprobe。SDK 相关目标另需对应头文件，交叉构建需设置板端编译器、SDK 库路径和相匹配的 RGA、MPP、RKNN 依赖。

- `make -j2 test-entrance-next` 并行编译并运行所有权、主副路、事件、写入、健康和启动器合约检查。
- `make test-rtsp-clients test-journal test-supervision test-delivery-queue` 依次检查双客户端解码、文件中断、进度与真实交付消费者。
- `make -j2 test-entrance-sdk` 用 SDK 头文件检查替身媒体资源和检测解码，不使用板端摄像头。
- `make -j2 entrance-next` 生成 build/entrance-next 下的 8 个程序、4 个配置及摘要。该目标只构建，不安装。
- `node --test web/monitor/test.mjs` 在电脑上检查采样、重连与来源限制。实板采样的权限和退出方法见网页说明。

## 发布边界

S21 配置样本依赖 #68 已有的基础单元、3A、指定内核模块、模型和同包私有 recordings 目录。原服务在采流时不得并行启动第二个实例。每次部署独立校验程序清单和目录。S22 分离安装时仅取独立 rkcammon-web，绝不在旧发布目录混换单个受摘要保护的程序。

同板实测支持 30 FPS 输入、latest15 和 eMMC 功能。独立卷断电、冷启动救援、第二块板、带时间标注的真实人员场景以及长期负载尚未覆盖。
