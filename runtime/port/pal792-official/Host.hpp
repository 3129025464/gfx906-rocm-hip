#pragma once
#include "Pal792Resources.h"

namespace Pal792Clr::Official {
struct HostOptions {
  bool atomic = false;
  bool interprocess = false;
  bool pairEligible = false;
};
int AllocateHost(Pal792Session, uint32_t device, uint64_t bytes, Pal792Buffer owner,
                 HostOptions, Pal792Buffer*, uint64_t*);
int RegisterHost(Pal792Session, uint32_t device, void* pages, uint64_t bytes, Pal792Buffer*, uint64_t*);
}
