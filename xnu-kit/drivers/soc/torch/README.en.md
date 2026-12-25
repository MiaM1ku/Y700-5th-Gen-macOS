<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->

The PMH0101 flash module (SPMI bus 0, PPID `0x1ee`) drives the rear LED on channels <1 4>. Disabled by default; ON uses the LED's torch rating, 500 mA. The vendor tree's second LED <2 3> is not fitted and is never driven. PMIC thermal/fault protection and write readback remain active, and `Sm8850Spmi.h` checks the EE owner and the write channel before the first write. baldur-torch=1 surveys read-only, baldur-torch=2 enables control. CLI: on [mA [seconds]], off, toggle, status. No default automatic deadline.
