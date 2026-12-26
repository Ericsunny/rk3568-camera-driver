# MEDIA-01 离线验证

[命令与判据](../../docs/improvement/media-01.md) · 开发自测 · Linux x86-64，GCC 9.4、Python 3.8.10、QEMU 4.2.1。基线 `d32d6f5b157855b366d4ddea356633e43883a1c0`。五个实验实现至 `10742563f76d56da437693aa71b9490d56e6af41`。工作流还加强了负例退出码和管道失败检查。二进制摘要用于复核本次环境，其他工具链可能生成不同 ELF。

| 入口 | 本轮检查 | 未覆盖 |
|---|---|---|
| [vivid](vivid.txt) | 20 个 MMAP 替身周期，独立 TCG 客体的真实 vb2 队列，首轮回绕等待不足已修复 | 板上 ISP 和 DMA 共享 |
| [ROI](roi.txt) | 合成源跨架构一致，MPP 库元数据开关，软编相同输入对照拒绝改善 | 硬编实际重编码、归还及画质收益 |
| [KMS](kms.txt) | libdrm 链接，模拟设备失败清理，布局和 modifier | 实际原子能力和显示 |
| [UVC](uvc.txt) | 主机、BSP 头、AArch64 用户态回放 | 设备枚举、USB 传输及恢复 |
| [曝光](exposure.txt) | 人工构造正反阶跃、异常和未知写入 | 真实 SOF 映射和响应 |

## 复测

- 在仓库根执行 `make -C tools/media-lab -j2 check kms` 通过。工作流 YAML 由 PyYAML 5.3.1 读取并核对触发类型和命令。没有运行远端 Actions。
- 单独在动态链接主机构建中，使用 `-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -no-pie` 替换优化与静态链接选项，按 Makefile 中相同源文件和头文件重编，设置 `UBSAN_OPTIONS=halt_on_error=1`。四个程序的 `--selftest`、ROI 三帧生成及回读、UVC 事件回放通过，无 sanitizer 报告。
- 客体内核 `vmlinuz-5.4.0-216-generic` SHA-256 为 `c5bb7de4df4416f77e8eb33547a30673d84542c7b0ae789954ce82e8f8b26f09`。在 R2 同一 ELF 上另跑两次 `sh guest.sh "$kernel" 5.4.0-216-generic`。R3、R4 均 12/12 通过，回绕用例均 129 帧。R3 的 epoch 1 有 45 个序号缺口，R4 的 epoch 4 有 1 个，其余为 0。日志计数不代表稳定帧率。
