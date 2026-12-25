// SPDX-License-Identifier: BSD-2-Clause-Patent
// The flash module's SPMI port: Sm8850Spmi.h's peripheral as the Bus TorchCore.h's Controller takes. The kext and the host test use
// this same adapter, so the test exercises the arbiter protocol the kext speaks.
#ifndef SM8750_TORCH_SPMI_H
#define SM8750_TORCH_SPMI_H
#include <Sm8850Spmi.h>
#include "TorchCore.h"

namespace sm8750torch {

struct SpmiPort {
  sm8850spmi::Peripheral pmic;
  unsigned reads = 0, writes = 0, readFailures = 0, writeFailures = 0;
};

inline bool portRead(void *ctx, uint8_t reg, uint8_t *value, unsigned bytes)
{
  SpmiPort &p = *static_cast<SpmiPort *>(ctx);
  ++p.reads;
  const bool ok = p.pmic.read(reg, value, bytes);
  if (!ok) ++p.readFailures;
  return ok;
}

inline bool portWrite(void *ctx, uint8_t reg, uint8_t value)
{
  SpmiPort &p = *static_cast<SpmiPort *>(ctx);
  ++p.writes;
  const bool ok = p.pmic.write(reg, value);
  if (!ok) ++p.writeFailures;
  return ok;
}

inline Bus portBus(SpmiPort &p)
{
  Bus b;
  b.ctx = &p;
  b.read = portRead;
  b.write = p.pmic.writable() ? portWrite : nullptr;
  return b;
}

}  // namespace sm8750torch
#endif
