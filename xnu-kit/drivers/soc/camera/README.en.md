<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
[中文](README.md)

# TB-323FU (SM8850) cameras

`Sm8750Camera` offers the rear S5KJNS and the front GC08A8 as a live RAW10 stream behind a UserClient (ABI 2). `baldur-camera=1` enables it; without it the driver declines in `probe()` and maps no register.

| File | Contents |
| --- | --- |
| `CameraHw.h` | SM8850 registers, clocks and sensor constants, each section with its Linux source |
| `CameraPower.h` | One session: votes, clocks, TITAN_TOP, CCI, rails, reset, MCLK, chip ID, and power-down in reverse |
| `CameraStream.h` | CSIPHY → CSID-lite 0 → TFE-lite 0 → two frame buffers, auto exposure, stop and quarantine |
| `CameraBin.h` | 2×2 same-colour binning before a frame reaches the client |
| `SensorTables.h`, `CameraTables.h` | Register sequences generated from the Linux drivers (GPL-2.0-only) |
| `CameraSmmu*.h` | An SMMU window over the frame buffers alone |

Board values come from `[camera]` in `boards/baldur/board.toml`; `board-header.py` generates the header.

- The multimedia NoC's vote (MM1) comes before TITAN_TOP powers up and goes after it is off; otherwise the next vote does not complete until TITAN_TOP collapses.
- Rails marked `shared`, and the PHY rails, also feed the panel, UFS and USB: the driver never votes them off, and never gives a PHY rail a voltage.
- PMIC pads are written through `Sm8850Spmi.h`'s gate: the APID belongs to EE 0, and the write channel answers a read of `TYPE/SUBTYPE` as the observer channel does.
- When the write master leaves its window or a frame's guard, the stream is blocked at the SMMU; buffers, clocks and rails stay until a reboot and further starts are refused.
- Both cameras share one receive path, so only one runs at a time. The rear lens motor is not driven.

The host test runs whole sessions against a hardware model with its dependencies:

```sh
make test OUT=/path/to/output
```
