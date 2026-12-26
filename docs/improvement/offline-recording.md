# 事件录像离线工具

## SD 受管目录预检

在 Linux 仓库根目录运行 `make -f tests/recording/Makefile sd`，生成 `build/host-next/recording_sd_check`。它独立于服务包，不启动采集、挂载、写文件或改变配置。

用启动器实际收到的环境运行。要求 `CAMERA_STORAGE=sd`、`CAMERA_SD_UUID` 为小写 UUID、`CAMERA_RETENTION_ROOT` 为规范绝对路径 `$PACKAGE/recordings`，目录归当前用户且组和其他人无权限。可用最后一个参数传入管理器生效的 UnsetEnvironment 空格分隔列表。旧 eMMC 单元会清除 UUID，仅追加 Environment 不够。离线测试应使用独立包，不能用新挂载遮住原录像。

- `recording_sd_check --config "$PACKAGE" "$UNSET_LIST"` 核对变量、路径和回收参数，输出 mount=unchecked。默认高低线为 1024/768 MiB，周期 30 秒。卡容量不改变回收配额。
- `recording_sd_check --probe "$PACKAGE" "$UNSET_LIST"` 另用启动器的 pin 校验 UUID 对应块设备、独立挂载、可写 ext4、SD 介质和目录身份，检查 entrance30 的 1000 MiB 可用空间下限。任何失败均返回非零，无根盘回退。结果只代表检查当时，不能代替服务启动时再次校验、写入与同步测试。

离线测试覆盖配置拒绝、空目录未挂载和零文件落地，另复用 launcher 的 Card 正反例和 volume 的低空间、目录替换、恢复与 I/O 注入。实卡、拔卡、实际吞吐和掉电未测。
