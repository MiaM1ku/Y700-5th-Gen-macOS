// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../BaldurUnitSeed.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
using namespace baldurunit;
int main()
{
  uint8_t zero[16] = {}, ones[16], seed[8], w[6], b[6], again[6];
  memset(ones, 0xff, sizeof ones);
  assert(!seedFromGuid(nullptr, seed) && !seedFromGuid(zero, seed) && !seedFromGuid(ones, seed));
  std::set<std::string> seen;
  for (unsigned n = 1; n <= 20000; ++n) {
    uint8_t guid[16] = {};
    memcpy(guid, &n, sizeof n);
    assert(seedFromGuid(guid, seed));
    assert(wifiAddress(seed, 8, w) && btAddress(seed, 8, b) && wifiAddress(seed, 8, again));
    assert(!memcmp(w, again, 6) && memcmp(w, b, 6));
    for (const uint8_t *m : {w, b}) {
      assert((m[0] & 3) == 2 && !isPlaceholder(m, kWifiPlaceholder) && !isPlaceholder(m, kBtPlaceholder));
      assert(seen.insert(std::string(reinterpret_cast<const char *>(m), 6)).second);
    }
  }
  assert(!wifiAddress(seed, 7, w) && !btAddress(nullptr, 8, b));
  puts("unit_seed_host: ok");
}
