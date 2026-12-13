# S25 · 受控恢复 / Controlled recovery

[原始调查 / Incident](delivery-incident.md) · [S23–S24](s23-s24.md) · [操作入口 / CLI](../../src/service/reconcile.cpp) · [回归 / Tests](../../tests/integration/test_journal.cpp)

## 使用条件 / When to use it

- 先在隔离的静态事件副本上运行 `camera_delivery --assess-copy RUN`。保留 S24 原始分类，额外返回 recovery。none 表示四份文件和包表核验通过。media_only 表示可在另一个私有目录尝试 --salvage，不能补签交付。review_partial 需要人工核查，no_video 未发现可用的视频字节。退出 0 为全部核验通过，1 为存在异常，2 为输入或执行不合规。
- Run `camera_delivery --assess-copy RUN` on an isolated static copy first. In addition to S24 findings, none means the four hashes and ledger agree. media_only is a candidate for --salvage into a separate private directory. review_partial requires inspection. no_video means no video bytes were found. Exit 0 indicates verified files, 1 findings, and 2 invalid input or execution failure. Never infer original delivery from a salvage.
- `camera_delivery --recover EVENT.json` 是单组显式写操作，只用于具备有效凭据的停止任务。要求已有任务锁，独占后复核原始意图、摘要、包表和解码。空回执还必须有完整输出意图和唯一匹配的最终 MP4。保留旧回执与挂起记录的 inode，以不可覆盖的方式移至 .jobs 中，并同步目录。之后复用原发布和验证路径。已完成组重复执行无改动。历史凭据保留会阻止普通回收。失败状态由 --retry 单独处理，缺少文件身份则拒绝。
- `camera_delivery --recover EVENT.json` explicitly modifies one stopped job. It requires an existing journal lock and rechecks raw intent, hashes, packet ledger and decode under an exclusive lease. An empty receipt additionally requires an exact output intent and matching final MP4. Original inodes move without replacement to .jobs, both directories are synced, then the original commit path resumes. Verified repeats are no-ops. Preserved failure evidence blocks ordinary reclamation. Explicit failures use --retry and must identify the files.
- 无意图、非空坏回执、媒体冲突、非标准挂起、历史重名、忙锁或回收中止恢复。保留现场，先调查。标准 --repair 不会自动解除挂起，旧正式根仍受保护。
- Missing proof, corrupt nonempty receipts, conflicting media, foreign holds, history collisions, busy locks and retirement stop recovery. Preserve the evidence. Normal --repair never releases a hold automatically. The old production root stays reserved.

## 验收 / Acceptance

2026-12-13，基于 3e712f0 加 S24 的 Linux 隔离实验。两次 38 组分类一致，9 组仅媒体、1 组残片待查、23 组无视频、5 组通过。147 份副本摘要未变。12 个恢复场景覆盖归档后中断、重复执行、原 inode 保留及拒绝反例。make test-journal 及 make test-delivery-queue 通过。未在实板执行恢复、断电或部署。

On 2026-12-13 the isolated Linux build used 3e712f0 plus S24. Two assessments agreed on 38 groups with 9 media-only candidates, 1 partial, 23 without video and 5 verified controls. All 147 copies retained their hashes. Twelve recovery cases covered interrupted archival, repeated commands, original inodes and refusal paths. Both journal and delivery queue targets passed. No recovery, power cut or deployment on the board.

[后续 #68 隔离验证 / Subsequent isolated board checks](s25-s26-board.md) · 12/12。保留历史原件。 / 12/12, originals preserved.
