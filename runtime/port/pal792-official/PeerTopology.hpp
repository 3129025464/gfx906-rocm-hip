#pragma once
#include "Pal792Resources.h"

namespace Pal792Clr::Official {
// Both ordinals belong to this PAL session. The provider HIP runtime has its own
// enumeration; it is joined to these adapters by PCI bus ID inside the query.
struct PeerLink {
  int type{};
  int hops{};
  int atomic{};
};
bool ReadPeerLink(Pal792Session, uint32_t source, uint32_t destination,
                  const char* sourcePci, const char* destinationPci,
                  bool topology, bool atomics, PeerLink&);
bool ReadPeerAccess(Pal792Session, uint32_t source, uint32_t destination,
                    bool& readable, bool& writable);
}
