# 性能改进与验证

## 2026-12-20 · 高清 IDR 降速和实际播放

[实拍与 ffplay 对照](preview-player-20261220.md) · [独立测试程序](../../experiments/preview/README.md) · [分窗数据与复核方法](../../evidence/2026-12-20-preview-player/README.md) · [BSP 补丁](../../evidence/2026-12-20-preview-player/bsp.md)

## 2026-12-15 · RTSP 与 EdgeScope P38

[修复前的跨端定位](../../evidence/2026-12-15-edgescope-p38/README.md) · [SSRC 修复、发布及回退](../../evidence/2026-12-15-ssrc-release/README.md) · [环淘汰与断开复盘](../../evidence/2026-12-15-p38-field/README.md) · [隔离事件与现役预览验收](../../evidence/2026-12-15-p38-event-preview/README.md)

[重构版实现与编译](entrance-delivery.md) · [#68 验收与局限](../../evidence/2026-12-12-entrance-delivery/README.md) · [S22 网页监控](../../web/monitor/README.md)

- [rkcammon 观测原理与数据入口](camera-perf-tool-design.md)
- [正式服务监控开关对照](../../evidence/2026-12-09-rkcammon-on-off/README.md)
- [零路和一路 RTSP/TCP 的逐帧延迟对照](../../evidence/2026-12-09-rkcammon-rtsp-load/README.md)

入口留证交付版采用单 IMX415 的 ISP 主副路、连续扫描与联合监听。[当前组合与同板复现](../../evidence/2026-11-20-entrance-release/README.md)。以下双 RGB 槽数据保留为早期实现对照。

- [结果与取舍](project-review.md)：版本、条件、收益及限制。
- [架构与所有权](../overview/architecture.md)：缓冲归还、交接、过载和停止。
- [测量口径](measurement-contract.md)：吞吐、损失、CPU、检测年龄和显示延迟。
- [可复算数据](../../evidence/2026-11-17-single-camera-release/README.md)：CSV/meta、摘要和来源哈希。
- [维护记录](worklog.md)：问题、选择、实现和验证。
- [受管录像保留](recording-retention.md)：原生服务接入、事件保护、重启续清与同板短测。

完整控制记录和影像另行保留；公开数据不包含可识别人员录像或本地操作材料。失败、版本差异和协议偏差保留，不将历史、替身或局部优化扩展为整机证明。

- [PR26 复审与回归](pr26-review.md) · 短事件确认、旧轮次巡检、准入状态及 v2/v3 兼容。

- [旧 MP4 与空回执调查](delivery-incident.md) · 持久化、回收保护、恢复范围和离线导出判据。

- [S23 历史保全与 S24 完整性巡检](s23-s24.md) · 已验证媒体、残片和回执巡检边界。

- [S25 受控恢复 / Controlled recovery](s25-recovery.md) · [S26 存储告警 / Storage alerts](s26-storage.md)

- [S25–S26 发布前实板专项 / Pre-release board checks](s25-s26-board.md) · 恢复、开销、告警和隔离回退 / Recovery, overhead, alerts and isolated rollback.
