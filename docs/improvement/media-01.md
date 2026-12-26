# MEDIA-01 · 独立多媒体实验

起点 `d32d6f5b157855b366d4ddea356633e43883a1c0`，分支 `feature/media-01-linux-multimedia`。实验位于 [tools/media-lab](../../tools/media-lab)，以下命令均在该目录执行。只使用独立 Makefile。没有部署入口，也不改变业务的编译、启动和设备选择。以下为开发自测，硬件验收另计。

Linux 主机准备 Bash、GNU Make、GCC/G++（C++17 和静态运行库）、Python 3.8+、pkg-config 与 libdrm-dev，执行 `make -j2 check kms`。无 libdrm 开发包时 `make check` 可只跑另外四项。独立 [GitHub Actions](../../.github/workflows/media-lab.yml) 只跑主机回归，不需要 SDK、QEMU、设备或宿主模块。见[验证范围及复测](../../evidence/2026-12-26-media-01/README.md)。

## vivid 多平面采集

`make vivid` 在 Linux 上静态编译并跑临时文件加 ioctl 替身。复用生产的 device.cpp、frame.c、session.c，选择 MMAP。仅此目标使用拒绝 MPP 导入的桩。替身包含错误驱动、NV12M 回读、首次排队中断、一次 EAGAIN 重试及故障后的整轮重开。每次归还先以旧 epoch 加相同槽和序号尝试，必须被拒并保持 USER_FRAME。

真实队列复测需静态 BusyBox、cpio、kmod、QEMU x86 和可读的匹配内核及未压缩模块。执行 `sh guest.sh "$kernel" "$release"`，例如 release 为 5.4.0-216-generic。脚本仅在客体 PID 1 加载依赖及 vivid，TCG 无硬盘和网卡。客体命令为 `/vivid-lab --vivid /dev/video0 0`。若单独执行，只能使用专属测试实例，控制项会改变该实例状态。无默认设备。先核 sysfs 和字符设备，再在采集层第一个配置调用前核实际 fd 的驱动及能力。只接受回读完全匹配的 MPLANE、NV12、一个内存 plane。

成功要求两个尺寸实际取帧、坏帧被拒、运行期 QBUF 失败仍由用户持有、STREAMON 和致命错误可退出、精确观察到 UINT32_MAX→0、每次出错后能重新开流。日志中 delivered 为通过检查的帧，gaps 单列，功能通过允许 TCG 调度跳号。程序未测试 ISP、DMA 一致性或 MPP 归还。

[两轮客体及替身记录](../../evidence/2026-12-26-media-01/vivid.txt) 中第一轮 1080p 出现 49 个序号缺口，且回绕用例的 96 次上限过短。第二轮上限 300，回绕起点 4294967168，第 129 帧归零，12 轮通过。

## 固定区域编码对照

`make roi` 测矩形、序列和统计。对照 MPP [e34f0dd1 的 ROI 栅格化和校验](https://github.com/rockchip-linux/mpp/blob/e34f0dd1520181eda061f91883c670504432fb8f/mpp/hal/rkenc/common/vepu541_common.c#L351-L469) 及 [H.264 的帧元数据与重编码分支](https://github.com/rockchip-linux/mpp/blob/e34f0dd1520181eda061f91883c670504432fb8f/mpp/hal/rkenc/h264e/hal_h264e_vepu541.c#L348-L357)。该版本按起点及宽高分别取整，要求可见边界内，最多 8 区。实验只用 1 区，半开矩形两端向外对齐到 16，越过可见行就拒绝。使用公开头文件的 MppEncROICfg，area_map_en=1，abs_qp_en=0，相对 QP 在 −51 到 51 之间。每帧新建元数据，关闭显式写空指针。禁止复制或重用未归还描述，异常保留到 encoder_close 销毁上下文。

交叉编译须给出编译器前缀 CROSS_COMPILE、匹配的 MPP_ROOT（usr/include/rockchip 和 lib/aarch64-linux-gnu/librockchip_mpp.so.1）。执行 `make roi-mpp`。可用 `qemu-aarch64-static -L "$sysroot" -E LD_LIBRARY_PATH="$MPP_ROOT/lib/aarch64-linux-gnu" out/roi-mpp --selftest` 单独测真实库的元数据。切换 SDK 后用 `make -B` 重建。

以下仅供后续独占编码器、另获硬件窗口时执行。新文件名防覆盖，任一错误保留该轮并停止。每轮相同移动纹理，合成源无 OSD，1080p30 High、GOP 15、CBR 4 Mbps。B 对 (640,240) 到 (1280,880) 设 −3，区域未经场景标定。

```sh
set -e
out/roi-mpp --encode 300 off A1.h264 A1.csv
out/roi-mpp --encode 300 on  B1.h264 B1.csv
out/roi-mpp --encode 300 on  B2.h264 B2.csv
out/roi-mpp --encode 300 off A2.h264 A2.csv
# 将四组完整文件放在分析机，使用本机编译的 out/roi 和 ffmpeg
python3 roi_compare.py 300 A1 B1 B2 A2
```

CSV 无表头，依次为帧号、开启标志、PTS 微秒、字节数、提交到包就绪及输入归还微秒。按 30 FPS 内容时长计算码率，运行速度另计。检查包序号、PTS、解码帧数与文件总长。单流顺序解码，按帧号再生参考图，亮度峰值 255。每对按帧求区域及背景 Y-PSNR 差值再取中位，无损区域拒判。B1 对 A1、B2 对 A2 均需码率比在 0.97 至 1.03、区域至少 +1 dB、背景至少 −0.5 dB。输出峰值帧长与耗时 P99。若不满足则退出 1，格式错误也必须丢弃该组。未测真实编码、重编码、码率收益、相机与业务负载。[复测记录](../../evidence/2026-12-26-media-01/roi.txt)

## DRM/KMS 的 TEST_ONLY 探测

安装有 libdrm 开发头和 pkg-config 的 Linux 环境执行 `make kms`。也可显式指定 DRM_CFLAGS 与 DRM_LIBS。单测使用带 padding 的灰阶 NV12、截断及错误 modifier 表，注入能力拒绝、分配失败、容量不足、映射失败、建 FB 失败、原子测试失败以及三种清理失败。检查逆序清理，清理错误也使程序失败。

后续仅在独占授权的实验环境由控制方传入专用 DRM fd，调用 `out/kms --test-only FD CONNECTOR CRTC UNUSED_OVERLAY`，参数均为十进制。fd 必须至少为 3 且可继承，调用会为该文件描述设置 ATOMIC 能力。只接收授权对象表中的已连通活动路线和空闲 overlay。对象表校验不证明 fd 来源，调用方负责提供专属权限。程序不会打开 card 节点、请求 master、切换模式或显示图像。

读取 possible_crtcs、NV12 及 IN_FORMATS 的 LINEAR 位。分配 640×540、8 bpp 的 dumb buffer，640×360 NV12 两个颜色平面共用一个 handle，UV offset 为 pitch × 360。只接受 BT.601 limited 和显式线性 modifier，以原尺寸发一次 TEST_ONLY。若驱动只支持隐含 modifier、固定色彩属性或不支持 dumb 分配，该严格探测会失败，不能据此排除其他显示方案。[自测记录](../../evidence/2026-12-26-media-01/kms.txt)。实际控制权、原子请求通过、扫描、翻页及热插拔均未验证。

## USB 高速等时 UVC 回放

`make uvc` 与 `out/uvc --replay 1 26 <uvc.events`。对照 4.19 BSP 的 f_uvc.c:828–852 与 g_uvc.h。目标参数 bulk=0、interval=1、maxpacket=1024、maxburst=0。只建模 HS 每 125 微秒一次传输。8.192 MB/s 为未扣头的上限，保守预留每次 12 字节后，每 666667 个 100 ns 有 533 个完整机会，最多 539396 字节。YUYV 320×240 和 640×360 各 15 FPS 在预算内，640×480@15 和 1080p30 超限。格式索引 1 为 YUYV，帧索引 1、2 对应上述两档。未支持原样 NV12、压缩格式及其他速度。

参数为视频流接口号、控制块长度（26 或 34）。按行回放 hs、setup 加 8 字节十六进制、data 加十六进制、on、frame、dq 加令牌、off、unplug 和 cancel 加令牌。setup 及 data 用小端 USB 字节序。48 MHz 为 34 字节控制块的模拟时钟。当前策略仅接受所列序号和固定帧周期。PROBE 可省略帧长和载荷值，COMMIT 必须回送协商后的值。错误、悬而未决的请求、未停流或悬挂缓冲均使回放失败。

仅在独立的三个槽中生成 YUYV。占满则拒绝新帧，不覆盖旧帧。正常归还按唯一令牌匹配。停流或拔线后继续等归还，cancel 代表底层已确认撤销。持有旧槽时禁止重启。回放不读写设备，不建 configfs，不控制 UDC，不改变 RNDIS。[自测记录](../../evidence/2026-12-26-media-01/uvc.txt)。尚无 USB 描述符部署、实际 EP0 应答、V4L2 OUTPUT 队列、主机枚举或吞吐证明。

## 曝光请求到可见响应

[mini3a](../../mini3a/mini3a.c#L115) 目前入环的是槽下标，按消费周期调节，缺少下述轨迹。参考版 rkaiq 的 SensorHw.cpp:1147–1156 用 frameid 和延迟配置（暂停时有例外）维护预计生效帧。其 rk_aiq_uapi_sysctl_getMetaData 入口返回失败。4.19 BSP 的 imx415.c:3051–3072 在运行时电源未激活时可直接返回，线性模式写 SHR0 = VTS − 曝光行数。dmarx.c:1089 起还区分同步计数和回读 ID。因此按四类证据分别对齐。没有修改 3A、传感器或驱动。

```sh
make exposure
python3 -B test_exposure.py --demo | python3 exposure.py
python3 exposure.py < steps.jsonl
```

使用 Python 3.8+。示例生成器给出完整输入。每行一个独立、已关联、无重叠的单次阶跃窗口，epoch 随重开递增。未来采集应单一控制者、线性模式、固定时长/增益/照明、同一未饱和灰区，先独立核实 SOF、统计和视频映射。不要用槽下标推算帧号。仅合并同一配置的同一轮数据。所有 ns 为同一单调时钟。

- 顶层记录 epoch、clock、mode、single_controller、mapping_verified、period_ns、from_lines、to_lines、request_ns、return_ns 和控制返回 rc。predicted_sof 可省略，仅代表 rkaiq 预测。可选 write 包含三次写均结束的 done_ns、合并 rc 及 shr0。缺失时 write_to_y 保持未知。
- frames 逐帧记录 epoch、sof、sof_ns、sequence、dq_ns、vts、gain、light、y。可选 stats_sof 和 stats_y 是已映射到 SOF 的统计帧与同尺度亮度。统计缺失或不一致单独标记。SOF、视频序号均按 uint32 回绕。时钟逆序、跳号、映射漂移、写失败、重开跨窗、光照等变化及帧周期偏离超过 5% 都拒判。
- 按最近一个不晚于事件的 SOF 定位请求、返回和实际写入。以请求所在帧及前两帧亮度中位为基线，极差最多 2，取沿阶跃方向连续两帧变化均至少 6 的第一帧。输出 SOF 差值及出队时刻。每组每方向至少 20 次已知写入才检查是否全部为两个 SOF 间隔。阈值为实验约定。仅有 NV12 时最多支持可见响应，不能证明物理积分起点。返回 0 表示至少一个有效窗口且无拒判，样本数与两帧假设需另看分组字段。

[合成回放与反例](../../evidence/2026-12-26-media-01/exposure.txt) 仅验证分析器，不能据此宣称现役 AE 存在缺陷或固定两帧生效。
