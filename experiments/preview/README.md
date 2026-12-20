# 双档预览实验

这是显式启用的开发工具。正式构建不包含客户端、限速器或替换检测命中的试验钩子。实拍源快照为 `db0bef4`，后续拆出码率策略和对应的主机测试。[数据与结论](../../docs/improvement/preview-player-20261220.md)。

## 调整位置

| 边界 | 文件和职责 |
|---|---|
| 采集与所有权 | [hooks.patch](hooks.patch) 在副路已完成检测缩放后、QBUF 前插入 [preview.cpp](preview.cpp) 的同尺寸 NV12 私有复制。预览槽位忙时放弃该次复制。槽位交给编码线程，直到 MPP 归还才能重用。主路只取原压缩包，RTP 时间戳在归还输入前保存。 |
| 码率和帧预算 | [rate_control.hpp](rate_control.hpp) 只读取低档成员反馈，J 以最慢端选择 440/600/800 kbps，预算为估计速率可发 160 ms 的字节数，上限 12000 B。恢复时允许临时提高 I 帧最低 QP。目标是软约束。 |
| 编码与传输 | [preview.hpp](preview.hpp) 发出低档 IDR 请求并回收子进程，[rc_meta.hpp](rc_meta.hpp) 封装 MPP 配置、读回和输入归还。[feedback.h](feedback.h) 只用于本机同 ABI 的私有 socketpair。 |
| 交接 | [policy.h](policy.h) 定义提前退出、恢复阈值和同源判断。[viewer.c](viewer.c) 负责四个 RTSP/TCP 观看端、RTP 重组与限读。限速函数只决定等待时间，控制器看不到带宽轨迹。 |
| 播放观察 | [replay.c](replay.c) 分拆参考流或按原间隔给 ffplay 供给完整 AU。[render_probe.c](render_probe.c) 在软件渲染器实际提交前读回 ARGB，记录提交完成时刻和纹理序号。像素摘要仅用于画面等值对照。 |

窗口顺序在 preview.cpp。每窗 30 s，前 2 s 准备，360 帧输入。第 10 s 固定注入 0.5 s 命中，原始 RKNN 命中写入 choices.csv。端口 18617 只绑定回环。C1 的每个连接以 IDR 和参数集起步，半帧不转交。升档先建高清再退低清，最多等 6 ms 查看是否已有同源高清包。这个检查可能漏掉稍晚抵达的高清包。

## 构建与回放

在源码根运行主机单测，覆盖慢包边界、同源容差、升档滞回、成员加入退出和应急 QP 复位。播放器探针针对 Linux、动态链接 SDL2 的 ffplay 4.2.7 与 libavutil 56，依赖播放器导出的动态链接符号。

```sh
make -f experiments/preview/Makefile test player
```

板端版仅在新建、无 .git 的一次性源码副本构建。先将 Git 归档展开至空目录。DEP 指向解出的目标 SDK，其中需要 MPP、RGA、RKNN、OpenSSL 和 FFmpeg 头库，lib 下提供对应的链接名。CROSS_COMPILE 指向 AArch64 编译器前缀。PREVIEW_DIR 指向板端已新建的私有空目录。

```sh
touch .preview-sandbox
make -f experiments/preview/Makefile prepare
make -j3 -f experiments/preview/Makefile board DEP="$DEP" PREVIEW_DIR="$PREVIEW_DIR" CROSS_COMPILE="$CROSS_COMPILE"
```

prepare 先试应用、再打实验钩子。board 生成 viewer 和 build/entrance-next 下的 evrec、camera_delivery。viewer 位于 PREVIEW_DIR，另外两个程序只安装到独立服务副本。严禁与现役采集争用同一设备。启动参数和证据见[实验记录](../../evidence/2026-12-20-preview-player/README.md)。子进程只用于模拟网络，实拍程序对实验异常快速失败，没有生产级独立重启或持久化反馈协议。

每个样本使用空目录，上一层存放 replay 和 render_probe.so。INPUT 指向同一窗口的文件前缀，例如 l1Q.c1。split 按每次 PLAY 生成独立 partN.h264，逐段用下方的参考播放器命令替换文件名并各自使用空输出目录。pace 用 CSV 的 forwarded 字段重建交付间隔，标准错误的四列为输入序号、曝光时间、计划写入时间和写入完成时间。

```sh
../replay split "$INPUT.csv" "$INPUT.264"
export SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy SDL_RENDER_DRIVER=software
LD_PRELOAD="$PWD/../render_probe.so" ffplay -hide_banner -loglevel warning -nostats -autoexit -an -x 640 -y 360 -threads 1 -sync video -noframedrop -vf 'setpts=N/(120*TB)' -f h264 -i part0.h264
```

在另一个空目录进行连续播放，沿用上述三个 SDL 环境变量。此处禁用音频、使用外部时钟并启用迟帧丢弃。探测窗口刻意较小，保留码率估计告警。记录 render.csv 中的呈现时间、上传序号、纹理宽高、输出宽高、可见像素数、探针读回至提交耗时和输出像素摘要。缺少纹理序号、参考帧数不符或像素摘要无法匹配时不能认定无异常。

```sh
../replay pace "$INPUT.csv" "$INPUT.264" 2>feed.csv | LD_PRELOAD="$PWD/../render_probe.so" ffplay -hide_banner -loglevel warning -nostats -autoexit -an -x 640 -y 360 -threads 1 -sync ext -framedrop -probesize 32 -analyzeduration 0 -use_wallclock_as_timestamps 1 -f h264 -i pipe:0
```

## 时间戳对照

`make -f experiments/preview/Makefile replay-ts` 额外使用匹配的 FFmpeg 4.2.7 开发包。将上面的供流程序换为 `../replay-ts pace "$INPUT.csv" "$INPUT.264"`，输入格式改为 `-f mpegts`。保留原 H.264 编码，按完整帧交付时间写入 90 kHz PTS/DTS，仍按原间隔向管道写入。clock.csv 记录输入序号、单调微秒、实时时钟微秒和二者之差。用 tee 将相同 TS 同时送给两个独立目录内的播放器，一个保留 `-use_wallclock_as_timestamps 1`，另一个移除该参数并沿用流内 PTS。每次只跑一对，两个进程退出后再复测下一窗。重封装和解复用自身会增加缓存，比较两者时须同时报告等待时间和画面间隔。
