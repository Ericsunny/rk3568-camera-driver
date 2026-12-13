# S25–S26 · RK3568 发布前专项验收 / Pre-release board checks

2026-12-13 · RK3568 #68 · Linux 4.19.232 · AArch64

**结论**　四项隔离验收通过，可以准备受控发布。现役 S21 和 P13 保持原样。正式服务切换、真实采流回退、eMMC 冷读及断电持久性仍无本轮证据。

**Decision**　All four isolated checks passed. Prepare a staged release. S21 and P13 remain unchanged. Production switching, rollback during real capture, cold eMMC reads and power-loss durability remain untested here.

[恢复设计 / Recovery](s25-recovery.md) · [告警协议 / Alert protocol](s26-storage.md) · [数据与版本 / Results](../../evidence/2026-12-13-s25-s26-board/results.json) · [采样记录 / Samples](../../evidence/2026-12-13-s25-s26-board/README.md)

## 0　边界与停止条件 / Scope and stop conditions

- 助手执行。相机基于 `3e712f0` 加本地 S24–S26，EdgeScope 基于 `2216ed5` 加本地 S26。Linux VM 交叉构建，GCC 9.3，C++17，候选交付、监督器及采集器的 SHA-256 与前轮构建一致。板钟偏差使 tar 提示文件来自未来。保留提示，未校时，所有时长取单调时钟。
- Assistant-run checks used camera `3e712f0` plus S24–S26 and EdgeScope `2216ed5` plus S26. GCC 9.3 and C++17 on the Linux VM produced the same delivery, supervisor and agent hashes as the earlier build. Clock skew caused tar warnings about future timestamps. The board clock was left alone. Durations use monotonic time.
- 私有 tmpfs，CPU 3、nice 19。板端运行真实交付程序、监督器及原生采集器，录像替身只发进度，清理程序为空操作。无设备访问、采流竞争、生产目录写入、系统服务操作或后台常驻。临时程序及数据在两端校验后移除。
- Private tmpfs, CPU 3 and nice 19. Real delivery, supervisor and native agent processes ran on the board. The recorder double only published progress. The cleanup helper did nothing. No capture device, live archive write, service changes or persistent test process. Temporary fixtures were removed after evidence verification.
- 每批核查同一生产实例、ready、armed=default、预录就绪、无活动事件，重启、驱动缺口、超龄、编码失败、归还失败均为零。温度上限 75 °C，完成帧率下限 29.5 FPS，接受率下限 14.5 Hz。越界停止新增负载。以下性能预算是本轮工程门槛。
- Check the same production instance between batches. Require ready, armed=default, available pre-roll, no active event, restart, sequence gap, stale result, encode or return failure. Stop adding load above 75 °C or below 29.5 completed frames/s or 14.5 accepted results/s. The budgets below apply to this experiment.

## 1　受控恢复 / Controlled recovery

[交付逻辑 / Implementation](../../src/service/reconcile.cpp) · [原始用例 / Test source](../../tests/integration/test_journal.cpp)

**判据 / Gate**　12/12。可恢复组须保留原始失败证据，重复恢复无变化。其余拒绝且不动文件。Recoverable cases must preserve original failure evidence and be idempotent. Refusals must leave files intact.

| 输入 / Input | 要求及实测 / Expected and observed |
|---|---|
| empty, held, archived-empty, archived-hold | 4/4。保留原失败文件 inode、修改时间和内容。普通 repair 不越权，显式 recover 完成后再跑一次，快照一致。 / Original inode, mtime and contents preserved. Ordinary repair refused. Explicit recovery and its repeat succeeded with identical final snapshots. |
| missing-raw, missing-output, wrong-hash, bad-receipt, retiring, archive-collision, foreign-hold | 7/7。退出 1，现场不变。 / Exit 1, snapshots unchanged. |
| busy | 1/1。锁忙退出 75，无覆盖。 / Busy lock, exit 75, no overwrite. |

- 单独编译的故障注入程序模拟 MP4 生成后、空回执或挂起记录归档后中断。恢复由未启用故障点的候选 ELF 执行。4 个合成 MP4 各解出 4 帧，16 帧摘要均与重复的测试图一致。另取一个恢复组和 33 组异常的静态副本，`--assess-copy` 验出 1 组四摘要与包表一致、15 组无视频、18 组残片待查。此处为合成分布，历史分类见前轮。
- A separate fault build interrupted execution after MP4 creation or archival of the empty receipt or hold. The ordinary candidate recovered the files. Each of four synthetic MP4s decoded to four frames with matching repeated test-pattern hashes. A separate static assessment verified all four digests and the packet ledger for one recovered group. The 33 synthetic anomalies yielded 15 without video and 18 partials for review. Historical classifications are in the previous report.

## 2　巡检开销 / Scan cost

[扫描 / Scanner](../../src/service/backlog.cpp) · [调度 / Scheduler](../../src/service/supervisor.cpp) · [原始计时 / Raw timings](../../evidence/2026-12-13-s25-s26-board/sweeps.csv)

**判据 / Gate**　完整受管巡检 p95 < 250 ms，60 秒一次的完整巡检均摊 < 单核 0.5%，新增任务为零。Full managed sweep p95 below 250 ms and less than 0.5% of one core at one full sweep per minute, with no new jobs.

- 同一份热 tmpfs。小组为 5 个正常轮次和另一个轮次中的 15 个空回执、18 组未归属残件。扩展组为 256 个轮次各一个健康事件。S21 源码对照 `6bab0a7`、变更前 PR26 `3e712f0`、候选按 A/B/C/C/B/A 顺序执行。每段预热一次再测 10 次。候选普通扫描另测两段。每格 n=20，p95 为升序第 19 个。直接计量 scan 调用的墙钟与进程 CPU，不含构造样本、fork、IPC 或清理进程。
- The warm tmpfs input had five healthy runs and a sixth with 15 empty receipts and 18 orphan groups. The scale case held one healthy group in each of 256 runs. Scanner source baselines were S21 `6bab0a7` and pre-change PR26 `3e712f0`. A/B/C/C/B/A, one warm-up plus ten timed calls per leg. Two more legs measured ordinary candidate scans. Each row uses 20 calls, p95 is the 19th sorted value. Wall and process CPU clocks cover scan only, excluding setup, fork, IPC and cleanup.

| 组数 / Groups | 路径 / Path | p50 ms | p95 ms | 最大 / Max ms | CPU 均值 / Mean ms |
|---:|---|---:|---:|---:|---:|
| 38 | S21 | 1.03 | 1.21 | 1.42 | 0.98 |
| 38 | PR26 | 5.97 | 7.89 | 8.75 | 5.92 |
| 38 | S26 完整 / Full | 11.78 | 12.52 | 12.53 | 11.55 |
| 38 | S26 普通 / Regular | 1.09 | 1.48 | 2.52 | 1.12 |
| 256 | S21 | 30.90 | 31.70 | 33.32 | 30.73 |
| 256 | PR26 | 63.06 | 63.99 | 64.10 | 62.19 |
| 256 | S26 完整 / Full | 152.65 | 155.70 | 156.23 | 149.74 |
| 256 | S26 普通 / Regular | 31.17 | 32.06 | 32.51 | 30.90 |

- 完整巡检比基线慢，换来坏回执与媒体结构检查。两组均无任务入队或冲突。完整巡检 CPU 均值除以 60,000 ms，折合单核 **0.019% 和 0.250%**。按每分钟 1 次完整和 59 次普通估算，扫描合计 **0.129% 和 3.288%**。后者包含既有任务扫描。目录多时应先量普通扫描与目录数量的关系。未测 eMMC 冷缓存、写入竞争与长期尾延迟。
- Full sweeps cost more than either baseline and add receipt and media structure checks. Zero admissions and conflicts. Mean sweep CPU divided by 60,000 ms gives **0.019% and 0.250%** of a core. One full plus 59 ordinary scans per minute estimates **0.129% and 3.288%** including normal task discovery. At scale, investigate the cost of ordinary scans versus run count first. Cold eMMC, concurrent writes and long-tail latency remain open.

## 3　告警联动 / Alert lifecycle

[实板序列 / Board series](../../evidence/2026-12-13-s25-s26-board/alerts.csv)

**判据 / Gate**　同一实例内严重告警仅触发一次，恢复要有新证据。过期、旧接口和缺测不能报健康。Raise once per incident and clear only with a fresh successful sweep. Expiry, older protocols and missing data cannot establish health.

- 板端真实进程以 PID 连接，候选 EdgeScope 每秒采样一次。首个完整巡检后，将仅含模拟异常的非活动轮次移到隔离目录，保留 5 组健康对照。进程退出后放回，并核对 136 份事件文件。主机通过原生 Relay 回放 69 条未修改的实板采样。第 1 条告警，2–59 条保持严重，60–69 条健康，仅第 60 条解除。两次巡检起点相距 60.374 s。监督器 72 次扫描，零交付、重试与错误。
- The native agent connected by PID and sampled at 1 Hz. After the first full sweep the inactive synthetic anomaly run was parked outside the test archive. Five healthy controls remained. The run was restored after exit and all 136 event files were checked. Host Relay replayed all 69 unmodified board records. Sample 1 raised, 2–59 remained critical, 60 cleared and 61–69 stayed clear. Sweep starts were 60.374 s apart. The supervisor reported 72 scans and no deliveries, retries or errors.
- 另做 6 条浏览器回放，包含人工注入 131 s 过期和两个 v2 样本。过期时仍未解除，旧接口均为未知。中文 1440 px 与英文 412 px 均显示坏回执 15、未归属 18，CSV 均保留 3 个缺测值。浏览器接入模拟事件流，未切换线上网关。
- Another six-record replay included an injected 131 s age and two v2 records. Expiry kept the incident open. Both old records remained unknown. Chinese at 1440 px and English at 412 px showed 15 invalid receipts and 18 orphan groups. Each CSV retained three missing values. The browser used a simulated event stream. The live gateway was unchanged.

## 4　版本回退 / Rollback

**判据 / Gate**　测试选择器遇错保持当前版本，核验成功后能返回旧程序，旧读者仍能读取，锁释放且候选数据不变。A failed checksum must leave the test selector unchanged. A verified switch back must preserve data, restore older readers and release locks.

- 隔离目录从旧版切到候选。手动校验时故意提供错误的旧采集器摘要，校验失败，未切换。核对真实摘要后，用临时软链接和同目录原子重命名切回 S21 和 P13 的独立副本。旧监督器退出 0，目录与归档锁均释放。旧采集器读候选监督器 2 条，新旧采集器各读旧监督器 3 条，均为可用 v2。另将四组已恢复副本放入旧测试包，8 次扫描，零交付、零重试，32 份文件含归档证据、标记及锁文件摘要不变。
- The isolated selector moved from old to candidate. An intentionally wrong old agent digest failed manual validation and the selector stayed put. Verified S21 and P13 copies were selected by atomic rename of a temporary symlink. The old supervisor exited 0 and released both locks. The old reader obtained two v2 samples from the new supervisor. Each reader obtained three from S21. With four restored copies S21 performed eight scans, zero deliveries or retries. All 32 files including markers, locks and archived evidence retained their hashes.
- 先导试验保留未归属组直至退出，末次扫描后返回 1，日志为 `errors=0 scans=9 failed=1`。这是监督器既有的 `scan_final && b.orphan` 分支。清洁对照退出 0。当前服务设置为 `Restart=no`。发布前须安排退出码处理与独立归档目录，不得为得到退出 0 删除原件。
- Leaving orphans through shutdown produced exit 1 with `errors=0 scans=9 failed=1`, matching the existing final-scan condition. The clean control exited 0. The current unit has `Restart=no`. Plan for the exit status and a separate managed root. Preserve originals regardless of status.

## 5　生产复核与边界 / Production check and limits

[健康记录 / Live checks](../../evidence/2026-12-13-s25-s26-board/health.csv)

- 22 次检查跨 603.320 s，生产进程、3A、采集器与工具摘要和启动时间未变。完成 18,100 帧、接受 9,050 条，约 30.001 FPS 和 15.000 Hz。相邻检查最低 29.974 FPS、14.952 Hz，最高采样温度 53.125 °C。停止条件均未触发。无真实事件或客户端进入，不能证明负载场景也无影响。
- Over 603.320 s and 22 checks the production instance, service start time, 3A, program and tool hashes were unchanged. 18,100 completions and 9,050 accepts yielded 30.001 FPS and 15.000 Hz. Minimum interval averages were 29.974 FPS and 14.952 Hz. Peak sampled temperature was 53.125 °C. No stop condition was observed. There were no active events or clients at checks. Behavior under load is still open.
- 三处目录前后 787 条元数据记录一致，含 704 个普通文件。比对路径、类型、大小、块数、inode、链接数、mtime、ctime 和权限。没有重读历史视频做全量哈希。旧库中 15 份空回执位于 S21 受管目录之外。新看板只说明当前受管范围，不能据此认定旧库已恢复。未向生产服务安装或发布任何版本。
- Across three archives, all 787 metadata entries matched, including 704 regular files. Compared path, type, size, allocated blocks, inode, link count, mtime, ctime and permissions. No full content hash pass over historical footage. All 15 empty legacy receipts are outside the active S21 root. A healthy managed archive cannot establish recovery of that separate library. No production install or release.
