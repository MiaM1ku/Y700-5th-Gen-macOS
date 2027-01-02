// SPDX-License-Identifier: BSD-2-Clause-Patent
// One IORegistry value. A key-down can request a wake before its short-press
// count advances. Only a manual off advances offSerial, zero means none yet.
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t presses, offSerial, requestedOff, lockRequest, pendingOn;
} BaldurScreenSample;
