# #68 事件录像与交付回放、现役 RTSP 延迟

2026-12-15 · [摘要](summary.json) · [本次验证入口](replay_event.c) · [N5 检测记录](trial-detections.csv) · [历史输入校验](inputs.sha256) · [发布版本与回退](../2026-12-15-ssrc-release/README.md)

历史视频和归档留在私有目录。本目录仅保留 N5 所需的检测行，按源归档的列顺序导出。inputs.sha256 是历史输入的身份记录。proof.sha256 用于核验当前目录的公开文件。

助手执行，使用 EdgeScope P38 冻结发布版本。相机主仓库 929700c，entrance-v2 工作区 e35e41c，EdgeScope 42f5aac，均有既有改动。运行版本按已发布文件的哈希核定。#68 现役 `s26-ssrc-r1` 没有重启、改配置或接收人工触发。现场无人，正式服务没有新事件。以下两项分轮测量。

## 如何验证事件

目标是从检测记录重演开录、预录和后录，确认异步写入成功封口，监督进程能自动发现、交付并清空队列。现役 latest15 模式忽略 SIGUSR1。选择隔离回放以避免占用采集节点、切换正式服务或写入正式录像库。

1. 用历史真人经过 N5 的 OSD 索引定位 seg-00063.mkv 的第 15–149 帧和 seg-00064.mkv 的第 0–90 帧，帧下标从 0 开始。先按 viewer-segments.sha256 核验。PyAV 用 h264_mp4toannexb 还原字节流，起始码统一为四字节。校验每个访问单元的长度及 H.264 全片哈希。226 帧、3940924 字节，与历史事件 7 原件一致。另从 64、65 段取紧随其后的 200 帧。
2. 从 trial-detections.csv 读出 N5 的 91 个接受记录。每个样本的时间戳减去同帧媒体时间均为 3342896126000 ns，驱动序号减应用帧号均为 2。对未采样帧沿用该差值。用每帧源时刻加 21 ms 构造决策时钟，接受时刻近似命中刷新。保留历史命中、代次和时间。第 10155、10157、10159 帧连续阳性，确认消费时检查 200 ms 有效期。
3. VM 以正式归档 c8.tar（SHA-256 为 `6a708a91f6dacd61e133ca1ac39a2cf02d4514a2968c8bdb07e6784934cd1cb6`）内的 src 目录编译测试入口。SSRC 补丁不涉及这些模块。使用 SDK 的 AArch64 GCC 9.3.0。测试入口单独构建，不加入正式程序。

```console
aarch64-rockchip-linux-gnu-gcc -O1 -Wall -Wextra -Werror -pthread replay_event.c src/event/policy.c src/event/preroll.c src/storage/segment_writer.c src/storage/segment_io.c src/storage/journal.c src/storage/volume.c src/health/channel.c -o replay_event
```

4. 使用独立的私有 tmpfs 目录和 `CAMERA_STORAGE=once`。正式 camera_service、camera_delivery、三个配套程序和四份配置均按正式清单校验。仅在隔离包内让 replay_event 充当生产者，直接调用 event_streak、consume_confirmation、event_step、preroll_start 和 sw_*，通过 channel_publish 给独立监督进程发布回放进度。以原媒体间隔送入帧。后续 200 帧只进入环，检测未继续，不构造 NPU 时间。下列为第 04 轮参数格式，使用独立空 RUN 和绝对路径。128 MiB 是该 tmpfs 测试的最低余量，正式配置保持 1000 MiB。

```console
CAMERA_STORAGE=once nice -n 15 PKG/camera_service RUN -- PKG/evrec INPUT.h264 INPUT.packets.csv trial-detections.csv RUN --disk-min-mb 128 after.h264 after.csv
edgescope --pid SUPERVISOR_PID --camera --interval-ms 250 --count 72
```

## 逐轮现象与核对

| 轮次 | 检查与修正 |
| --- | --- |
| 传输预检 | Windows 校验清单的 CR 被当作文件名一部分。先清除清单行尾 CR，再验证程序、输入和交付 ELF。未校验前未执行。 |
| 01 | 验证入口错误要求 91 条结果都在封口前应用，提前退出。临时文件未转为正式片段，保留失败副本。 |
| 02 | 等待写入确认，按实际可用时刻分开核对。90 条参与，最后一条阴性晚 472239 ns，未倒填。直接调用正式交付程序，完整回执通过。 |
| 03 | 自动扫描交付成功。片段后生产者退出，常规 EdgeScope 视图在 closing 阶段不可用。未把缺样写成队列为 0。 |
| 04 | 后续多送入 200 帧，进程在交付期间继续运行。P38 捕获 opened、sealed、pending、queued 和 delivered 的变化。队列峰值 1，交付 1，重试及错误 0，最终无待交付，冷却后回到空闲。 |

最终事件 10065–10290，共 226 帧，首帧 IDR，10160 帧开录，预录 3.167 秒，模拟后录约 2.001 秒，target_left 正常结束。封口用时 60.209 ms，写队列峰值 96 包，未拒绝。三轮成功产物均按各自回执核对元数据、包索引、H.264 和 MP4。封装使用平均帧率，逐帧时间另见包索引。第 04 轮再独立解码两个文件，对 1920×1080 YUV420P 的各平面逐行去填充后计算 SHA-256，226 帧完全相同，损坏 0。原码流、包索引、MP4 与历史原件哈希一致。三次成功都来自同一素材。

## 预览与边界

现役服务实测单客户端 69 秒 2070 帧。以驱动单调时戳为起点，Windows DwmFlush 返回为终点。四组单调时钟校准，逐帧中位数 35.436 ms，P95 为 51.607 ms，P99 为 52.363 ms。无 RTP 序号缺口和解码损坏。每 10 ms 取一次在屏画面年龄，P95 为 66.117 ms。没有测量物理屏幕响应、当天的真人触发、在线检测到录像的完整链路、eMMC 持久化或录像并发预览延迟。

EdgeScope 仓库的 `docs/improvement/p38-event-preview.md` 保存详细方法。对应 `evidence/2026-12-15-p38-event-preview/` 有两个进程的分离观测、原始预览 CSV、校时样本、回执和服务日志。本机私有 `local/evidence/2026-12-15-p38-event-preview/` 另存原始文件、命令、源码、编译和传输哈希。核验回传后已清理板端临时目录。正式服务保持原实例，3A 未变，启动 ready，armed=default。下一次有人经过时，按同一口径核对正式目录新事件和同时段的预览。
