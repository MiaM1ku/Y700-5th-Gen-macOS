<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->

PMH0101 闪光灯模块（SPMI Bus 0，PPID `0x1ee`）驱动后置 LED：通道 `<1 4>`，默认关闭，开启默认 500 mA（LED 手电额定值）。原厂设备树中的第二颗 LED `<2 3>` 未焊接，不驱动。保留 PMIC 温控、故障关断和每次写后读回；写入前经 `Sm8850Spmi.h` 校验 EE 归属与写通道。`baldur-torch=1` 只读勘察，`baldur-torch=2` 启用控制，CLI 支持 `on [mA [seconds]]`、`off`、`toggle`、`status`。默认无自动关灯计时。
