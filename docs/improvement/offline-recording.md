# 事件录像离线工具

## SD 受管目录预检

在 Linux 仓库根目录运行 `make -f tests/recording/Makefile sd`，生成 `build/host-next/recording_sd_check`。它独立于服务包，不启动采集、挂载、写文件或改变配置。

用启动器实际收到的环境运行。要求 `CAMERA_STORAGE=sd`、`CAMERA_SD_UUID` 为小写 UUID、`CAMERA_RETENTION_ROOT` 为规范绝对路径 `$PACKAGE/recordings`，目录归当前用户且组和其他人无权限。可用最后一个参数传入管理器生效的 UnsetEnvironment 空格分隔列表。旧 eMMC 单元会清除 UUID，仅追加 Environment 不够。离线测试应使用独立包，不能用新挂载遮住原录像。

- `recording_sd_check --config "$PACKAGE" "$UNSET_LIST"` 核对变量、路径和回收参数，输出 mount=unchecked。默认高低线为 1024/768 MiB，周期 30 秒。卡容量不改变回收配额。
- `recording_sd_check --probe "$PACKAGE" "$UNSET_LIST"` 另用启动器的 pin 校验 UUID 对应块设备、独立挂载、可写 ext4、SD 介质和目录身份，检查 entrance30 的 1000 MiB 可用空间下限。任何失败均返回非零，无根盘回退。结果只代表检查当时，不能代替服务启动时再次校验、写入与同步测试。

离线测试覆盖配置拒绝、空目录未挂载和零文件落地，另复用 launcher 的 Card 正反例和 volume 的低空间、目录替换、恢复与 I/O 注入。实卡、拔卡、实际吞吐和掉电未测。

## 单次运行内的事件定位与连续预览

只读一个静止的事件副本目录，不能合并不同运行的目录。Linux、Python 3.8+，解码另需 FFmpeg 与 ffprobe。以下示例中 RUN 指向该副本。先查整件，再选检测来源、录像帧号或包表相对采集时间的半开区间。

```sh
python3 tools/recording/timeline.py "$RUN" --event 1
python3 tools/recording/timeline.py "$RUN" --event 1 --source
python3 tools/recording/timeline.py "$RUN" --event 1 --frame 112
python3 tools/recording/timeline.py "$RUN" --event 1 --range-ms 10350 10700 --media mp4 --y4m clip.y4m
ffplay clip.y4m
```

每段返回起解 IDR、裸流字节偏移、首张显示帧、末帧和从零计的段内序位（stop_ordinal 不含）。trigger 为触发帧，source 为检测来源，均是录像帧号，不等于驱动序号。epoch 或来源若无记录即为 null。available_ms 为实际首末采集时刻，范围外不补帧。缺段、轮转后续段不可见、驱动缺口和未证实的重叠会列入 gaps。完全无记录时无法区分未录制与已回收。

packet_index 连续的同帧多包合成一个访问单元。相邻段首尾同号 IDR 必须时间、总长度、全帧字节摘要一致才去重。无媒体时仅有包表候选（ledger-only 或回执已核包表及元数据的 ledger-hashes），缺载荷保留两份候选。raw-unsealed 表示裸流无回执，raw-hash 表示未提供 MP4。任何已提供的摘要、身份或载荷冲突均报错。只含重复帧的尾段可核对重叠，不能据此补造交付回执。

预览要求所有显示段为 four-hashes 且整件无缺口。默认从 H.264 偏移起解，MP4 分支另查实际 PTS 和关键帧，拒绝 B 帧重排、计数或分辨率变化。每段向前解到显示起点。输出为副本外新文件，固定 30 fps 的无压缩 YUV420，保留像素顺序，不能恢复真实时间间隔。建议先查短范围并预留空间，1080p 每秒约 93 MB。运行 `make -f tests/recording/Makefile replay`，用合成两段与整片、独立解码逐像素对比，并检查历史四段只有位置证据。

导出先用 ffprobe 核对各段尺寸，按实际帧数、像素和 Y4M 头计算总字节数，要求目标文件系统另留至少 256 MiB。空间不足在创建临时文件前拒绝。预检不会独占空闲空间，并行写满时仍可能中断，未完成的预览不会发布。

## 中断后的副本对账与恢复

只处理获准、已停止变化的 `run-NNNNNNNN` 副本。保留已有的 .jobs、原文件名与内容。禁止指向服务目录、受管根或正在写入的实例。工作目录与输出父目录须有容纳整份副本及新增封装的空间。

```sh
make build/host-next/camera_delivery
python3 tools/recording/recover.py "$RUN"
python3 tools/recording/recover.py "$RUN" --output recovered
```

默认在临时副本运行交付器的 --plan，只列出日志动作。指定新目录才在独立暂存区执行 --repair，复核 --audit-copy、包序、访问单元、MP4 PTS、解码像素摘要与跨段冲突，并回读源文件摘要。全部通过后才在新目录下发布同名实例，只含完整五件套。gaps 单列缺口，不填补缺帧。再次以恢复结果为输入并换一个新目录可检查幂等性。

缺意图的残片、来源冲突、失败回执、保留或回收标记、未知文件和链接均保护整份输入，不改名、不删除、不补造成功。该工具不执行回收。用 `make -f tests/recording/Makefile recovery` 复现文件组合，`make test-journal` 复现已有进程中断与受管回收。两项均未模拟块设备写序或实体卡突然掉电。

## 在 MMS 离线索引中按事件检索

搜索端只需要 Python 标准库、ffprobe、静止的完整实例副本和一个对应的 MMS-01 索引目录。支持单帧 CPU 索引或已提交的三帧 CPU 清单，两种目录分开查询。不会启动采集或推理服务。每次扫描目录、复核源文件和 MP4 时间戳，适合离线核对，尚未测试大规模查询性能。

文本编码另用本地 CLIP ViT-B/32 权重。图像及文本模型来自 RKNN Model Zoo 的 `examples/clip/model/download_model.sh` 所列同一组 ONNX，分词文件为 `openai/clip-vit-base-patch32/tokenizer.json`。模型、分词文件与 MMS 工具均由使用者另备，本工具不联网。精确 SHA-256 见 [clip_query.py](../../tools/recording/clip_query.py) 和 [search.py](../../tools/recording/search.py)。文本端实测 Python 3.12、onnxruntime 1.32.0、numpy 2.5.5、tokenizers 0.21.4。仅接收可打印 ASCII 短句，含起止符最多 20 token，末尾补 49407，超长拒绝。

```sh
python3 tools/recording/clip_query.py 'a red square' "$TEXT_MODEL" "$TOKENIZER" > query.json
python3 tools/recording/search.py "$RUN" "$INDEX" query.json -k 5
```

校验来源身份和摘要、CPU 模型或 26 部分有序布局摘要、短边 224 双三次中心裁剪的预处理版本、向量及记录摘要。三帧模式复算来源前后各 500 ms 的最近帧，等距取早、越界截断去重，再核对 MP4 PTS、清单及各帧记录。未提交的隐藏文件不参与检索。查询文件声明配对规格，须来自可信编码端，摘要本身不能证明向量的生成过程。

对两侧 512 维非零向量分别 L2 归一化，计算精确内积，按同一实例内每个事件的最高分排序，同分优先检测来源。用命中项的 event 配合 `timeline.py --source` 看来源，或用 `--frame` 传入 match.frame 看最相关的画面。中心裁剪可能丢失边缘目标。未测中文、真实场景准确率或正式服务并发。

### 复现与验证范围

从仓库根目录运行 `make -f tests/recording/Makefile test`。CI 在 Linux 用 FFmpeg、libx264 和真实主机交付器生成临时录像，检索回归使用构造向量，检验归一化、事件去重、帧身份、模型错配和损坏清单等。另有可选的真实 CPU 模型验证。下面的 MMS 指向外部已编译的 host-next 目录，IMAGE 指向完整图像 ONNX，LAYOUT 为 MMS 的 26 部分布局目录，需先配置对应 ONNX Runtime。工作目录必须是新建的私有目录，支持 MMS 所需的 O_TMPFILE。

```sh
set -eu
umask 077
make build/host-next/camera_delivery
case_dir="$PWD/build/recording-colors"
python3 tests/recording/sample.py "$case_dir"
run="$case_dir/run-00000001"
mkdir "$case_dir/single" "$case_dir/group" "$case_dir/queries"
for receipt in "$run"/*.delivery.json; do
  "$MMS/mms/index_cpu" "$MMS/camera_delivery" "$receipt" "$case_dir/single" "$IMAGE" 1
done
"$MMS/mms/mms_segments" "$MMS/camera_delivery" "$case_dir/group" "$LAYOUT" 1 "$run"/*.delivery.json
for color in red blue green; do
  python3 tools/recording/clip_query.py "a $color square" "$TEXT_MODEL" "$TOKENIZER" > "$case_dir/queries/$color.json"
done
for backend in single group; do
  python3 tests/recording/verify_queries.py "$run" "$case_dir/$backend" "$case_dir/queries"
done
```

三条英文查询分别匹配三段纯色合成录像，每条有两个异色负例。单帧和三帧目录各有 3 个事件，实测六次首位均正确，来源帧 122、222、322 均可按 MP4 跳转解码。该样本只验证配对和数据通路。
