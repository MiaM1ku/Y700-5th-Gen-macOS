<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
[English](README.en.md)

# TB-323FU（SM8850）摄像头

`Sm8750Camera` 把后摄 S5KJNS 与前摄 GC08A8 作为 RAW10 实时流提供给 UserClient（ABI 2）。`baldur-camera=1` 启用；缺省时驱动在 `probe()` 退出，不映射任何寄存器。

| 文件 | 内容 |
| --- | --- |
| `CameraHw.h` | SM8850 寄存器、时钟与传感器常量，各节注明 Linux 来源 |
| `CameraPower.h` | 一次会话的投票、时钟、TITAN_TOP、CCI、供电、复位、MCLK、芯片 ID 与逆序断电 |
| `CameraStream.h` | CSIPHY → CSID-lite 0 → TFE-lite 0 → 双缓冲，自动曝光，停止与隔离 |
| `CameraBin.h` | 交付客户端前的 2×2 同色合并 |
| `SensorTables.h`、`CameraTables.h` | 由 Linux 驱动生成的寄存器序列（GPL-2.0-only） |
| `CameraSmmu*.h` | 只映射帧缓冲的 SMMU 窗口 |

板级参数来自 `boards/baldur/board.toml` 的 `[camera]`，由 `board-header.py` 生成头文件。

- MM1（多媒体 NoC）投票必须早于 TITAN_TOP 上电、晚于其断电，否则后续投票会一直等到 TITAN_TOP 断电才完成。
- `shared = true` 的供电轨与 PHY 供电轨和屏幕、UFS、USB 共用，驱动从不投关闭票；PHY 供电轨也不改电压。
- PMIC 引脚写入经 `Sm8850Spmi.h` 的门控：APID 属于 EE 0，且写通道只读返回的 `TYPE/SUBTYPE` 与观察通道一致。
- 写主控越出窗口或帧保护区时，流在 SMMU 处被阻断，缓冲、时钟与供电保持到重启，期间拒绝再次启动。
- 两个摄像头共用一条接收链，同时只能启动一个。后摄对焦马达未驱动。

主机测试以带依赖关系的硬件模型运行整个会话：

```sh
make test OUT=/path/to/output
```
