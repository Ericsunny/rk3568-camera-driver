# #68 · S25–S26 evidence / 实板记录

[步骤、门槛与结论 / Gates and conclusions](../../docs/improvement/s25-s26-board.md) · [版本与汇总 / Results](results.json) · [节选 / Selected logs](checks.txt)

| File / 文件 | Interpretation / 读法 |
|---|---|
| [sweeps.csv](sweeps.csv) | Process scan call timings in ns. Drop index 0 per leg. old = PR26, camera = full S26, tick = regular S26, -1 = unsupported receipt count. / 每段去掉序号 0，old 表示 PR26，camera 为完整巡检，tick 为普通扫描，-1 表示不支持坏回执计数。 |
| [alerts.csv](alerts.csv) | Relay result per unmodified sample. Elapsed time starts at the first sample, audit delta at the first scan start. No injected expiry here. / 原始采样的判定序列。采样时间和巡检时间各自从首次观测起算，未加入人工过期。 |
| [health.csv](health.csv) | S21 production observations. Deltas refer to stage 00. Temperature in millidegrees C. / S21 生产检查，以 00 为起点计算增量，温度单位为毫摄氏度。 |

**复现条件 / Reproduction conditions**

- 从 [journal tests](../../tests/integration/test_journal.cpp) 提取恢复分支。用 `ffmpeg -f lavfi -i testsrc2=size=192x128:rate=25 -frames:v 1 -c:v libx264 -preset ultrafast -f h264 tiny.h264` 生成一个 IDR，按 40 ms 间隔重复 4 次。仅造故障的副本开启 `ENTRANCE_TEST_CRASH`，普通候选执行 repair、recover、assess-copy。 / Extract the recovery cases and repeat one generated IDR at 40 ms intervals. Only the fault builder enables crash points. Use the normal binary for all recovery and assessment checks.
- 计时入口形如 `nice -n 19 taskset -c 3 timeout 9 ./bench-camera small 10`。每次调用同一受管根，非活动轮次，队列和游标为空，final 为 false。普通扫描另传 audit=false。健康组来自恢复成功的五件套，每个异常组单独命名。 / Measure the same enrolled archive with empty queue and cursor, final false and audit false only for regular ticks. Healthy groups copy the five recovered files. Anomaly stems are distinct.
- 测试包以 `CAMERA_STORAGE=local` 和包内 recordings 运行。监督器的 evrec 只发 50 ms 进度样本。对测试 PID 调用 `edgescope --pid PID --camera --count 69 --interval-ms 1000`。板端原始数据、辅助程序、编译参数和失败记录独立保存，公开数据省略路径、进程身份和视频。results.json 中两份 evrec 哈希对应进度替身。 / A private local package uses its own recordings and a 50 ms progress double. Target the test supervisor PID only. Native streams, fixtures, build invocations and failed attempts remain in the private evidence bundle. Both evrec hashes in results.json identify doubles. Public extracts omit process IDs, board paths and media.

**复测记录 / Retests**

1. 首次通过管道统计 framemd5 时，最后一组只读到 3 行。另存摘要文件，使用透传帧时序，四组均读到 4 帧。末组默认参数独立输出也有 4 帧，包 PTS/DTS 为 0、512、1024、1536。首次差异原因未定。 / The first piped framemd5 run returned three rows for the last group. Dedicated output with passthrough timing yielded four frames per group. The last group also produced four under default timing with matching monotonic packet timestamps. The initial discrepancy remains unexplained.
2. 首次静态核验目录名不合法，退出 2。按 run-NNNNNNNN 重建独立副本，正常组退出 0、异常组退出 1，文件摘要不变。 / Invalid static directory naming returned 2. Fresh correctly named copies returned 0 and 1 respectively, with unchanged hashes.
3. 第一次拼接补充回放时重写了采集器时间，破坏了与快照时间的关联。改用按实测时间排序的样本，仅重排序号，在专门一条中注入过期。69 条原始序列单独验证。 / The first supplemental replay changed the agent clock and broke snapshot alignment. The corrected replay preserved clocks and chronological order, changed sequence numbers and injected one expired age. The 69-sample series was checked independently.

## 交付复核 / Delivery checks

- Windows Node.js 24.15.0 · `node --test web/test.mjs tests/*.test.mjs` 通过 44 项，跳过 4 项，失败 0 项。存储专项 4/4。 / 44 passed, 4 skipped, 0 failed including all four storage tests.
- 两个工作区的 `git diff --check` 均通过。相机项目历史检查通过，另检查本轮文档、CSV、摘要和节选共 13 个文件。中英文网页各导出 6 行，3 个缺测值。 / Both diff checks passed. Camera history and 13 files were screened separately. Each language exported six records with three unavailable levels.
- 原始 176 行计时包括 16 次预热。按 8 个条件分别重算 p95 与 CPU 均值，逐项与 JSON 一致。两仓库共用的 69 行联动序列一致。 / Recalculated p95 and CPU means for eight conditions from 176 measurements including 16 warm-ups. Both repositories carry the same 69 decisions.
