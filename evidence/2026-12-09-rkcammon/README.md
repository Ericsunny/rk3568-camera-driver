# rkcammon 板端实时监控短测

2026-12-09，Windows 工作树基于 `fd95bdc`，包含既有未提交修改。监控在独立临时目录构建与部署后进行短测。目标为让维护者在正式录像运行时同时看到业务速率、进程资源和片上硬件状态。采用只读系统接口和已有日志；另起 evrec 或为了采样打开视频设备会改变业务负载。源码为 [rkcammon.cpp](../../tools/rkcammon.cpp) 和 [rkcammon_journal.h](../../tools/rkcammon_journal.h)。

## 复现与实际结果

| 步骤 | 操作和判据 | 结果 |
|---|---|---|
| 环境 | 用 `systemctl show entrance30 -p MainPID -p NRestarts -p ActiveState` 读服务状态。查单元 cgroup 的实际成员和本次 boot 的槽位健康记录。 | Linux 4.19.232 #68，supervisor 967、录像 1751、检测 1796。测试前 ready、armed=default。[前置快照](before.txt) |
| 构建 | 用 Makefile 的 rkcammon 目标在 x86_64 VM 上原生及 SDK 交叉构建。编译选项为 `-O2 -std=c++17 -Wall -Wextra -Werror`。 | 原生 GCC 9.4。交叉首次因宿主找不到 libisl.so.15 失败；给构建进程的 LD_LIBRARY_PATH 加上工具链自己的 lib 后，Buildroot 9.3 成功产出 AArch64 ELF。Windows、VM 和板端核对同一 SHA-256。[构建与源码哈希](build.txt) · [传输校验](deploy-check.txt) |
| VM 缺失接口与解析 | 运行 `./rkcammon-host --count 2` 检查非板端环境。用 `g++ -std=c++17 -Wall -Wextra -Werror tools/tests/rkcammon_test.cpp -o test-monitor` 构建回归程序，再运行 `./test-monitor`。 | 硬件与服务缺失显示 n/a。回归覆盖 PID 过滤、缺少一个检测日志窗口、环计数回退、同 PID 换代、CSV 半行与时效。检测结果年龄属于合成数据验证。[VM 输出](vm-run.txt) · [回归结果](vm-regression.txt) |
| 正式业务旁路读数 | 用 `time -p ./rkcammon --count 16` 取 16 屏。每屏记录采样时刻。判据为识别正确 PID、帧号推进、把检测结果和 ISP 副路速率分别显示。 | 共 15.06 s，主路驱动序号从 12387 到 12838，frameloss 首尾为 0。可用日志显示编码入环 30.0 fps，检测接受 15.0/s。NPU 55–56%，600 MHz。正式业务未开启帧跟踪，检测年龄显示 n/a。此前尝试独立 /usr/bin/time 时该命令缺失，监控未启动，随后改用 shell 内建 time。[失败轮](board-run.txt) · [完整采样](board-run-02.txt) · [结构化摘要](summary.json) |
| 终端退出与服务复核 | 分配 SSH TTY，在 xterm 环境运行 `timeout --preserve-status -s INT 3 ./rkcammon`，以 SIGINT 模拟 Ctrl+C，检查返回码、原地刷新和进程清理。 | 3 次重绘，返回 0。事后无 rkcammon 或 journalctl 进程，原服务和主副 PID 一致，NRestarts 为 0，3A active，同 boot ready、armed=default。[终端检查](tty-check.txt) · [TTY 原始输出](tty.raw) · [收尾快照](after.txt) |

## 使用边界

- `user 0.03 s`、`sys 0.07 s` 是本轮 shell 对命令及其已回收子进程的计时。缺少开关监测的同负载对照，不能由此给出业务开销上限。
- #68 的 RGA2 v2.1.0 只导出了 debug 和 driver_version。监控按无可读负载处理。两路 ISP 的帧号是驱动报告，逐帧 DQBUF 缺口、解码和屏显需要各自的观测点。观察 NPU 忙碌比例也不能推出单次推理时长。
- 板上可执行文件在本次 boot 的 `/tmp/rkcammon.7l4QQyCa/rkcammon`，Windows 保留在 `output/rkcammon/rkcammon-aarch64`。板端路径重启后会清空。实际入口和参数见[使用说明](../../tools/README.md#rkcammon-板端实时监控)。
