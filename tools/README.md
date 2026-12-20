# tools

## 录像交付校验

`make camera_delivery` 及发布构建的 `make build/entrance-next/camera_delivery` 默认使用 `DRM_PRIME=auto`。在 AArch64 本机编译且 pkg-config 能找到 libavformat、libavcodec、libavutil 开发包时，交付程序通过自身的短生命周期子进程逐帧解码，核对 1920×1080 单路 H.264 源与 MP4 的帧数、解码错误和 DRM 描述符。保留 ffmpeg、ffprobe 及原交付依赖。交叉编译需指定目标 `PKG_CONFIG` 并设置 `DRM_PRIME=1`，纯 ffprobe 构建选 `DRM_PRIME=0`。

找不到 h264_rkmpp 或输入超出上述范围时，只有子进程静默返回 78 才切回原 ffprobe 计帧。硬解初始化失败、解码报错和计数不符按交付失败处理。单独解码计数仍可能放过可解码且帧数不变的替换。

## 录像写入前后的增量校验

`make build/entrance-next/evrec` 需要 OpenSSL 开发头和 libcrypto。录制时默认启用 [4 KiB 分块复制](evrec_integrity.h)，无关闭开关。每块从 MPP 读入临时区后，先更新 SHA-256，再写入预录副本。每包绑定采集代次、帧号、帧内包号、驱动序号、长度和媒体时间。包标签仅供进程内核对，不改变已有文件格式。

写线程在写入前按当前身份复核，每段单独累积按写入顺序排列的码流摘要。[分段写入](../src/storage/segment_io.c)复用 journal 在 fdatasync 后的回读。摘要不一致不生成 PREPARED1，不发布录像。仅覆盖 entrance-next 路径。 该机制检测首次取样到发布前回读之间的载荷和身份错误，无法发现首次取样前的替换，也不提供发布后的认证。

## rkcammon 板端实时监控

**S22 网页入口** · [使用说明](../web/monitor/README.md) · [实板记录](../evidence/2026-12-12-entrance-delivery/README.md)。新版工具的 `--dashboard` 按约 1 Hz 写出带主机指标的 v2 JSON 行。默认不开探针，标准输入字节 `1` 开启最多 60 秒分段计时，`0` 提前停止，EOF 退出。#68 使用单独安装的 `rkcammon-web`，原终端程序保持 S21。

在仓库根目录用 `make rkcammon` 单独构建 Linux C++17 程序。在板上运行 `./rkcammon`，默认每秒原地刷新，Ctrl+C 结束。程序读取现役服务的 cgroup、procfs、驱动节点和 journal。发现 selfpath worker 后默认开启实时计时，需要可写的 tracefs。监控创建自己的 tracing 实例与临时 uprobe 事件，退出时清理。用 `./rkcammon --basic` 可以只读已有指标。默认目标为 `entrance30.service`，也可用 `--unit entrance15.service` 选择另一个位于 system.slice 的入口单元。

需要保存短窗时，可在板上运行 `./rkcammon --count 16 > camera-samples.txt`。`--count 16` 指打印 16 屏，`>` 把纯文本输出写入指定文件并覆盖其旧内容。`--interval 2` 可把刷新间隔改为两秒。第一屏的差分指标从第二个样本开始有值。

| 面板 | 怎样读 |
|---|---|
| CPU / Recorder / Detector | CPU busy 按 /proc/stat 的两次读数计算，各核分开。进程 CPU 的 100% 对应占满一个核，RSS 单位 MiB。根据 cgroup 和实际 argv 区分主进程及 selfpath worker，进程换代后重建基线。 |
| NPU / RGA / Thermal | 显示 NPU 驱动负载、当前 MHz 与各温区温度。RGA 优先读取原生 scheduler load。#68 使用 RGA2 驱动发起寄存器提交到硬中断入口的配对时长，累计后除以当前窗口长度，显示 driver busy est. 和完成任务数。这一估算含少量提交准备与中断响应时间。 |
| rkisp_mainpath / rkisp_selfpath | 每秒读一次 /proc/rkisp-vir0 的帧号和 frameloss。source FPS 是帧号增量除以实际采样秒数，driver loss 是驱动自报累计值。计算应用 DQBUF 序号缺口需要逐帧样本。 |
| H.264 ring input / Detection | 根据当前录像 PID 的日志，显示编码入环速率、已接受检测结果每秒数、上一个窗口的命中数/接受数。与 ISP 的副路出帧速率分别显示。日志超过 12 秒标为 n/a。 |
| RTSP / c0、c1 等 | 每个连接单列。PLAY 的 ring 给出游标到队尾的待处理编码帧数，以及最老待发帧到最新帧的 RTP 时间差。只剩最新一帧时显示 1 帧、0 ms。游标已被覆盖显示 outside ring。skip 是服务记录的等待关键帧时主动跳过计数，evict 是被覆盖等被动丢弃计数，均从本连接开始累计。TCP Send-Q 是该 socket 采样瞬间待发送或尚未确认的字节数，客户端解码、缓存及显示另行测量。 |
| Detect ms | 正式服务在线时，prep->result 从 worker 的 rga_scale_to 入口计到 npu_infer 返回，显示窗口均值、最大值和调用数。infer+post 从 npu_infer 入口计到同一返回点，含同步、推理和后处理。计数包含完整返回的调用，接受率由主路日志独立报告。未配齐一个窗口时显示 n/a。 |
| RKNN ms | 每个完整成功调用分四段，均为墙钟毫秒。run 是 rknn_run，get 是 rknn_outputs_get，post wall 从成功取回输出到开始释放，包含输出检查、YOLO 解码和 NMS。other 包含输入准备与同步、两次 API 间隔、释放输出及最终命中判断。四项的和可与同批调用的 infer+post 对账。 |
| NPU wait | 每帧在上述两次 API 内，worker 进入 RKNPU 提交 ioctl 后因阻塞被切出、直到被唤醒的累计毫秒。括号给出 run 和 get 各贡献多少。排除唤醒后的排队时间。该读数已经包含在 run 和 get 的墙钟里。芯片实际执行周期需要硬件侧计数。 |
| CPU post | post wall 扣除 worker 被切出到下次切回的时间，估算输出检查、解码和 NMS 在 CPU 上花的毫秒。仍包含极短的中断及探针开销。n 是当前窗口该项成功配对的调用数；跨窗口调用归到返回的一侧。 |
| Result age | S21 由监督器快照给出同一条已接受结果的源帧到就绪、源帧到接受、就绪到接受三段时间。stale 为本代次的年龄检查拒绝数。--basic 同样可用。超过 2 秒、离线或时序无效不显示数值。没有 v2 状态接口的旧版可从 --frame-metrics 对应的 .side.csv 读取。 |

RTSP 行在基础和详细模式都可见。当前客户端布局适配正式录像 ELF 的 build ID `d288ca83220899955699ae5ac859ae1afb63d4b2`，运行用户需能读取该进程的 /proc/PID/mem 与 fd。其他构建、权限不足和连接切换分别显示状态或 n/a。发布新版录像程序时需重新核对布局。[逐客户端字段与对照测量](../evidence/2026-12-09-rkcammon-rtsp-load/README.md)

终端过窄时可以拉宽 MobaXterm 窗口。缺接口、无权限、现役 ELF 缺少所需符号或未取得有效样本时，相应指标显示 n/a。[监控源码](rkcammon.cpp) · [原始面板验证](../evidence/2026-12-09-rkcammon/README.md) · [RGA 与检测总耗时](../evidence/2026-12-09-rkcammon-timing/README.md) · [RKNN 等待与 CPU 后处理实测](../evidence/2026-12-09-rkcammon-split/README.md)

> 本文含历史实验命令及当时的设备状态；执行前请核对当前代码和现场环境。覆盖 `/boot`、重启或替换现役库会影响共享设备，需事先获得授权。历史数字与验证不自动适用于当前版本。

## `h264_to_mp4.py` —— 离线封装

`python tools/h264_to_mp4.py input.h264 output.mp4 --fps 15` 使用 FFmpeg 复制裸 H.264 码流到 MP4，并用 FFprobe 比较解码帧数。必须自行提供近似恒定帧率；无法恢复原始采集时间戳，帧数一致也不能证明时间或画面完全正确。工具拒绝覆盖已有文件；封装失败或帧数不匹配时输出不可用。输入和输出的验证范围及演示计划见 [事件录像演示计划](../docs/acceptance/recording-demo-plan.md)。

## `iq_patch_smartrun.py`

给 Rockchip RK AIQ 的 IQ json 补上 AWB 的 `smartRun` 校准块。

**为什么需要**:RK3568 这套 BSP 里 `librkaiq.so` 是 2024-03 的 AIQ 6.0,而 `/etc/iqfiles`
下的 IQ 文件是 2022 年 schema(板上 36 个全部缺 `smartRun`)。库初始化 AWB 时,
`UpdateAwbCalibV2Para()` 发现 `smartRun.cfg` 的四组数组长度为 0,直接早退、不把数组
拷进策略,下一帧 `AwbPreProcV201()` 就拿 `NULL/NULL/len=0` 去调 `interpolation()` → 段错误:

```
AWB:E:lost smartRun para in json
Thread 9 "xc:GrpMsgThrd" received signal SIGSEGV
#0 interpolation(float const*, float const*, int, float, float*)
#1 AwbPreProcV201(...)
```

补上这 13 行 JSON 后,同一块板、同一个库:**600 帧 / 40.1 s 不崩**,AE 收敛到 Y≈47,
AWB 收敛到 U−1.5 / V−2.7。

> ⚠️ 这组数只是"单次能跑",**不代表 3A 可用**:后面的配对 A/B(`docs/image/awb.md` §8)显示
> rkaiq 三轮末态 Y = 181 / 51 / 75,AE 根本不可重复,日志里 `invalid main scene len`、
> `Can not get isp params buffer` 每帧都报。补丁的功劳只有一个:**不再崩**。

**用法**

```bash
# 先体检(不修改):打印 enable 与四个 _len
python3 iq_patch_smartrun.py /etc/iqfiles/imx415_xxx.json --check

# 打补丁,默认 enable=0(只补字段,不改变 AWB 行为)
python3 iq_patch_smartrun.py /etc/iqfiles/imx415_xxx.json

# 想真的打开 luma 自适应阈值
python3 iq_patch_smartrun.py /etc/iqfiles/imx415_xxx.json --enable 1
```

脚本按文本插入(保留原文件排版,只增 13 行)、插入后重新 `json.loads` 校验、
重复执行幂等;遇到 `"autoExtPara"` 不唯一时拒绝写入,避免插错相机。

**注意**

- 补丁只改 IQ,不动库和内核;
- `enable` 开/关的 AWB 结果差异在测量噪声内(180 帧对照:U−1.5/V−2.7 vs U−1.6/V−2.8),
  所以默认 0 最保守;
- 换 IQ 文件(升级/换 sensor)后要重新打一次;
- 想回退:删掉 `autoExtPara` 里的 `smartRun` 对象即可(或从备份还原 IQ)。

## `compat_test.c` —— 32/64 位 ioctl 对照

同一段代码编两份(armhf / aarch64),各自对一个 sensor subdev 发
`RKMODULE_GET_MODULE_INFO`,`main()` 只做一件事:打印 ioctl 返回值。

```bash
INC=$HOME/rk3568/RK_SDK/kernel/usr/include          # 注意 SDK 是嵌套路径
# 32 位静态
arm-linux-gnueabihf-gcc -static -O2 -I$INC compat_test.c -o compat_test32
# 64 位静态
aarch64-rockchip-linux-gnu-gcc -static -O2 -I$INC compat_test.c -o compat_test64
```

判据:

| | 未实现 `.compat_ioctl32` | 已实现 |
|---|---|---|
| `compat_test64` | OK | OK |
| `compat_test32` | `-1 errno=515`(= `-ENOIOCTLCMD`,VFS 找不到兼容入口) | OK |

注意 `#include <linux/videodev2.h>` 必须在 `rk-camera-module.h` 之前,
否则 `BASE_VIDIOC_PRIVATE` 未定义、`RKMODULE_*` 全部编译不过。

## `ab_awb.py` —— rkaiq AWB vs mini3a AWB 同场景对比

三条路径、同一分辨率、同一场景、同一时长,分别抓帧统计:

| arm | 做法 |
|---|---|
| baseline | 不跑任何 3A,DUT 直接出图(参考系) |
| rkaiq | 起 `rkaiq_3A_server`,由 librkaiq 闭环 |
| mini3a | 跑 `mini3a/mini3a`(自写的小 3A) |

每条 arm 输出:末帧平均 Y、U/V 相对 128 的偏移、收敛所用帧号、最后 5 个采样点的
抖动(峰峰值)。抓帧用 `grab`,统计只用原始 RAW10 的亮度/色度均值,不做 ISP 处理。

## `step1_install.sh` / `step2_verify.sh` —— 换驱动的正确姿势

> **前提:本 BSP 里 `CONFIG_VIDEO_OV8858_SM=y`(内建)**。`/proc/modules` 是空的,
> `/sys/module/ov8858_sm/` 只有 `parameters`/`uevent`、没有 `sections`;`lsmod` 什么都不打印。
> 往 `/lib/modules/$(uname -r)/extra/` 装 `.ko` + `depmod` + `modprobe` **全部无效**
> (`modprobe` 只回 `module is already loaded`),板上跑的还是编进 Image 的旧代码。
> 这就是"改了源码但 `enum_frame_size` 一直 `-ENOTTY`"的真因。

正确姿势是**重编 Image 并刷 `/boot`**:

```bash
# VM:驱动源码 → 内核树 → Image
cp ~/work/ov8858_sm/ov8858_sm.c ~/rk3568/RK_SDK/kernel/drivers/media/i2c/ov8858_sm.c
cd ~/rk3568/RK_SDK/kernel
TC=$(ls -d ../prebuilts/gcc/linux-x86/aarch64/gcc-buildroot-9.3.0-2020.03-*/ | head -1)
LD_LIBRARY_PATH=${TC}lib make ARCH=arm64 \
  CROSS_COMPILE=${TC}bin/aarch64-rockchip-linux-gnu- -j6 Image

# 刷机(Windows/VM 直接 scp;/boot 是 ext2 124M,原本 100% 满,先腾地方)
scp arch/arm64/boot/Image root@192.168.10.2:/boot/Image-4.19.232
ssh root@192.168.10.2 'sync && reboot'
```

`step1_install.sh` / `step2_verify.sh` 保留模块路线写法(只有把配置改成 `=m` 才有用);
`step2_verify.sh` 里的检查项(enum / compat / A/B)在内建路线下同样适用——把"模块来源"那一步换成
`grep ov8858_sm /proc/kallsyms`,看到 `t ov8858_sm_enum_frame_size` 就说明新 Image 生效了。

**不要热 `rmmod ov8858_sm`**:rkcif 仍把这个 sensor subdev 挂在它的 async notifier 上,
`v4l2_async_unregister_subdev()` 拆 media 图时和 rkcif 撞成死锁,整机 hang(串口只剩
tty 回显、网络全断、SysRq 不应答,只能断电)。这条教训在模块路线下依然成立。

## `tools/ab/` —— 同场景 A/B(配对法)

```bash
# 板上:拷到 /root/ 下直接跑,两轮 A/B 交替,间隔 <1 min
bash /root/pair_ab.sh
```

| 脚本 | 作用 |
|---|---|
| `pair_ab.sh` | 配对跑 A/B 两轮:每臂前重置 `exposure=300,analogue_gain=4`,A 起 `rkaiq_3A_server` 抓 180 帧、B 跑 `mini3a -n 400`,结果写 `/root/ab/` |
| `run_ab.sh` | 单轮 A/B(顺序执行,不配对) |
| `run_b.sh` / `run_a0.sh` | 只跑 mini3a / 只跑无 3A 基线 |
| `cpu_ab.sh` | 量 rkaiq daemon 与 mini3a 的 CPU(`/proc/<pid>/stat` ticks ÷ 帧数) |
| `iq_cmp.sh` | 原版 IQ vs 补丁版 IQ 的启动日志对照(证明 `invalid main scene len` 是原有的) |

数据落点:`/root/ab/{A.nv12,B.final.nv12,A_grab.log,B_mini3a.log,rkaiq.log}`。

结果见 `docs/image/awb.md` §8:mini3a 两轮逐位可重复(U/V 精确 128、AE 稳定 Y≈113),
rkaiq 三轮末态 Y = 181 / 51 / 75(3.6 倍漂移),CPU 却只有 mini3a 的 1/13。

**那个 1/13 是坏 daemon 的数字**——修好版本后见 §9 与下一节。

## `install_rkaiq_2022.sh` —— 把 rkaiq 换回与 BSP 配套的 2022 三件套

```bash
scp tools/install_rkaiq_2022.sh root@192.168.10.2:/root/
ssh root@192.168.10.2 'sed -i "s/\r$//" /root/install_rkaiq_2022.sh; bash /root/install_rkaiq_2022.sh'

bash /root/install_rkaiq_2022.sh --check     # 只看版本
bash /root/install_rkaiq_2022.sh --rollback  # 回滚到 2024 版
```

三条 md5 闸门(必须先通过才动手):

| 文件 | 2022 版 md5 | 2024 版 md5 |
|---|---|---|
| `librkaiq.so` | `654dc84e89edc0aae9ee5f646732ba62` | `be51ce86c4e5fdc9d702ead2311d89a6` |
| `rkaiq_3A_server` | `bc67a0fc6ca1221923132c65c3381aed` | `7640afb5b9c2133a865d4f93f3d9789d` |
| IMX415 IQ | `0666ba18ce1e4db30cddc92810587fb1`(331401 B) | `82e3adfe…`(788677 B，打过 smartRun) |

换完要 **reboot**:rkaiq 被杀后 ISP 可能停在 stream 未停的状态,紧接着开 `/dev/video5` 拿不到帧。
装好后 2022 daemon 的 AE/AWB 才真的闭环(实测 15 ms/帧,mini3a 36.3 ms/帧)。

## `camd.c --rknn` —— NPU 消费者(默认拷贝路径;`--npu-native` 为输入 native 实验)

> 口径:输入 native(RGA 直写输入 tensor dmabuf + `mem_sync(TO_DEVICE)`)仅 `--npu-native` 可选,
> 输出仍走 `rknn_outputs_get` 拷回;输入+输出全 native 的只有历史实验 `zerocopy/` mode C。
> 输出 native 已试过并回退(~5%/帧字节差,FROM_DEVICE sync 无效,疑 runtime requant;见
> `evidence/2026-10-25-质量保障线/`)。json 的 `cpu_copy_mb` 只统计输入侧。

```bash
# 板上编译(需要 rknn 头 + librknnrt + librga)
gcc -O2 -pthread -DHAVE_RGA -DHAVE_RKNN \
    -I/usr/include/rga -I/root/npu/3rdparty/rknpu2/include \
    -o camd camd.c -lrga -lrknnrt

# ISP 出图通道(NV12)-> RGA 缩到 640x640 RGB -> 直写 NPU 输入 -> rknn_run
/root/camd -d /dev/video5 -w 1920 -h 1080 -f NV12 -n 100 -b 4 \
    --rt-depth 2 --ev-depth 1 \
    --rknn /root/npu/examples/yolov8/model/yolov8n_rk3568_i8.rknn \
    --json /root/npu_1080p.json
```

实测(见 docs/29 §5.8):1632×1224 → 48.1 ms/帧(RGA 7.1 + NPU 41.0);
1080p → 66.5 ms(RGA 11.9 + NPU 54.5);4K → 78.9 ms(RGA 25.8 + NPU 53.1)。
瓶颈是 NPU,不是采集。

两个必须知道的约束:

- 历史全 native 实验涉及输入和输出的 native 属性；当前 `--npu-native` 只针对输入，输出通过 `rknn_outputs_get`。不要把历史全 native 的约束直接套成当前程序所有模式的要求。
- 停采集只能 `kill -TERM`。`kill -9` 打正在出流的进程会让 ISP 卡死(`rkisp_stream_stop timeout`),只能断电重启。
- 卡死后看 `/root/camd_stage.log`(`cap seq=` / `rga in` / `rga out st=` / `npu run in|out`),能定位死在哪一步。


## `hdr_demo.c` —— 板端 HDR 多帧融合(路线 A)

一条命令完成「设曝光 → 抓 3 档 → 线性域加权融合 → 存 NV12」,并打出各阶段耗时。
算法与 `hdr_fuse.py` 相同(曝光适中度 × 局部对比度,可分离盒式平滑),但用 C 重写、无需 numpy。

```bash
# 编译(VM 上交叉编译)
TC=$(ls -d ~/rk3568/RK_SDK/prebuilts/gcc/linux-x86/aarch64/gcc-buildroot-*/ | head -1)
export LD_LIBRARY_PATH=${TC}lib
${TC}bin/aarch64-rockchip-linux-gnu-gcc -O2 -std=gnu99 -o hdr_demo hdr_demo.c -lm

# 板端运行(前提:本次启动后从未起过 3A,见 docs/25 §7)
/root/hdr_demo -d /dev/video5 -s /dev/v4l-subdev6 -w 3840 -h 2160 \
               -e 60,300,1400 -n 6 -o /root/hdr2/fused_4k.nv12 -k
```

实测耗时(RK3568):4K 融合净 **1285 ms/帧**、1080p **346 ms/帧**。
效果(4K 同场景):高光溢出 5.74% → **0.00%**,暗部 73.5% → **7.07%**。
`-k` 会把每档输入也存成 `out.nv12.e<曝光>.nv12`,方便做前后对比。
## 27. 路线 B:2-lane DOL X2 的两个补丁 + 切换工具

`patch_imx415_hdr.py` / `patch_imx415_hdr_hts.py` / `hdr_cfg.c` 用于 docs/26 的实验。

```bash
# 在 VM 的 SDK 内核树上注入 HDR_X2 模式(幂等,重复跑会跳过)
python3 tools/patch_imx415_hdr.py
# 可选:把新表 HTS 翻倍(排除行速率因素)
python3 tools/patch_imx415_hdr_hts.py
# 重编 Image 后刷 /boot(见 docs/17 §10)
```

```bash
# 板上切换模式
/root/hdr_cfg /dev/v4l-subdev6 5   # HDR_X2
/root/hdr_cfg /dev/v4l-subdev6 0   # NO_HDR(切回后需再 S_FMT 回 3840x2160)
```

实测结果见 docs/26:传感器侧切换成功,CSI/ISP 侧 MIPI overflow 收不到帧,**未通**。
