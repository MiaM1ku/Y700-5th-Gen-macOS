# AI Agent 安全操作规范（Lenovo Legion Tab Y700 5th Gen / `TB-323FU` / `baldur`）

任何操作本仓库或辅助用户刷机的 AI 助手必须严格遵守以下硬性红线：

1. **严禁修改受保护的 AVB / 系统分区**：禁止对 `recovery`、`dtbo`、`vbmeta`、`vbmeta_system`、`vendor_boot`、`super`、`persist`、`devinfo`、`oemowninfo` 执行任何写入或擦除操作。
2. **默认保持 BL 锁定（`efisp`）与双槽安全回退**：
   - 严禁建议或执行 `fastboot flash` / `fastboot boot`（原厂已锁 BL）；
   - 严禁让用户手动刷写非本机型的 `efisp`；
   - 日常更新仅通过 Android Root 写入 `macos_esp` 并配合 `IBootControl` 切槽 B + `/data/local/tmp/baldur-set-tries1 /dev/block/sde` 设置单次启动（重启自动回退 Android 槽位 A）。
3. **SPMI v8 写操作必须满足 XPU 安全门控**：
   - SM8850 SPMI Arbiter v8 最大外设数为 `8192`（Bus0=2048，不可写死 `< 2048`）；
   - 对任意 PMIC 寄存器发起写入前，必须确认 `chnl_owner == 0`（EE 0），且先在 `chnls + 0x200 * apid` 上执行只读 `ExtReadL` 校验其 `TYPE/SUBTYPE` 与 `obsrvr + 0x20 * apid` 一致。
4. **保持诊断回传**：保留 `baldur-diag-flush.sh` 将诊断日志落盘至 LUN0 `macos_nvram` (`sda16`)，严禁添加强制自动重启参数 `baldur-reset-after`。
5. **禁止提交专有二进制**：严禁向公开 Git 仓库提交 Apple SDK、macOS 镜像、KDK 或闭源厂商固件大文件。
6. **统一代号规范**：本项目设备代号为 `baldur`（`TB-323FU`），新增驱动、LaunchDaemon/Agent、boot-arg 与文档均使用 `baldur` / `Baldur` 命名。
