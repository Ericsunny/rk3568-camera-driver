# RTSP 观测与正式服务对照口径

运行环境为 RK3568 Linux 4.19.232 #68，仓库工作树基于 `fd95bdc`。复用已运行的 entrance30 和 3A。主路 1920×1080、30 fps、H.264 目标 4000 kbps、GOP 15，副路 640×360、latest15。录像和检测 PID 分别为 1751、1796。板端业务程序与上一轮采用相同映像和结果包布局。[本轮现场指纹](before.txt) · [上轮核对的取值指令](../2026-12-09-rkcammon-on-off/boundaries.txt)

## 正式发送器怎样观测

1. 根据 recorder 的 cgroup、PID 和启动时刻定位进程。核对其 ELF 中的 GNU build ID，在 `/proc/PID/maps` 中按设备号、inode 和零偏移可执行映射解析基址。当前只为本次正式 ELF 配置了客户端表与发送环布局。以同版发布源码和 AArch64 编译期断言验证字段偏移。[字段与发布包哈希](layout.txt)
2. 以只读方式采样固定大小的客户端表和环元数据，读取 socket 的 inode，查询该录像进程网络命名空间的 TCP、TCP6 表。第二次核对槽位的存活状态、fd、SSRC 与 socket inode。连接更换时本屏值显示不可用。空槽不占行。未拉流时提前返回，不扫描 TCP 表。发送队列大小由内核以字节报告。[Linux TCP 表字段](https://docs.kernel.org/networking/proc_net_tcp.html)
3. 用 `next_tag − cursor` 报告待完成发送的编码帧数，环内用最新和游标处两项的 90 kHz RTP 时间戳做无符号差，除以 90 得毫秒。核对前后环边界与两个位置的 tag。游标追平为 0 帧；只剩队尾一帧时为 1 帧、0 ms。游标落到环外时尚缺的旧时间戳已经失效。skip、evict 使用发送器的连接累计计数；寻找关键帧时只在找到目标且跨过环条目的分支累加 skip。面板每秒抽样，短暂尖峰可能落在两屏之间。

## 一路观看的稳态对照

- 在板外编译 VM 用 FFmpeg 接入 `/live`，选择 RTP over RTSP/TCP，将收到的 H.264 按原编码转交 null 输出。FFmpeg progress 的帧计数、服务端 PLAY 和累计 RTP 包数分别验证流量。开始测试前无其他观众。关闭时仅退出测试客户端。
- 实验顺序为 0、1、1、0、1、0、0、1 路；相邻两窗为一对。相同状态连续出现时保持连接状态。完整面板从第一窗之前到最后一窗之后连续运行，默认每秒刷新。每窗等连接状态稳定并预热 4 秒，再取约 30 秒核心区间，跟踪两侧留 0.25、0.30 秒匹配边界帧。定期读取 ISP 帧号/丢帧、温度、CPU 和 NPU 频率，并用每秒服务日志独立核对实际 PLAY 数。
- 独立 tracefs 实例只启用当前 worker 发完结果包与主路接受结果两处 uprobe，限定 TID 和映像哈希。在同一板端单调时钟域按代次、源帧序号、驱动时间戳匹配，再校验 hit、ready_ns、发送返回长度和时间顺序。每窗以 ready_ns 落入核心区间选帧，并核对采集缓冲写入/保留条数、应用接受数、检测步长以及人员命中。
- 主指标为每帧 `(accepted_ns − driver_ns) / 1e6`，另算 `(ready_ns − driver_ns) / 1e6`。同一条件的四个窗口合并帧样本后按秩 ceil(p × N) 取 P95/P99，同时报告四个配对差值。以上时间终点均在板端。网络接收、解码、屏幕显示延迟需要独立的客户端时刻与时钟关联。

交叉构建入口为仓库根目录 `make rkcammon`，本轮采用 SDK GCC 9.3 和 `-O2 -std=c++17 -Wall -Wextra -Werror`。VM 原生编译运行 `tools/tests/rkcammon_test.cpp` 回归。新增用例覆盖多 inode 分别归属不同队列、重连、环越界、环槽复用与 RTP 时间戳回绕。[构建与回归](build.txt) · [零连接实板首屏](no-client-smoke.txt)
