# MEDIA-01 · 独立多媒体实验

起点 `d32d6f5b157855b366d4ddea356633e43883a1c0`，分支 `feature/media-01-linux-multimedia`。实验位于 [tools/media-lab](../../tools/media-lab)，以下命令均在该目录执行。只使用独立 Makefile。没有部署入口，也不改变业务的编译、启动和设备选择。以下为开发自测，硬件验收另计。

## vivid 多平面采集

`make vivid` 在 Linux 上静态编译并跑临时文件加 ioctl 替身。复用生产的 device.cpp、frame.c、session.c，选择 MMAP。仅此目标使用拒绝 MPP 导入的桩。替身包含错误驱动、NV12M 回读、首次排队中断、一次 EAGAIN 重试及故障后的整轮重开。每次归还先以旧 epoch 加相同槽和序号尝试，必须被拒并保持 USER_FRAME。

真实队列复测需静态 BusyBox、cpio、kmod、QEMU x86 和可读的匹配内核及未压缩模块。执行 `sh guest.sh "$kernel" "$release"`，例如 release 为 5.4.0-216-generic。脚本仅在客体 PID 1 加载依赖及 vivid，TCG 无硬盘和网卡。客体命令为 `/vivid-lab --vivid /dev/video0 0`。若单独执行，只能使用专属测试实例，控制项会改变该实例状态。无默认设备。先核 sysfs 和字符设备，再在采集层第一个配置调用前核实际 fd 的驱动及能力。只接受回读完全匹配的 MPLANE、NV12、一个内存 plane。

成功要求两个尺寸实际取帧、坏帧被拒、运行期 QBUF 失败仍由用户持有、STREAMON 和致命错误可退出、精确观察到 UINT32_MAX→0、每次出错后能重新开流。日志中 delivered 为通过检查的帧，gaps 单列，功能通过允许 TCG 调度跳号。程序未测试 ISP、DMA 一致性或 MPP 归还。

[两轮客体及替身记录](../../evidence/2026-12-26-media-01/vivid.txt) 中第一轮 1080p 出现 49 个序号缺口，且回绕用例的 96 次上限过短。第二轮上限 300，回绕起点 4294967168，第 129 帧归零，12 轮通过。
