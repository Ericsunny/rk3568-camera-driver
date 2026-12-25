# RK3568 Edge Camera System 架构决策记录

以下五项对应单 IMX415 的 S21 录像路径。设计目标是减少录像中断、误触发和交付遗漏。成功开录仍取决于有效结果、连续前情、存储和队列余量。[实现与验收范围](improvement/entrance-delivery.md)

## ADR-1 · 先归还输入，再发布编码包

**已采纳。** V4L2 将 NV12 输入缓冲经 DMA-BUF 借给 MPP。若在编码包到达时就向下游发布，之后的输入归还或回队失败会让下游看到一个没有完整走完采集流程的批次。

主路暂存编码包，核对返回的 task、frame、PTS 和 buffer，确认 QBUF 成功后才向预录环和预览分发。输入所有权不明时不能直接回队。即使复制编码包也仍须验证输入归还。代价是延后发布，失败时可能中断当前录像路径。释放采集池前必须先关闭编码器。

[帧状态](../src/capture/frame.c) · [MPP 输入归还](../src/encode/mpp_session.c) · [批次分发](../src/recorder/dispatch.c) · [清理顺序](../src/recorder/main.cpp)

## ADR-2 · 检测进程只传结果

**已采纳。** 同步执行推理会让主路采集等待检测完成。同进程线程可减少通信开销，但无法隔离进程崩溃。

检测进程独占副路，完成 RGA 处理后先归还采集缓冲，再做 RKNN 推理。通过本机 SOCK_SEQPACKET 传递带来源的结果，无需跨进程传输图像。主路可以在检测不可用时继续处理图像，但无法依靠缺失的结果触发新事件。两个进程仍共享 ISP、内存带宽和系统资源，需要监督实际进度。

[检测工作进程](../src/detect/worker.c) · [进程通信](../src/detect/selfpath.c) · [监督器](../src/service/supervisor.cpp)

## ADR-3 · 接受前检查来源和新鲜度

**已采纳。** 高置信度无法排除旧阳性。主路保留 16 个采集样本，在当前采集轮次内校验检测代次、驱动序号和时间戳。超过 200 ms 的结果会被拒绝。结果早于匹配的主路样本到达时，允许有限延后再判定。

当前人员策略使用 0.45 阈值和连续三次命中。仅可核对的主动跳帧能维持连击。积压可能造成漏触发，匹配测试不能给出识别准确率。

[匹配窗口](../src/detect/result_match.h) · [判定逻辑](../src/detect/result_match.c) · [事件策略](../src/event/policy.c) · [历史约 15 FPS 注错记录](../evidence/2026-11-19-final-selfpath-fault/run-01/summary.json)

## ADR-4 · 分开写段与 MP4 交付

**已采纳。** 在采集线程同步封装会把封装等待带回采集路径。只用内存排队又难以在进程退出后区分待交付文件与已完成文件。

开录前倒查连续媒体时间，要求至少 3 秒前有可解码起点。前情不足或卷不可写时可拒绝开录。写段使用两个槽位，独立交付通过有界队列、意图日志和租约衔接。恢复时核对文件、摘要和回执，保留冲突现场。出现 MP4 文件本身不足以证明交付完成。

代价是额外的状态管理和磁盘占用。恢复依赖可核验的文件和记录，进程中断测试无法证明突然断电后的持久性。

[前情](../src/event/preroll.c) · [写段](../src/storage/segment_writer.c) · [意图日志](../src/storage/journal.c) · [恢复](../src/service/reconcile.cpp) · [回收](improvement/recording-retention.md)

## ADR-5 · 同一传感器的两路 ISP 输出各自取帧

**已采纳。** 从主路高清帧缩放检测输入，需要协调编码与缩放对同一缓冲的访问。采用 IMX415 经 ISP 同时输出 1080p 主路和 640×360 副路，分别管理缓冲与采样节奏。

两路仍需按来源匹配，且依赖具体 BSP 的节点、格式与时间戳行为。OV8858 属于历史实验，双路输出无法证明两颗独立相机的同步。

[架构](overview/architecture.md) · [采样](../src/detect/sampling.h) · [源码范围](acceptance/source-status.md) · [同板验收](../evidence/2026-12-12-entrance-delivery/README.md)

## 待验证

自适应采样、逐帧归因和 RTSP 访问控制需要单独的方案与验证。当前预览仅建议在受控局域网使用。
