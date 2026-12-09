# 正式服务在线观察 RGA2 忙占比与检测耗时

2026-12-09。在 Windows 工作树 `fd95bdc` 上实现，在 x86_64 编译 VM 构建，再对正式 #68 入口服务进行短窗实测。录像 PID 1751、检测 PID 1796。目标是在既有服务运行过程中取得两项读数，并在退出监控时完整释放观测点。[环境与服务](before.txt) · [采集实现](../../tools/rkcammon_timing.h)

## 测量选择

- #68 启用了 FUNCTION_TRACER、UPROBE_EVENTS。RGA2 v2.1.0 缺少原生负载节点。BSP 的 drivers/video/rockchip/rga2/rga2_drv.c 在 rga2_try_set_reg 中取出任务、冲刷命令缓冲，再写命令启动寄存器。监控匹配从该函数调用的 rga2_dma_flush_range 到 rga2_irq 入口。MMU 配置也调用同一冲刷函数，必须通过调用者区分。忙时间按 tracefs 单调时钟的相邻标记裁剪，分母为同窗口持续时间。结果涵盖驱动提交尾部和中断到达开销，芯片内部忙周期仍无原生读数。另一次原始观测的 5 个完整配对均值为 434.2 µs，约 15 个任务/秒时与监控显示的量级一致。[独立配对记录](rga-pairing.txt) · [复核数值](pair-check.txt)
- 从当前 /proc/PID/exe 的 ELF 符号表及其可执行节计算文件偏移。检测全段从 rga_scale_to 入口到同一 worker 的 npu_infer 返回，包含预处理、归还副路缓冲、RKNN 及后处理。内段从 npu_infer 入口计时。耗时按完成调用归入窗口，传感器等待与主路 IPC 接受在此范围之外。程序另有基于帧跟踪的 Result age 行。正式服务无需开启帧跟踪即可看到 Detect ms。[初始事件及顺序](probe-check.txt) · [Linux uprobe 事件定义](https://docs.kernel.org/trace/uprobetracer.html)
- 每个监控进程申请随机命名的 tracefs 实例，独立设置函数过滤、单调时钟和缓冲容量。uprobe 定义使用独立组，仅在自己的实例启用并过滤目标 TID。监控退出后清理守护进程从管道 EOF 得知可以拆除。符号缺失、权限受限、事件丢失或调用不配对时，对应读数降级。[ftrace 实例机制](https://docs.kernel.org/trace/ftrace.html)

## 实施和验证

| 检查 | 命令或判据 | 实际结果 |
|---|---|---|
| 首轮 | 独立目录运行 rkcammon --count 4，检查检测和 RGA 两行 | 检测计时成功。RGA 未输出，实例中 current_tracer 为 nop，过滤器仅第一项生效。修正为两个独立写入，全部成功后才启动函数追踪。[首次构建](build-01.txt) · [失败轮](board-smoke-01.txt) · [过滤器回读](trace-config-01.txt) |
| 修正与回归 | SDK 的 9.3 AArch64 G++ 以 C++17、-Wall -Wextra -Werror 构建，VM 原生编译运行 tools/tests/rkcammon_test.cpp | 回归覆盖同名函数不同调用者、跨窗口任务、缺失配对、丢事件与检测时间段。Windows、VM 和板端交叉核对 SHA-256。[构建与指纹](build-02.txt) · [VM 回归](vm-regression.txt) · [修正后冒烟](board-smoke-02.txt) |
| 正式服务短测 | 先运行 rkcammon --basic --count 10，再运行 rkcammon --count 16。取后者首屏之后的 15 个标记窗口 | RGA 忙占比估算 0.65–0.71%，共 226 个完成中断配对。检测共 226 次，从每窗显示均值按样本量加权得到 48.1 ms，最大值 57.6 ms。内段各窗均值 46.6–47.8 ms。主路驱动 frameloss 首尾为 0。两组时长不同，本次短测未确定监控对业务的最坏开销。[完整输出](board-comparison.txt) · [汇总](summary.json) |
| 清理和发布 | 核对测试监控 PID 的 exe，再分别向它发送 INT 和 KILL。验证私有实例、临时事件、根 tracer、服务和默认槽位 | 两种退出均无临时实例和事件。根 tracer 为 nop，原服务 active、原主副 PID、零重启。3A active，本次 boot ready、armed=default。核对新旧 ELF 后更新原监控入口，旧版在板端同目录 rkcammon-basic，Windows 在 output/rkcammon/rkcammon-basic-aarch64。[收尾](cleanup.txt) · [原入口及两版哈希](release.txt) · [原入口 TTY 运行](released-tty.txt) |
