# 正式检测的 RKNN 等待与 CPU 后处理

2026-12-09，Windows 工作树基于 `fd95bdc`，在编译 VM 构建监控，在正式 RK3568 Linux 4.19.232 #68、entrance30.service 运行中验证。录像 PID 1751，selfpath 检测 TID 1796，NPU 600 MHz。服务 ELF 与实际加载库的 SHA-256 在前后快照中一致。[前置核对](before.txt) · [收尾](after.txt)

## 为什么要量三个边界

原面板只能看到 `npu_infer` 入口到返回约 47 ms。现役库在 `rknn_run` 和 `rknn_outputs_get` 中都执行了 RKNPU 提交。若仅量 get 或仅量 run，就会漏掉另一处等待。监控从目标 worker 的 maps 识别可执行映射，校验库文件设备号和 inode，再从 ELF 符号表取文件偏移，在私有 tracefs 实例跟踪该线程。成功取回输出后，应用检查张量并执行 YOLO 解码、NMS，进入 `rknn_outputs_release` 时结束这一段。释放返回后的最终命中判断计入 other。[应用数据路径](../../tools/evrec.c) · [运行库符号与事件安装](../../tools/rkcammon_timing.h) · [帧内配对逻辑](../../tools/rkcammon_phases.h) · [Linux uprobe 事件语法](https://docs.kernel.org/trace/uprobetracer.html)

采用同一单调时钟。run、get、post wall、other 是互斥的四段墙钟时间。另在 run 和 get 内关联本线程的 `rknpu_submit_ioctl` 入口、ioctl 退出、阻塞切出和唤醒，累计“已阻塞 → 被唤醒”的时长。驱动调度、硬件工作与完成通知都可能影响这段时间。CPU post 从 post wall 扣除本线程被切出到切回的区间，保留了极短中断和探针处理时间。返回失败、事件丢失或配对不完整时，对应分项排除此样本或整窗显示 n/a。每行给自己的有效调用数。

## 实际读数

按板上每窗面板均值及调用数加权。默认刷新 15 个有效窗口，四段、等待及 CPU 在核均覆盖 229 次。各窗四段之和与同批 infer+post 显示均值最大相差 0.05 ms，符合面板的显示精度。换为 5 秒刷新后，两窗分别配齐 76、77 次。[完整面板与 time 输出](board-comparison.txt) · [按样本数复算](summary.json)

| 每次成功检测 | 平均毫秒 | 归属 |
|---|---:|---|
| infer+post | 47.52 | 整段墙钟 |
| run | 40.40 | RKNN 执行 API 墙钟 |
| get | 4.93 | RKNN 获取输出 API 墙钟 |
| post wall | 1.15 | 输出检查、解码及筛框 |
| other | 1.04 | 输入准备和同步、API 间隔、释放输出及返回前收尾 |
| NPU wait | 37.32 | 包含于上面的 run 和 get，分别约 36.13 和 1.18 ms |
| CPU post | 约 1.15 | post wall 内检测线程在核的估算 |

独立短 trace 留下 661 条事件，无覆盖。第一帧从 1768.599258 s 到 1768.645096 s，共 45.838 ms。run 内首次阻塞从 .601105 到 .637499，之后到 .637538 才得到 CPU。get 内多次驱动阻塞合计 1.150 ms。输出返回 .644137，开始释放 .645065，这一帧后处理 0.928 ms，期间没有切出。原始探针参数中的用户地址已替换为 worker 标签，保留时间戳、线程和返回值。[逐事件记录](phase-trace.txt) · [首帧复算](summary.json)

## 验证、运行与恢复

- VM 的原生 G++ 以 `-O2 -std=c++17 -Wall -Wextra -Werror` 编译并执行 `tools/tests/rkcammon_test.cpp`，覆盖失败调用、丢事件、跨窗、缺唤醒、其他线程提交以及后处理被抢占。SDK 的 AArch64 G++ 9.3 用相同参数运行 `make -B rkcammon`。通用 Makefile 提示独立构建目录缺少 RGA/RKNN 开发头，监控目标构建通过。[回归](vm-regression.txt) · [编译与源码指纹](build-01.txt)
- 临时板端目录先以 `./rkcammon --count 6` 验证两处等待、后处理和原 RGA 字段。随后依次运行 `./rkcammon --basic --count 10`、`./rkcammon --count 16` 及 `./rkcammon --count 3 --interval 5`。短窗期间两路驱动 loss 均为 0，已有业务日志显示入环约 30 fps 和检测接受约 15/s。16 屏监控进程及子进程的 time 结果为 real 16.45、user 0.15、sys 0.55 秒，含探针安装和清理。被测业务承担的探针开销和长期最坏时延需要单独的对照实验。[首轮面板](board-smoke-01.txt) · [连续窗口](board-comparison.txt)
- 仅对已核实 exe 的监控 PID 分别发送 INT 和 KILL。两轮均清除了私有实例与临时事件，根 tracer 为 nop。正式服务仍 active，主进程、录像及检测 PID 均保持原值，NRestarts=0，3A active，本次启动 ready，armed=default。[信号清理](cleanup.txt) · [服务快照](after.txt)
- Windows、编译 VM 和板端校验 ELF 的 SHA-256。原终端入口为 `ssh -t rkboard /tmp/rkcammon.7l4QQyCa/rkcammon`，每秒刷新，Ctrl+C 退出。旧面板保存在板端同目录的 `rkcammon-pre-split`，直接执行即可使用旧版。本机当前可执行文件为 `output/rkcammon/rkcammon-aarch64`，板端临时目录仅在本次启动有效。[文件指纹](release.txt) · [原入口终端输出](released-tty.txt)

终端记录末尾 SSH 断开提示中的局域网地址在公开副本中以 `[board]` 表示。
