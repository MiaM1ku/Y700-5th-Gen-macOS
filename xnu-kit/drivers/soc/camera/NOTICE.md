<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Third-party notices

The following adapted files originate from `https://github.com/lenzhang/UniXNU-xiaomipad8pro`, commit `751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb`, `package/PianoCamera`, under BSD-2-Clause-Patent, copyright (c) 2026 Leo Zhang:

- `CameraHw.h`, `CameraIsp.h`, `CameraPower.h`, `CameraSmmu.h`, `CameraSmmuWindow.h`, `CameraStream.h`, `CciMaster.h`, `Sm8750Camera.cpp`, `Sm8750CameraABI.h`.
- The build consumes `package/include/`, `package/PianoKeyboard/CmdDb.h`, and `tooling/k27/NativeKextGlue.cpp` from the same pinned commit. Their original notices remain in those dependencies. `PianoMmVotes.h` uses the multimedia vote storage provided by PianoA830.

The original BSD license is retained in `LICENSE`. Board configuration, sensor sequencing, SMMU synchronization, DMA validation, idle startup and client shutdown have been adapted.

`SensorTables.h` contains the register sequences of `drivers/media/i2c/s5kjns.c` and `gc08a8.c` from `kernel/patches/0045` of `https://github.com/joonhoekim/tb323fu-linux`, under GPL-2.0-only. The S5KJNS driver is based on Qualcomm Technologies, Inc.'s S5KJN5 driver and the GC08A8 driver on MediaTek's GC08A3 driver (copyright 2024 MediaTek, Zhi Mao); both by Joonhoe Kim.

`CameraTables.h` contains the CSIPHY lane data of `drivers/phy/qualcomm/phy-qcom-mipi-csi2-3ph-dphy.c` (Linux, `kernel/patches/0013` of the same repository), under GPL-2.0-only; copyright (c) 2011-2015 The Linux Foundation and (c) 2016-2026 Linaro Ltd.

New adapter and client files have their licenses declared individually. No Apple SDK, kernel collection or system-volume material is included.
