# 单路事件服务维护记录

## 2026-12-12 · #68 入口录像与网页监控交付

[实现](entrance-delivery.md) · [验收与复编](../../evidence/2026-12-12-entrance-delivery/README.md)。将主路回队、检测匹配、事件前情、交付恢复和健康检查分开验证。S19 出现性能回退，恢复 NEON 后 S20 重新进行三组对照。S21 首次启动因目录检查回退，修正后完成独立目录切换。S22 沿用现有终端，网页按需采集。主机和 AArch64 干净复编通过，核对运行 ELF 和网页采集器摘要。首次宽泛校验包含目录，改按生成的 SHA256SUMS 严格校验 12 项。未重新启动正式业务。

## 2026-11-17 输入与测量

原阶段日志无法独立回答吞吐、序号缺口和归还顺序。增加默认关闭、4096条容量的逐帧内存观测，退出输出CSV/meta，显式保留截断和写入失败。记录DQ、编码输出、输入归还与QBUF，避免用媒体标签推算延迟。

编码共享已存在，本阶段量化copy/dmabuf：检测/观测关闭，各4轮504帧，recorder CPU成本/帧下降约15.9%，两者均15fps。共享持有buffer更久，copy保留，不解释为整机或显示收益。

## 2026-11-17 检测流水线

串行逐帧检测约13.18fps、DQ到QBUF中位约73ms，超过15fps预算。每两帧检测牺牲节奏，选择RGA后独立RGB交接使RKNN与编码重叠。两槽/单worker/八结果/200ms过滤，禁止覆盖RUNNING，错误、溢出与停止超时上报失败。

主机队列/策略和合成自检后做ABBA：串行13.1773/13.1799fps、缺口68/69；并行约15fps、缺口0、573/574结果全部有效。增加约1.17MiB RGB和约3.4%观测开启CPU成本/帧。后续r3加入SIGUSR1隔离与环观测，另做自检/资源/网络，不改记r1性能身份。

## 2026-11-17 场景与范围

人员1638帧/有效检测，三份自然收尾事件193/111/173帧，源与交付/MP4严格解码和哈希一致。多一次计划外再入镜，严格双轮协议保留false，不计算准确率。软件DQ到应用P95 88.521ms，未测精确物理入镜响应。旧manual约300ms显示基线不转移为流水线收益。

## 源码发布整理

集中说明当前IMX415主链、进程/线程、输入所有权、容量/失败与默认配置，OV8858和历史双路保留独立入口。公开字节一致的CSV/meta、结构化摘要与来源哈希；完整控制记录和影像另行保留。

队列、结果时效、指标、启动参数及基线判据接入Linux主机CI。发布检查包含主机回归、数据复算、文档链接、差异空白和敏感信息；命令结果见[发布记录](../../evidence/2026-11-17-single-camera-release/README.md)。本次不触发板端部署或新增物理实验。


发布回归首轮两个提取evw_close的主机夹具缺少新增触发元数据声明，编译失败；补齐声明后两组重跑通过，原断言未放宽、生产代码未改变。12个有效工作流组全部通过；首轮失败与修正轮分开保存在release-checks.json。CI脚本枚举改为NUL分隔，支持中文及空格路径。数据复算16份CSV/meta通过，当前公开文档链接与新增文本敏感标识扫描通过。

发布路径检查同时将两个历史串口辅助脚本的本机SSH/日志绝对路径改为SSH_BIN与SERIAL_LOG配置，保留排他创建日志和原控制逻辑；只作语法检查，未运行串口或重启板卡。

### 2026-11-20 · 单 IMX415 入口交付

将已验收副路实现与拓扑解析纳入源码，新增 entrance 构建与运行入口，补齐 RTSP 头文件构建依赖，保留历史模式。根据暂存源码在 #62 空目录构建，检查入口实参、自动与手动交付、局域网观看和主机回归。观测结果、二进制指纹、复现命令与适用范围见[本轮记录](../../evidence/2026-11-20-entrance-release/README.md)。

### 2026-11-20 · 原生事件片段回收接入

先在 585ba2d 上用 Python 夹具验证整会话回收，发现运行轮换需要重建预录与 RTSP。改用持续采集、监督器调度独立 C++ 回收进程，按回执核对文件并回收完整片段。恢复复核时将回执本身作为退役意图保留，使中断后能够再次校验剩余文件；目录扫描提前排除已完成片段。Linux 主机验证保护与中断状态，真板使用缩小配额和真实录像观察回收期间的逐帧采集与 RTSP。历史夹具、当前策略、命令和结果分别见[设计记录](recording-retention.md)与[板测证据](../../evidence/2026-11-20-native-retention/README.md)。

### 2026-12-09 · 正式业务旁路监测与 RTSP 观看负载

在 #68 正式入口服务按进程、驱动与发送器分段观测，分别验证 RGA、RKNN 阻塞、后处理和各 RTSP 连接。完整面板开关对照每组匹配 1800 帧；保持面板开启后，另做零路与一路拉流的 8 个交错窗口，共匹配 3601 帧。一路拉流时源帧到主路接受 P95 增加 0.140 ms，P99 增加 0.877 ms，服务零重启。提交前在独立 VM 目录按 C++17 和 -Werror 构建并通过主机回归，SDK GCC 9.3 重建的 AArch64 ELF 与此次实板映像 SHA-256 相同。[原理与五组板测入口](camera-perf-tool-design.md) · [实板映像指纹](../../evidence/2026-12-09-rkcammon-rtsp-load/after.txt)

### 2026-12-09 · 单 IMX415 正式入口与双摄候选分支

entrance 启动器限定 imx415-isp，ISP 主副路来自同一传感器。通用 apps 原先还构建独立的双摄启动器。将双摄 C++、Python 启动器及其专属主机测试保存在 [OV8858 双摄候选分支](https://github.com/Ericsunny/rk3568-camera-driver/tree/codex/candidate-ov8858-dual-camera)，从主线构建和 CI 移出。主线增加拒绝以 ov8858-isp 启动 entrance 的回归，保留单传感器调试路径和带版本的历史实验。候选分支记录了独立双服务和侧摄取帧的不同验证范围；#68 侧摄 7/180 帧及 CSI CRC 来自既有短测。本轮验证构建与启动边界，未运行新的板端采集。

## 2026-12-13 · 旧 MP4 和交付回执为空

助手只读清点旧库、S20 和 S21，复核历史清单、日志行号与媒体摘要。旧库 15 份空回执，13 份终态 MP4 为空。旧回收器曾告警。虚拟机以同一组 4 帧输入复测板端交付 ELF，旧版无同步调用，S21 有 15 次。首次链接缺 pthread，重编旧 ELF 哈希不符，改用留存原件。S21 隔离样本因目录权限和缺少凭据两次拒绝，由封段流程创建新样本后成功。复刻无意图的目录结构，PR26 识别 18 组残件，漏掉 15 组空回执。见[调查、证据与修复判据](delivery-incident.md)。未改程序或原件，未部署，未实测断电。

## 2026-12-13 · S23 历史保全

助手以 122 份历史事件文件的既有哈希为基线，分七批读取 147 份已关闭事件文件（含对照），板上历史文件重核全部一致。私有副本中保留 2 份原 MP4、另封装 7 份，共 5,108 帧逐帧 SHA-256 相同。run-45 完整输入校验失败，另取包表确定的前缀，742 帧严格解码并比对通过，只标残片。未回填正式目录。

## 2026-12-13 · S24 完整性巡检

以 3e712f0 为基线，补充回执轻量检查与显式离线深查。初版在副本核对 38 组。补充错误回执、错误关联、同长篡改、忙锁和回收回归后，又在有意图的路径拦截媒体为空的成功声明。最终版本在真实副本复验 15 组空回执、18 组其他残件、5 组完整，受管副本两次扫描零入队。主机三项回归、ARM 交叉编译、QEMU 离线输出比较、干净源码应用补丁及文件指纹核对通过。未部署。见[分步记录及验收范围](s23-s24.md)。

## 2026-12-13 · S25 / S26

助手在 3e712f0 加 S24 的本地工作树上验证受控恢复。先做离线分类，38 组全部匹配历史基准，147 个副本摘要不变。仅允许显式恢复有凭据的组，保留空回执或挂起记录。12 个新增恢复场景、提交与回收中断和 33 个实际交付任务通过。详见 [S25](s25-recovery.md)。

S26 用独立本机 v4 端点联动 EdgeScope，旧端点不变。第一次受管测试指定了发布目录外的临时根，启动器拒绝。把测试数据放回临时包的 recordings 后通过，未放宽保护。Linux Node 首次漏打包 examples 和配对 CSV，补齐后 48/48。联动数据来自历史副本、健康对照和模拟过期。实板约 719 秒首尾核对同一服务实例，无重启、驱动序号缺口、超龄、编码或归还失败。未部署新程序。见 [S26](s26-storage.md) 与 [记录](../../evidence/2026-12-13-s25-s26/results.json)。

The local S24 baseline on 3e712f0 passed 12 recovery cases and 33 actual deliveries. All 38 groups matched their expected class and all 147 copy hashes remained intact. The initial managed test used an invalid archive root. Moving the fixture into the package's recordings directory preserved the production guard. Adding missing example inputs and the paired CSV fixed the initial Linux test packaging failure. All 48 Linux Node tests passed. S26 used copies, healthy controls and injected expiry. The existing board service remained on the same instance across about 719 seconds without new deployment, restarts, gaps, stale results, encoding or return failures.

## 2026-12-13 · [S25–S26 实板专项 / Board checks](s25-s26-board.md)

助手以真实交付程序、监督器及采集器配合进度替身完成隔离验收。12 个恢复用例通过。38 与 256 组完整巡检 p95 分别为 12.52 和 155.70 ms。第 60 条实板样本才解除告警。残件保留到末次扫描时退出 1，健康对照退出 0。旧监督器读取 4 组恢复副本，32 个文件摘要一致。首次管道解码计数、静态目录命名、补充回放时间错位均保留于[复测记录](../../evidence/2026-12-13-s25-s26-board/README.md)。生产实例 603.320 秒内未切换，787 条目录记录一致。

Assistant-run isolated tests paired real delivery, supervisor and agent binaries with a progress double. All 12 recovery cases passed. The 38 and 256 group p95s were 12.52 and 155.70 ms. Sample 60 cleared the alert. Final orphan detection returned 1 and the clean control returned 0. Four restored groups retained 32 file hashes under the old supervisor. See the [retests](../../evidence/2026-12-13-s25-s26-board/README.md) for the initial decode count, directory naming and replay clock discrepancy. The production instance and 787 metadata entries were unchanged across 603.320 seconds.

## 2026-12-15　SSRC 统一及 P38 验收

[修复前定位](../../evidence/2026-12-15-edgescope-p38/README.md)发现通告值和 RTP 头不符。统一单 NAL 与 FU-A 的 SSRC，SETUP 输出八位十六进制。[发布与恢复](../../evidence/2026-12-15-ssrc-release/README.md)保留旧版复现及 #68 复测。随后完成[环与断开复盘](../../evidence/2026-12-15-p38-field/README.md)及[同板隔离回放与预览](../../evidence/2026-12-15-p38-event-preview/README.md)。现役预览 2070 帧，隔离事件交付 226 帧。没有当天真人触发和 eMMC 并发实测。发布前从 c8c5312 的独立检出核对正式归档，Linux 下 test-rtsp-next 通过。

## 2026-12-20　录像校验与高清突降

1. 上轮 P 在高清 IDR 中途突降时最长 254.6 ms。以 f4f0fc3 的独立检出核对现役 s26-ssrc-r1、候选归档和本机内核固定版本。将先前完成的 DRM PRIME 和 4 KiB 帧身份校验整理到 7237611，增加主机边界测试。首次回归缺少 deploy，补齐后通过。
2. [预设判据](../../evidence/2026-12-20-preview-player/plan.md)后运行独立 PQQPQQQQ。Q 提前一个慢包触发，恢复 I 帧最低 QP 42。保留 3A、内核和正式发布目录。核对备份、两端哈希和恢复定时器，两次遇到待交付后推迟，第三次队列空且无客户端时短停。实拍侧 7086 帧完成，3541 个检测结果采纳，8 段全部交付。按原配置恢复 #68 和 armed=default。恢复后同一实例约 397 s 完成速率 30.001 fps、采纳 15.003 Hz，采样末 15 段交付、待处理和错误均为零。
3. 板内 Q 最大交付间隔 219.125 ms。前两种 SDL 钩子无法识别本机实际上传路径，修正后用全黑片和参考画面校验。保留并行、单跑和成对时钟对照。保持流内 PTS 时 Q 最大显示间隔 228.788 ms，仍有一次同源重复和三次降速到低档首画面超 250 ms。[结果与限制](preview-player-20261220.md)区分这些口径和系统时钟跳变引起的长间隔。项目讲稿原段落后增补，回读仅目标位置变化。
4. 实拍快照 db0bef4，整理后 40f6d7e 抽出独立码率测试。用干净源码重新构建，采集程序与拆分后产物、viewer 和交付程序与实拍产物、TS 供流和渲染探针与对照产物分别相同。没有重启板卡或发布试验程序。核对 [野火 BSP](../../evidence/2026-12-20-preview-player/bsp.md)，现行 4.19 已有启动前零时间戳检查。原始媒体留在私有归档，清理临时目录。
