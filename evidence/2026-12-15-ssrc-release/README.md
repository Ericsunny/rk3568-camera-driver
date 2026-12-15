# #68 SSRC 修正和独立发布

本分支以 c8c5312 为基线。[正式构建输入](release-sources.sha256)对应仓库中的发送实现与测试文件，可在仓库根目录执行 `sha256sum -c evidence/2026-12-15-ssrc-release/release-sources.sha256`。保留的 [旧工作区清单](sources.sha256)对应 929700c 的独立修正，用于复核旧实现，不能用它校验本分支。

2026-12-15 · [机器可读结果](summary.json) · [发送实现](../../tools/rtsp_hub.c) · [线格式测试](../../tools/tests/rtsp_wire_test.c)

**现役为 s26-ssrc-r1。** 构建源为 c8c531216452e07323c81a6b87279571e8fd7729 加本次局部修正。其原始树和 entrance-v2 工作区 e35e41c 一致。相机 main 的旧版发送路径也修正并单独做线格式测试。实际发布仅更新 S26 的 evrec，其余 7 个程序、4 份配置沿用已验文件。均由助手实施和验证。

## 原始问题和选择

旧 SETUP 输出十进制 210241480，之前实板 167 个完整单元的 RTP 头 SSRC 均为 0。客户端可能使用通告值识别源。仅按槽位规避会留下客户端协议差异。用非零 0x89ABCDEF 构造旧代码线格式回归，确认短 NAL 断言失败。旧实现两处清零后只填写前八字节，单 NAL 和 FU-A 都遗漏最后四字节。

现在由 rtsp_assign_ssrc 在 SETUP 时取随机值，在客户端表锁内排除零和活动冲突，有限重试失败只结束该连接。Transport 使用八位十六进制。rtp_header 统一编码序号、时间戳和网络序 SSRC，分片共享该值。参考 [RTSP §12.39](https://www.rfc-editor.org/rfc/rfc2326.html#section-12.39) 和 [RTP §5.1](https://www.rfc-editor.org/rfc/rfc3550.html#section-5.1)。

## 验证和切换

1. 取板端 MPP、RGA、RKNN 头和库，GCC 9.3 先复现原 evrec SHA256 1f8fd341…，只换发送源后得到 ead6137a…。在 VM 运行 `make test-rtsp-next test-rtsp-clients`，再运行 `make test-entrance-next`。首轮全套测试因归档缺 91-s21.conf 失败，加入同一提交的 deploy 目录后通过。EdgeScope 的隔离副本逐帧解码并核对 30600 个包。两路 SSRC 各自稳定且不同，正常路解码 210/210，慢路 180/210，环淘汰 30。
2. 确认现役 #68、3A、启动选择和空闲状态。备份原库、程序、系统配置并核对 12 项与 37 个旧库文件。scp 后校验两端哈希，独立发布到 /opt/entrance/releases/s26-ssrc-r1，recordings 0700。只在无观众、无写入、无待交付或巡检时停 entrance30。临时设置 SendSIGKILL=no，确认原服务正常退出、8554 与 video5 释放，3A 仍持有 video6。
3. 用 93-s26-ssrc.conf 覆盖 92 号选择。重载后核对生效命令、录像根和实际 ELF。停服请求到就绪 12.13 秒。源检测 120 帧无缺口，FFmpeg 另解码 91 帧。撤出临时保护。板钟早于旧配置时间，NeedDaemonReload=yes 仍在，已按实际进程和哈希核验。
4. 两次普通接入共 4195 包，通告和实际 SSRC 一致，重连后值变化。329 个单元完整，末轮限时截止还剩一个未闭合单元，序号无缺口。486.091 秒内完成率 30.001 fps、接受率 14.999 Hz，驱动、超龄、编码和归还错误为零，预录就绪，归档巡检更新。无新事件，未测新录像交付。旧库哈希未变，未重启板卡，3A 未换，ready、armed=default。现役不加逐帧插桩，未核实端到端显示耗时。

## 回退和证据

回退时先分别保存两库并核验旧 S26，空闲保护性停服，确认资源释放，保留 3A。仅移出本次 93 号覆盖，重载后复核 92 号工作目录、程序与录像根，启动并复查源、速率、解码和健康。停止失败时保留现场，禁止强杀或混用两库。

关联 EdgeScope 仓库 evidence/2026-12-15-p38-release/ 和 docs/improvement/p38-release.md。原始命令、失败轮次、传输校验、回退备份和私有日志在 EdgeScope 的 local/evidence/2026-12-15-p38-release/，详见其中 commands.md 和 proof.sha256。
