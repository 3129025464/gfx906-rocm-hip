// Use ROCclr's 16-byte aligned transfer width. Each wave owns a disjoint range;
// the submitting queue launches one lane per vector, rounded up to full waves.
using CopyVector = unsigned int __attribute__((ext_vector_type(4), may_alias));
extern "C" __attribute__((global, visibility("default"))) void staged_copy(
    const unsigned char* src, unsigned char* dst, unsigned bytes) {
    const unsigned lane = __builtin_amdgcn_workgroup_id_x() * 64u + __builtin_amdgcn_workitem_id_x();
    const unsigned offset = lane * sizeof(CopyVector);
    if (offset >= bytes) return;
    if (((reinterpret_cast<__UINTPTR_TYPE__>(src) | reinterpret_cast<__UINTPTR_TYPE__>(dst)) & 15u) == 0 && bytes - offset >= sizeof(CopyVector)) {
        reinterpret_cast<CopyVector*>(dst)[lane] = reinterpret_cast<const CopyVector*>(src)[lane];
    } else {
        const unsigned count = bytes - offset < sizeof(CopyVector) ? bytes - offset : sizeof(CopyVector);
        for (unsigned i = 0; i < count; ++i) dst[offset + i] = src[offset + i];
    }
}
