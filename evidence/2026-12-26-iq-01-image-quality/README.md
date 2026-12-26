# IQ-01　成像测量复测

基线 `81123b0fe141ac0840451ea7773a72a307d9cd02`。Linux x86_64，GCC 9.4，FFmpeg 4.2.7，ARM64 GCC 9.3，QEMU 用户态 4.2.1。开发自测。没有采集新画面。

## 可复现输入

```bash
make -f tests/iq/Makefile test
out=build/host-next
g++ -std=c++17 -O1 -g -fsanitize=undefined,address -no-pie \
  -fno-sanitize-recover=all tools/iq/camera_iq.cpp -o "$out/iq-san"
python3 tests/iq/test_iq.py "$out/iq-san"
demo=evidence/2026-11-06-event-demo/event.mp4
sha256sum "$demo"
set -o pipefail
for range in full limited; do
  ffmpeg -nostdin -v error -xerror -i "$demo" -vsync 0 -pix_fmt nv12 -f rawvideo - |
    "$out/camera_iq" 3840 2160 3840 "$range" --static > "$out/$range.jsonl"
done
```

历史 MP4 的 SHA-256 为 `2fba34c87bca40a8023d4f8786a9cd7865064cbe84322d42890dad31a7d3b65e`。本轮构建的主机工具为 `176301ec8e1369786d540fa96afc3e5d38c8c9e9559d4b5d856b12643caf8e9e`。使用交叉编译器加 `-std=c++17 -O2 -Wall -Wextra -Werror -static` 构建的工具为 `8eb03c3053301886603299358369865ba9611ecb6a79d24a4d1db599226dea02`。用 `qemu-aarch64-static` 对同一解码流的前两帧运行 full 模式，解析后的逐帧 JSON 与主机一致。工具链不同会改变二进制摘要。

## 结果和限制

13 个合成输入与错误路径用例在普通构建和 ASan、UBSan 下均通过。两种量程各读到 56 帧，直方图合计各 464486400 个 Y 样本。表中为逐帧算术平均，差分只取 55 对相邻帧。

| 量程假设 | 平均 Y | 亮端比例 | 暗端比例 | 梯度能量 | 静态差分代理 |
|---|---:|---:|---:|---:|---:|
| full | 120.39940408 | 0.00000172 | 0 | 4.58796525 | 0.25043256 |
| limited | 120.39940408 | 0.00007909 | 0.00386979 | 4.58796525 | 0.25043256 |

该录像的色彩范围标记为 unknown，画面有运动。静态模式仅用于复核计算流程。没有生效曝光记录和照明真值，控制值和驱动缺口保持未知。实机曝光收敛、噪声和可辨识度待测。

首版移动窗依赖采集表，只有图像和人工坐标时复现输入被拒。修订新增 `index,x,y` 格式。用前述视频按第 i 帧的 `x=24×i, y=200` 构造 56 行位置表，运行 `--track 320 480 --samples positions.csv`，共 8601600 个 Y 样本，输入坐标逐帧吻合，未输出虚构的控制或时间值。此处验证窗口寻址，不评定真实目标跟踪。

早期用例暴露尚无步长测量、控制关联和移动窗口。加入按行索引、严格的逐帧控制表与独立目标窗口后逐项复测。旧版 GCC 在优化时拒绝可能未初始化的可选返回值，改为显式输出参数。首次交叉工具链缺运行库搜索目录，补齐编译器自身的库路径再编译。详见[算法、适用条件与实机方案](../../docs/improvement/iq-01-image-quality.md)。
