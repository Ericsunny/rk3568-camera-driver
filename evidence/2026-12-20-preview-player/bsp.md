# RK3568 BSP 和 MULTI_RGA 补丁适用范围

核对日期为 2026-12-20。运行中的 #68 没有替换内核。

## 硬件和代码来源

实板设备树 model 为 `yckj-v200`，兼容串为 `rockchip,rk3568-yckj-btbv100`、`rockchip,rk3568`。SDK 内 YCKJ 的 dts/dtsi 是未跟踪的本地适配。没有找到可核实的 YCKJ 同型号公开维护仓库，无法凭这些字符串断定 PCB 厂或其收件渠道。

实际编译 VM 中的 origin 是 [LubanCat/kernel](https://github.com/LubanCat/kernel)。本机 `rk356x_linux4.19_stable.xml` 第 17 行把 kernel 固定在 [caaf385a](https://github.com/LubanCat/kernel/commit/caaf385a7f9f3d456a91c00cbfddb22f76a45df8)，2025-02-28，目标分支 stable-4.19-rk356x。[野火构建资料](https://doc.embedfire.com/linux/rk356x/driver/zh/latest/linux_driver/base_exper_env.html)也给出这条分支。板上内核有本地修改，不能把固定基线等同于板端完整源码。

## 公开分支

用 git ls-remote 查询分支，再核对 GitHub 提交时间与对应 blob。4.19 分支在 [2026-12-15](https://github.com/LubanCat/kernel/commit/2765350f198913480d230b3a57848934f75321d4) 更新过启动参数，11 月也有驱动配置提交。这证明近期有维护活动，不能据此承诺会接受外部 PR。检索目标分支只看到已关闭、未合并的 [PR 1](https://github.com/LubanCat/kernel/pull/1)，全仓检索未发现已合并的 PR，另有 [PR 2](https://github.com/LubanCat/kernel/pull/2) 处于打开状态。检索快照不代表厂商政策。

[2026-04-03 的多核 RGA 改动](https://github.com/LubanCat/kernel/commit/fec7eeca8486b7acc57b09f0384de5e7ddfbc487)已更换相关实现。以 2765350f 为准，核对三个原始文件后，用旧版三文件草案做 git apply --check，三个文件都无法直接应用。

| 文件 | 本次核对的实现 |
|---|---|
| [rga_job.c](https://github.com/LubanCat/kernel/blob/2765350f198913480d230b3a57848934f75321d4/drivers/video/rockchip/rga3/rga_job.c#L286-L310) | 超时清理在 irq_lock 下判空，也排除 hw_running_time 为 0 的任务，已覆盖旧误判的核心前提。 |
| [rga2_reg_info.c](https://github.com/LubanCat/kernel/blob/2765350f198913480d230b3a57848934f75321d4/drivers/video/rockchip/rga3/rga2_reg_info.c#L2481-L2503) | 仍可见启动写寄存器后再写时间。和本地把时间发布及启动放在同一锁域的实现有区别。 |
| [rga3_reg_info.c](https://github.com/LubanCat/kernel/blob/2765350f198913480d230b3a57848934f75321d4/drivers/video/rockchip/rga3/rga3_reg_info.c#L1964-L1983) | 同样需要结合当前中断、调度和引用路径判断，单凭顺序差异不能声称仍有竞态。 |

本地历史 #1501 是多项修正的独立启动。6040 次异步提交中有 60 个任务命中旧的误超时条件，随后全部正常完成。旧树精简草案做过对象级编译，未单独启动。没有在野火最新分支复现残余问题。建议保留旧基线的回归用例，确有旧版维护需求时可提供回移说明。只有在当前树复现独立缺陷后才值得另做最小修复。没有向厂商发帖、提 PR 或署名。
