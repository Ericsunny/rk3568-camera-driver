# 2026-12-20 · P 与 Q 实拍和播放取证

[判据](plan.md) · [阶段报告](../../docs/improvement/preview-player-20261220.md) · [实验代码和复现步骤](../../experiments/preview/README.md) · [驱动调查](bsp.md)

## 环境与过程

- RK3568，4.19.232 #68，IMX415，原有 3A 常驻。Windows 主机和开发 VM 的日期为 2026-12-20，板钟为 2024-06-18，未调时。只用同一机器的单调时钟计算间隔，不在板和 VM 之间直接减时钟。实拍包含真实检测，事件触发采用固定脉冲。
- 以 f4f0fc3 为底，核对候选和上一阶段归档的源文件。开发 VM 上执行 `make -s test-entrance-next test-journal test-supervision test-delivery-queue test-rtsp-clients`，最初归档缺 deploy 配置，补入 deploy 和 web 后全部通过。新增包边界单测后另跑 `make -s test-segment-writer`。板端使用 SDK 的 aarch64-rockchip-linux-gnu 工具链和 FFmpeg 58/58/56。实拍后重新拆分策略并验证交叉编译和主机用例。
- 先在独立目录准备程序、核对两端 SHA-256、备份原发布文件及服务配置。开启恢复计时器，前两次检查有待交付录像，第三次 pending、clients、errors 均为 0 后才短停。以独立 systemd 瞬态单元运行 `camera_demo imx415-isp entrance30`，设置独立 CAMERA_RETENTION_ROOT 和 FRAME_METRICS、CAMERA_STORAGE=emmc、RTSP_BIND_IPV4=127.0.0.1、RTSP_PORT_OVERRIDE=18617。285 s 上限，试验单元和正式服务冲突互斥。
- 末窗关闭后结束采流，核对编码、归还及交付日志、两份备份和 3A，再恢复原服务。板钟造成 tar 的未来时间提示，systemd 提示服务文件可能变化，原包与本轮备份逐项比对未见改动。未改默认启动配置。[恢复样本](restore.json)按同一服务实例的 sent_ns 差计算。未把计时器启动当成恢复证明。
- ffplay 4.2.7、SDL2 软件渲染、640×360 输出、单解码线程。先前用 SDL_UpdateYUVTexture 和 SDL_RenderCopy 的两个探针在此后端读不到上传序号，废弃。改用 SDL_LockTexture / SDL_UpdateTexture 加 SDL_RenderPresent，黑色对照 10 帧均检出，首张纹理可能重绘。每次 PLAY 从参数集和 IDR 独立解码，保留全部参考帧并逐段核对纹理数，再连续回放。小探测窗存在估帧率告警。缺失帧、像素异常、渲染间隔分别记账。
- parallel 是两个窗口同时回放并另做分段参考。solo 每次一个，均取 Annex B 并让播放器按系统时钟赋时间戳。发现额外长间隔后增加 paired 诊断。相同完整 AU 以相同顺序和实际间隔送入 MPEG-TS 封装器，给两个播放器分发完全相同的字节。pts 使用单调交付时间，wall 重新按系统时间赋值。只给这一轮同步记录时钟。开发头文件从 VM 配套 Ubuntu 软件源解包至临时目录，未改系统软件和时钟。
- 原始日志、时序、媒体和哈希归档保留在维护者本机。[摘要](SHA256SUMS)用于核对私有归档，不包含室内原片、设备标识、连接地址、凭据和服务备份。发布内容可复算统计，无法仅凭公开数据重建现场画面。

## 数据字典和复算

- [frames.csv](frames.csv) 收录 C1 的 4226 个输入，i 从零计。source_us 与 forwarded_us 以板端窗口内首张副帧为原点。pts_us 和 wall_us 分别以各自第一张实际提交画面为零，只记首次呈现，空值表示该输入未显示。按 run 分组、跳过空值，后一个时间减前一个时间即可复核相邻可见画面间隔。起播重绘见 [exceptions.csv](exceptions.csv)。
- [playback.csv](playback.csv) 汇总四种播放器条件。逐窗结果见 [parallel](parallel.csv)、[solo](solo.csv)、[pts](pts.csv)、[wall](wall.csv)。[clock.csv](clock.csv) 是每窗绝对值最大的实时减单调时差变化，保留正负号。max 和 worst_downgrade、worst_upgrade 单位 ms，skipped 是输入数减实际呈现的不同输入数。

- [board.csv](board.csv) 为按 30 s 分窗合并的帧数据，P 两窗、Q 六窗。all 额外包含分窗起点前的三张主帧。主副持帧为 QBUF 完成减 DQBUF，检测年龄为采用减驱动时间，ret 为提交到输入归还，单位 ms。P99 取升序第 ceil(0.99n) 项。
- [clients.csv](clients.csv) 逐端。C0 不限速，C1 变档，C2、C3 常驻低档。n 统计交付完整帧，high 为其中高清数，reconnect 是连接代次变化次数，same 按相邻源时间差绝对值不超过 12 µs。age_p95 是交付减源时间。max_gap、over250 和 over500 不含首开。
- [transitions.csv](transitions.csv) 的 gap_ms 是切换前后相邻完整帧交付间隔，edge_to_first_ms 是从变速到新档首帧，delta_us 是相邻曝光差。降档用 C0 同源帧的 IDR 大小、C1 半帧字节和日志交叉核验，edge_offset_ms 使用 C0 的首字节作参照。[recovery.csv](recovery.csv) 区分请求的最低 I QP、MPP 报告值、J 常规预算和实际传输字节。
- 每种播放器结果的 present 为渲染提交次数，unique 按参考图像对应的输入序号去重。黑帧判据为 RGB 三通道均不高于 16 的像素超过 99.9%。unknown 指找不到相等的独立参考，hashDup 是参考图像歧义。repaint 是同纹理重绘，rep 是同一输入重复上传，same 是不同输入呈现同次曝光。delay95 从计划送入播放器到呈现，含缓存等待，非玻璃到玻璃延迟。probe95 单位微秒，其余时延单位 ms。
- 各 *_switch.csv 中 shown_gap 仅为旧档最后呈现至新档首次呈现，adjacent_max 同时检查切换点前后各三个间隔，防止漏掉在旧档最后一帧前的卡顿。missed_front 是新档首个实际画面前略过的输入数。全程最大间隔独立计算，原始 250 ms 门槛始终保留。
