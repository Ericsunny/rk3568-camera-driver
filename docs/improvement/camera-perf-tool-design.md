# rkcammon 的观测路径与验证

rkcammon 在板端随现役服务运行。现场可用同一屏回答三个问题：驱动是否继续出帧，主路接受的检测结果是否跟得上，以及某个观看端是否落后。编译和面板字段见[使用说明](../../tools/README.md#rkcammon-板端实时监控)。

| 工程问题 | 采集与解释 |
|---|---|
| 业务在什么位置变慢？ | 根据 systemd cgroup 与 argv 找出录像和检测进程，核对 PID 和启动时刻。分别读 ISP 帧号、驱动丢帧计数、H.264 入环计数和主路接受数。正式现场可将各条速率放在同一窗口观察。[基础面板验证](../../evidence/2026-12-09-rkcammon/README.md) |
| 一帧检测的时间花在哪里？ | 把对应 worker 的函数调用与返回配对，区分预处理、RKNN 调用和后处理。将调度切换、唤醒与驱动提交配对，估算 worker 等 NPU 的时间、CPU 做后处理的在核时间。RGA 原生负载缺失时，#68 可按驱动提交与中断配对估算忙占比。[RGA 与总耗时](../../evidence/2026-12-09-rkcammon-timing/README.md) · [RKNN 与 CPU 分解](../../evidence/2026-12-09-rkcammon-split/README.md) |
| 一路观看卡在发送环还是 TCP？ | 按录像 ELF build ID 校验客户端结构布局。用发送游标和环尾量帧数及 RTP 时间差，从同一槽位读取主动跳帧和被动丢弃计数。再用 fd 对应的 socket inode 读取 TCP 发送队列，前后核对连接身份。发送环与内核队列分别抽样，播放器显示时间还需在接收端测量。[两端测量与适用范围](../../evidence/2026-12-09-rkcammon-rtsp-load/method.md) |

旧样本可借助逐帧 CSV 离线复算。例如一轮 1638 帧采集在排除预热后保留 1608 帧，从 DQ 到编码输出处理完成的 P95 为 21.44 ms。这个终点与检测结果被主路接受的时刻不同。[输入 CSV](../../evidence/2026-11-17-single-camera-release/person/frame-metrics.csv) · [离线计算结果](../../evidence/2026-12-09-camera-perf-design/person-reanalysis.json)

正式服务的两组对照始终复用同一板端单调时钟，按代次、驱动序号和源时间戳关联结果，分别验证[持续打开面板的开销](../../evidence/2026-12-09-rkcammon-on-off/README.md)和[增加一路 RTSP/TCP 观看的影响](../../evidence/2026-12-09-rkcammon-rtsp-load/README.md)。每组先合并逐帧样本再取分位数，同时保留每个相邻配对的变化。
