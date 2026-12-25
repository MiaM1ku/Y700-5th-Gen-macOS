// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

// Whether a landscape picture of either camera has to be turned by 180 degrees. The rear sensor is mounted at 90 degrees and the
// front one at 270 (live-fdt.dtb sensor-position-roll), so both read out upright with the panel's right edge up and upside down
// with its left edge up. Sm8750Sensors publishes the edge; in portrait, flat or without it, the last landscape answer (`last`).
static inline int baldurCameraRotate180(int last)
{
  io_service_t sensors = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Sensors"));
  if (!sensors) return last;
  CFTypeRef edge = IORegistryEntryCreateCFProperty(sensors, CFSTR("sm8750-sensors-edge"), kCFAllocatorDefault, 0);
  IOObjectRelease(sensors);
  if (!edge) return last;
  if (CFEqual(edge, CFSTR("right"))) last = 0;
  else if (CFEqual(edge, CFSTR("left"))) last = 1;
  CFRelease(edge);
  return last;
}
