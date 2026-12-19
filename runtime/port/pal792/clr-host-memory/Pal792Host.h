#pragma once
#include "../clr-compute/Pal792Resources.h"

// The resource IDs use the same PAL session and cleanup domain as normal GPU buffers.
int Pal792CreateHostMemory(Pal792Session session, uint32_t ordinal, uint64_t bytes,
                           Pal792Buffer shared_owner, bool svm_atomics, Pal792Buffer* buffer, uint64_t* gpu_va);
int Pal792RegisterHostPages(Pal792Session session, uint32_t ordinal, void* page_address,
                            uint64_t page_bytes, Pal792Buffer* buffer, uint64_t* gpu_va);
