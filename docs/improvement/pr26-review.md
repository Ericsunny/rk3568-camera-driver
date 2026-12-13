# PR26 · 录制请求与巡检  /  Recorder review

基线 6bab0a7，目标分支 codex/entrance-v2。主机模拟媒体与文件系统，不改现役服务。
Baseline 6bab0a7. Isolated host media and filesystem fixtures. No live service replacement.

| 阶段 / Stage | 验收标准 / Gate |
|---|---|
| R1 | 1110 逐次与合批只开封一次，保留 104 来源，拒绝不补开，错代、间断、失效取消。 / One seal for split and batched 1110 with source 104. No delayed admission or stale carryover. |
| R2 | 旧登记目录无意图文件去重、计量、保留，活动租约及回收除外。 / Account for unproven groups in inactive runs without deleting them or counting leases or retirements. |
| R3 | 区分监督器与录像器准入 0–3、未同步、恢复、原因、拒绝分类和持续时间。 / Distinguish requested and applied blocks, transitions, reasons, counters and duration. |

对照 / Checks: make test-entrance-next test-entrance-sdk test-event-media test-journal test-supervision test-delivery-queue test-rtsp-clients, Node monitor tests, AArch64 builds. Use camera_delivery --plan on the affected run for manual review. No automatic recovery of unproven files.

## 2026-12-13 · Results / 结果

* R1: The same 1110 sequence previously sealed once or never, depending on batching. Keep the first accepted source until one event decision. A normal negative now ends only the streak. Invalidation and age checks are independent. Three schedules each seal once with driver 104. Wrong generation, timestamp, gap, cooldown, warm-up and admission block produce zero seals. A fourth hit preserves the first source. / 确认与连击分离，三种调度及持续阳性均仅封段一次。错代、时间戳、间断、冷却、预热、准入拦截均未开段。
* R2: Audit inactive registered runs on startup, at 60 s intervals and on final scan. Count logical bytes once per group, skip active leases and retirement. Three files totalled 22,866 B. No automatic deletion. / 启动、每 60 秒与收尾巡检。未决文件按组和逻辑字节上报。逐组人工核验。
* R3: The v3 local endpoint reports both admission masks, duration, six reason counters and unproven files. v2 and v1 remain 480 and 464 bytes. Backlog and stalled writer can both count for one request. A writer may still refuse a reservation. / v3 区分要求和实际标志、时长及六类拒绝，保留旧端点。积压与停滞可同时计数。允许并不预留容量。
* Initial host export lacked config. Repeated with config and checked AArch64 build digests. / 首次隔离打包漏 config，补齐后重跑通过。未在正式卡上替换或验证重启、断电与真实发生频率。No live upgrade, cold boot, power cut or field incidence measurement.

[Host results / 主机数据](../../evidence/2026-12-13-pr26/results.txt) · tests/unit/test_confirmation.c · tests/integration/test_journal.cpp · tests/integration/test_supervisor.cpp
