// ROCclr blitcl.cpp uses the SDK's OCKL initializer with one 256-lane workgroup.
extern void __ockl_dm_init_v1(ulong, ulong, uint, uint);
__kernel void gfx906_init_heap(ulong heap, ulong blocks, uint bytes, uint slabs) {
    __ockl_dm_init_v1(heap, blocks, bytes, slabs);
}
