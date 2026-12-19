#include "QwenProgram.h"
#include "Pal792Module.h"
#include "PrivateScratch.h"
#include <amd_comgr/amd_comgr.h>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <string_view>
#include <unordered_set>

namespace qwen_module {
namespace {
constexpr size_t NameLimit = 4096;
constexpr uint8_t HsaV4 = 2, HsaV5 = 3, HsaV6 = 4;  // ELF EI_ABIVERSION values.
constexpr uint32_t Read = 4, Write = 2, Execute = 1;
constexpr uint64_t DtRelaCount = 0x6ffffff9;
constexpr uint32_t AmdgpuAbs64 = 3, AmdgpuRelative64 = 13;
constexpr std::string_view embedding = "_ZN6strata7kernels12_GLOBAL__N_123embedding_gather_kernelEPKhPKfS5_xiiiPf";
constexpr std::string_view scale = "_ZN6strata7kernels12_GLOBAL__N_112scale_kernelEPfxf";
constexpr std::string_view add = "_ZN6strata7kernels12_GLOBAL__N_110add_kernelEPfPKfx";

bool Fits(uint64_t offset, uint64_t bytes, uint64_t size) { return offset <= size && bytes <= size - offset; }

template<class T> T At(const uint8_t* data, size_t offset) {
    T result;
    std::memcpy(&result, data + offset, sizeof(result));
    return result;
}
bool Within(const Image& image, uint64_t address, uint64_t bytes, uint32_t flags) {
    return std::any_of(image.segments.begin(), image.segments.end(), [&](const Segment& seg) {
        return (seg.flags & flags) == flags && address >= seg.start && Fits(address - seg.start, bytes, seg.size);
    });
}
struct Symbol { uint64_t address, size; uint8_t type; uint16_t section; };
using Symbols = std::unordered_map<std::string, Symbol>;
using Tags = std::unordered_map<uint64_t, uint64_t>;

int LoadSegments(const uint8_t* data, size_t size, Image& image, Tags& tags, uint64_t max_mapped_bytes) {
    const uint8_t hsa_elf64[] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0x40};
    const uint32_t flags = At<uint32_t>(data, 48);
    // gfx906 on these adapters reports XNACK and SRAM ECC disabled. An ANY target also matches.
    if (std::memcmp(data, hsa_elf64, sizeof(hsa_elf64)) ||
        (data[8] != HsaV4 && data[8] != HsaV5 && data[8] != HsaV6) ||
        At<uint16_t>(data,16) != 3 || At<uint16_t>(data,18) != 224 ||
        At<uint32_t>(data,20) != 1 || At<uint16_t>(data,52) != 64 || At<uint16_t>(data,54) != 56 ||
        (flags & 0xff) != 0x2f || (flags & ~0xfffu) || (flags & 0x300) == 0x300 || (flags & 0xc00) == 0xc00) return Pal792UnsupportedProgram;
    const uint64_t off = At<uint64_t>(data,32);
    const uint16_t count = At<uint16_t>(data,56);
    if (!count || count > 128 || !Fits(off, uint64_t(count)*56, size)) return Pal792UnsupportedProgram;
    bool has_dynamic = false;
    uint64_t mapped_bytes = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto p = data + off + size_t(i)*56;
        const auto type = At<uint32_t>(p,0), perm = At<uint32_t>(p,4);
        const auto pos = At<uint64_t>(p,8), addr = At<uint64_t>(p,16);
        const auto file_size = At<uint64_t>(p,32), mem_size = At<uint64_t>(p,40);
        if (!Fits(pos, file_size, size)) return Pal792UnsupportedProgram;
        if (type == 3 || type == 7) return Pal792UnsupportedProgram;  // No dynamic interpreter or TLS allocator.
        if (type == 1 && file_size > mem_size) return Pal792UnsupportedProgram;
        if (type == 1 && mem_size) {
            if (!Fits(addr, mem_size, INT64_MAX) || addr < mapped_bytes ||
                !(perm & Read) || ((perm & Write) && (perm & Execute))) return Pal792UnsupportedProgram;
            mapped_bytes = addr + mem_size;
            image.segments.push_back({addr, mem_size, perm});
        }
        if (type != 2) continue;
        if (has_dynamic || file_size < 16 || file_size % 16) return Pal792UnsupportedProgram;
        has_dynamic = true;
        bool terminated = false;
        for (size_t j = 0; j < file_size; j += 16) {
            const auto tag = At<uint64_t>(data + pos,j), value = At<uint64_t>(data + pos,j+8);
            if (!tag) { terminated = true; break; }
            switch (tag) {
                case 4: case 5: case 6: case 7: case 8: case 9: case 10: case 11:
                case 0x6ffffef5: case DtRelaCount: break;
                default: return Pal792UnsupportedProgram;
            }
            if (!tags.emplace(tag, value).second) return Pal792UnsupportedProgram;
        }
        if (!terminated) return Pal792UnsupportedProgram;
    }
    if (!has_dynamic || !mapped_bytes) return Pal792UnsupportedProgram;
    if (mapped_bytes > max_mapped_bytes) return Pal792OutOfMemory;
    image.loaded.resize(static_cast<size_t>(mapped_bytes));
    for (unsigned i = 0; i < count; ++i) {
        const auto p = data + off + size_t(i)*56;
        if (At<uint32_t>(p,0) == 1 && At<uint64_t>(p,40))
            std::memcpy(image.loaded.data() + At<uint64_t>(p,16), data + At<uint64_t>(p,8),
                        static_cast<size_t>(At<uint64_t>(p,32)));
    }
    return Pal792Ok;
}

bool SectionSymbols(const uint8_t* data, size_t size, const Tags& tags, Image& image, Symbols& names,
                    std::vector<Symbol>& by_index) {
    const auto table = At<uint64_t>(data,40);
    const auto count = At<uint16_t>(data,60);
    if (!count || At<uint16_t>(data,58) != 64 || !Fits(table, uint64_t(count)*64, size)) return false;
    for (unsigned i = 0; i < count; ++i) {
        const auto sh = data + table + size_t(i)*64;
        if (At<uint32_t>(sh,4) != 11) continue;
        const auto pos = At<uint64_t>(sh,24), bytes = At<uint64_t>(sh,32), va = At<uint64_t>(sh,16);
        const auto link = At<uint32_t>(sh,40);
        if (!by_index.empty() || link >= count || !bytes || bytes % 24 || bytes / 24 > 65536 ||
            At<uint64_t>(sh,56) != 24 || !Fits(pos, bytes, size) || !Within(image, va, bytes, Read) ||
            !tags.count(6) || tags.at(6) != va || !tags.count(11) || tags.at(11) != 24) return false;
        const auto str = data + table + size_t(link)*64;
        const auto str_pos = At<uint64_t>(str,24), str_size = At<uint64_t>(str,32), str_va = At<uint64_t>(str,16);
        if (At<uint32_t>(str,4) != 3 || !Fits(str_pos, str_size, size) || !Within(image, str_va, str_size, Read) ||
            !tags.count(5) || tags.at(5) != str_va || !tags.count(10) || tags.at(10) != str_size) return false;
        // Use the mapped data identified by DT_SYMTAB/DT_STRTAB for symbol values and names.
        if (std::memcmp(data + pos, image.loaded.data()+va, static_cast<size_t>(bytes)) ||
            std::memcmp(data + str_pos, image.loaded.data()+str_va, static_cast<size_t>(str_size))) return false;
        const auto strings = reinterpret_cast<const char*>(data + str_pos);
        for (uint64_t index = 0; index < bytes; index += 24) {
            const auto entry = data + pos + index;
            const auto ix = At<uint32_t>(entry,0);
            const Symbol symbol{At<uint64_t>(entry,8), At<uint64_t>(entry,16), uint8_t(entry[4] & 15), At<uint16_t>(entry,6)};
            if (ix >= str_size) return false;
            const size_t available = static_cast<size_t>((std::min)(str_size - ix, uint64_t{NameLimit}));
            const size_t len = strnlen_s(strings + ix, available);
            if (len == available) return false;
            by_index.push_back(symbol);
            if (!len || !symbol.section || symbol.section >= count) continue;
            std::string name(strings + ix, len);
            if (!names.emplace(name, symbol).second) return false;
            if (symbol.type == 1 && symbol.size && Within(image, symbol.address, symbol.size, Read) &&
                !(name.size() >= 3 && name.compare(name.size()-3, 3, ".kd") == 0))
                image.globals.emplace(name, DataSymbol{symbol.address,symbol.size});
        }
    }
    return !by_index.empty();
}

bool ParseRelocations(const Tags& tags, const std::vector<Symbol>& symbols, Image& image) {
    const auto relative = tags.find(DtRelaCount);
    if (!tags.count(7) && !tags.count(8) && !tags.count(9)) return relative == tags.end();
    if (!tags.count(7) || !tags.count(8) || !tags.count(9) || tags.at(9) != 24) return false;
    const auto start = tags.at(7), bytes = tags.at(8);
    const uint64_t relative_count = relative == tags.end() ? 0 : relative->second;
    if (bytes % 24 || bytes/24 > 65536 || relative_count > bytes/24 || !Within(image, start, bytes, Read)) return false;
    std::unordered_set<uint64_t> sites;
    for (uint64_t i = 0; i < bytes; i += 24) {
        const auto entry = image.loaded.data() + start + i;
        const auto site = At<uint64_t>(entry,0), info = At<uint64_t>(entry,8);
        const auto addend = At<int64_t>(entry,16);
        const auto index = info >> 32;
        const auto type = static_cast<uint32_t>(info);
        if (site % 8 || !Within(image, site, 8, Write) || !sites.insert(site).second ||
            (i / 24 < relative_count && type != AmdgpuRelative64)) return false;
        uint64_t target;
        if (type == AmdgpuRelative64) {
            // B + A. ApplyRelocations adds the GPU load base separately for each device.
            if (index != 0 || addend < 0) return false;
            target = static_cast<uint64_t>(addend);
        } else if (type == AmdgpuAbs64) {
            if (index >= symbols.size()) return false;
            const auto& sym = symbols[static_cast<size_t>(index)];
            if (!sym.section || sym.section >= 0xff00 || sym.type != 1 || !Within(image, sym.address, 1, Read)) return false;
            if (addend < -static_cast<int64_t>(sym.address) || addend > static_cast<int64_t>(image.loaded.size() - sym.address)) return false;
            target = static_cast<uint64_t>(static_cast<int64_t>(sym.address) + addend);
        } else {
            return false;
        }
        if (!Within(image, target, 1, Read)) return false;
        image.relocations.push_back({site, target});
    }
    return true;
}

struct Data {
    amd_comgr_data_t handle{};
    ~Data() { if (handle.handle) amd_comgr_release_data(handle); }
};
struct Node {
    amd_comgr_metadata_node_t handle{};
    Node() = default;
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;
    ~Node() { if (handle.handle) amd_comgr_destroy_metadata(handle); }
    bool key(const char* k, Node& out) const { return amd_comgr_metadata_lookup(handle,k,&out.handle) == AMD_COMGR_STATUS_SUCCESS; }
    bool index(size_t i, Node& out) const { return amd_comgr_index_list_metadata(handle,i,&out.handle) == AMD_COMGR_STATUS_SUCCESS; }
    bool count(size_t& n) const { return amd_comgr_get_metadata_list_size(handle,&n) == AMD_COMGR_STATUS_SUCCESS; }
    bool text(const char* k, std::string& out) const {
        Node field; size_t size{};
        if (!key(k,field) || amd_comgr_get_metadata_string(field.handle,&size,nullptr) || !size || size > NameLimit) return false;
        out.resize(size);
        if (amd_comgr_get_metadata_string(field.handle,&size,out.data()) || out.back() != '\0') return false;
        out.pop_back(); return out.find('\0') == std::string::npos;
    }
    bool number(const char* k, uint32_t& out) const {
        std::string value;
        if (!text(k,value)) return false;
        const auto result = std::from_chars(value.data(), value.data()+value.size(), out);
        return result.ec == std::errc{} && result.ptr == value.data()+value.size();
    }
};

// Keep each missing ABI feature. An indirect function can require several independent services.
void Unavailable(std::string& reasons, const std::string& feature) {
    if (!reasons.empty()) reasons += ", ";
    reasons += feature;
}

bool ReadHiddenArg(const std::string& name, const ArgLayout& layout, Kernel& kernel, std::string& unavailable) {
    if (name == "hidden_none") return true;
    if (name == "hidden_hostcall_buffer") {
        if (layout.size != sizeof(uint64_t) || kernel.hostcall_arg_offset != UINT32_MAX) return false;
        kernel.hostcall_arg_offset = layout.offset;
        return true;
    }
    if (name == "hidden_heap_v1") {
        if (layout.size != sizeof(uint64_t) || kernel.heap_arg_offset != UINT32_MAX) return false;
        kernel.heap_arg_offset = layout.offset;
        return true;
    }
    if (name == "hidden_queue_ptr") {
        if (layout.size != sizeof(uint64_t) || kernel.queue_arg_offset != UINT32_MAX) return false;
        kernel.queue_arg_offset = layout.offset;
        return true;
    }
    if (name == "hidden_multigrid_sync_arg") {
        if (layout.size != sizeof(uint64_t) || kernel.grid_sync_arg_offset != UINT32_MAX) return false;
        kernel.grid_sync_arg_offset = layout.offset;
        return true;
    }
    if (name == "hidden_default_queue" || name == "hidden_completion_action") {
        if (layout.size != sizeof(uint64_t)) return false;
        kernel.hidden_args.push_back({layout.offset, HiddenKind::OrdinaryLaunchNull, 0});
        return true;
    }
    if (name == "hidden_grid_dims") {
        if (layout.size != sizeof(uint16_t)) return false;
        kernel.hidden_args.push_back({layout.offset, HiddenKind::Dimensions, 0});
        return true;
    }
    if (name == "hidden_dynamic_lds_size") {
        if (layout.size != sizeof(uint32_t)) return false;
        kernel.hidden_args.push_back({layout.offset, HiddenKind::DynamicLdsSize, 0});
        return true;
    }
    static constexpr struct { std::string_view prefix; HiddenKind kind; uint32_t size; } fields[] = {
        {"hidden_block_count_", HiddenKind::BlockCount, sizeof(uint32_t)},
        {"hidden_group_size_", HiddenKind::GroupSize, sizeof(uint16_t)},
        {"hidden_remainder_", HiddenKind::Remainder, sizeof(uint16_t)},
        {"hidden_global_offset_", HiddenKind::GlobalOffset, sizeof(uint64_t)},
    };
    for (const auto& field : fields) {
        if (name.size() != field.prefix.size() + 1 || name.compare(0,field.prefix.size(),field.prefix)) continue;
        const char axis = name.back();
        if (axis < 'x' || axis > 'z') continue;
        if (layout.size != field.size) return false;
        kernel.hidden_args.push_back({layout.offset, field.kind, static_cast<unsigned>(axis-'x')});
        return true;
    }
    Unavailable(unavailable, name);
    return true;
}

bool ReadKernel(const Node& row, const std::string& name, uint8_t abi, const Image& image, const Symbols& names,
                Kernel& kernel, std::string& unavailable) {
    uint32_t wave{}, align{}; std::string descriptor_name;
    if (!row.number(".wavefront_size",wave) || !row.number(".private_segment_fixed_size",kernel.private_bytes) ||
        !row.number(".group_segment_fixed_size",kernel.group_bytes) || !row.number(".kernarg_segment_size",kernel.arg_bytes) ||
        !row.number(".kernarg_segment_align",align) || !align || (align & (align-1)) ||
        !row.number(".max_flat_workgroup_size",kernel.max_group) || !kernel.max_group || !row.text(".symbol",descriptor_name)) return false;
    auto kd = names.find(descriptor_name), entry = names.find(name);
    if (kd == names.end() || entry == names.end()) return false;
    const auto address = kd->second.address, code = entry->second.address;
    if (kd->second.type != 1 || kd->second.size != 64 || address % 64 || !Within(image,address,64,Read) ||
        entry->second.type != 2 || code % 256 || !Within(image,code,(std::max)(entry->second.size,uint64_t{4}),Execute)) return false;
    kernel.descriptor_va = address;
    std::copy_n(image.loaded.data()+address,64,kernel.descriptor.begin());
    const auto raw = kernel.descriptor.data();
    // Tensile and MIOpen assembly can omit .amdhsa_kernarg_size even in a V6
    // ELF. ROCclr sizes the dispatch buffer from the note. Check every argument
    // against that extent below, and keep the descriptor check for preloads.
    const auto descriptor_args = At<uint32_t>(raw,8);
    const bool note_sized = descriptor_args == 0 && (abi == HsaV4 || At<uint16_t>(raw,58) == 0);
    if (At<uint32_t>(raw,0) != kernel.group_bytes || At<uint32_t>(raw,4) != kernel.private_bytes ||
        (descriptor_args != kernel.arg_bytes && !note_sized) ||
        At<int64_t>(raw,16) != static_cast<int64_t>(code)-static_cast<int64_t>(address)) return false;
    if (wave != 64 || kernel.max_group > 1024 || kernel.group_bytes > 65536 || align > 64 || kernel.arg_bytes > 16384)
        Unavailable(unavailable, "unsupported dispatch limits");
    const auto flags = At<uint16_t>(raw,56);
    constexpr uint16_t flat_scratch_init = 1u << 5, dynamic_stack = 1u << 11;
    kernel.dynamic_stack = (flags & dynamic_stack) != 0;
    std::string metadata_stack;
    if (row.text(".uses_dynamic_stack", metadata_stack)) {
        const bool yes = metadata_stack == "true" || metadata_stack == "1";
        const bool no = metadata_stack == "false" || metadata_stack == "0";
        if ((!yes && !no) || yes != kernel.dynamic_stack) return false;
    }
    if (kernel.private_bytes || kernel.dynamic_stack) {
        const uint32_t rsrc1 = At<uint32_t>(raw,48), rsrc2 = At<uint32_t>(raw,52);
        const uint32_t allocated_vgprs = ((rsrc1 & 0x3fu) + 1u) * 4u;
        if (!(At<uint16_t>(raw,56) & 1u) || !(rsrc2 & 1u) ||
            !row.number(".vgpr_count",kernel.scratch_vgprs) || !kernel.scratch_vgprs ||
            kernel.scratch_vgprs > allocated_vgprs || kernel.private_bytes > pal792_scratch::max_lane_bytes)
            Unavailable(unavailable, "unsupported private segment descriptor");
    }
    if ((flags & flat_scratch_init) && !(kernel.private_bytes || kernel.dynamic_stack))
        Unavailable(unavailable, "flat scratch init without a private segment");
    kernel.queue_sgpr = (flags & (1u << 2)) != 0;
    if (flags & (1u << 4)) {
        kernel.dispatch_id_offset = (kernel.arg_bytes + 7u) & ~7u;
        kernel.original_entry_va = code;
    }
    if (flags & ~uint16_t{0x3f | dynamic_stack}) Unavailable(unavailable, "additional initial SGPRs");
    if (abi >= HsaV5 && At<uint16_t>(raw,58)) Unavailable(unavailable, "kernarg preload");
    Node args;
    if (row.key(".args",args)) {
        size_t count{}; uint32_t end = 0; bool hidden = false;
        if (!args.count(count) || count > 512) return false;
        for (size_t i=0; i<count; ++i) {
            Node arg; ArgLayout layout; std::string kind;
            if (!args.index(i,arg) || !arg.number(".offset",layout.offset) || !arg.number(".size",layout.size) ||
                !layout.size || layout.offset < end || !Fits(layout.offset, layout.size, kernel.arg_bytes) ||
                !arg.text(".value_kind",kind)) return false;
            end = layout.offset + layout.size;
            if (kind.compare(0,7,"hidden_") == 0) {
                hidden = true;
                if (!ReadHiddenArg(kind,layout,kernel,unavailable)) return false;
                continue;
            }
            if (hidden) return false;
            layout.buffer = kind == "global_buffer";
            if ((layout.buffer && layout.size != 8) || (!layout.buffer && kind != "by_value")) Unavailable(unavailable, kind);
            kernel.args.push_back(layout);
        }
    }
    if (name == embedding || name == scale || name == add) {
        kernel.operation = name == embedding ? Operation::Embedding : (name == scale ? Operation::Scale : Operation::Add);
        const std::vector<uint32_t> widths = name == embedding ? std::vector<uint32_t>{8,8,8,8,4,4,4,8}
                                         : name == scale ? std::vector<uint32_t>{8,8,4} : std::vector<uint32_t>{8,8,8};
        const unsigned mask = name == embedding ? 0x87u : (name == scale ? 1u : 3u);
        if (kernel.args.size() != widths.size()) return false;
        for (size_t i=0; i<widths.size(); ++i)
            if (kernel.args[i].size != widths[i] || kernel.args[i].buffer != bool(mask & (1u << i))) return false;
    }
    return true;
}
// The 26.Q1 gfx9 PAL writes zero to the dispatch-ID SGPRs. Restore their value
// from this packet's launch-private kernarg trailer before entering its original code.
// V4/V5/V6 kernel descriptors assign pairs densely, in the same order as the bits below.
bool AddDispatchIdEntry(Image& image, Kernel& kernel, uint64_t max_mapped_bytes) {
    const auto original_flags = At<uint16_t>(kernel.descriptor.data(), 56);
    const uint32_t kernarg = ((original_flags & 1) ? 4u : 0u) +
                             ((original_flags & 2) ? 2u : 0u) + ((original_flags & 4) ? 2u : 0u);
    const uint32_t id = kernarg + ((original_flags & 8) ? 2u : 0u);
    if (!(original_flags & 8)) {
        // No incoming kernarg pointer: ask PAL to put it in the original ID pair. The
        // number of input registers and all subsequent system and user SGPRs stay equal.
        const uint16_t flags = (original_flags & ~uint16_t{16}) | 8u;
        std::memcpy(kernel.descriptor.data() + 56, &flags, sizeof(flags));
    }
    if (image.loaded.size() > INT64_MAX - 527) return false;
    const uint64_t descriptor = (image.loaded.size() + 255u) & ~uint64_t{255};
    constexpr int64_t entry_delta = 256;  // The GPU entry must be 256-byte aligned.
    const uint64_t entry = descriptor + entry_delta;
    const int64_t branch = (static_cast<int64_t>(kernel.original_entry_va) - static_cast<int64_t>(entry + 16)) / 4;
    const uint32_t offset = kernel.dispatch_id_offset;
    std::vector<uint32_t> words;
    auto load_pair = [&](uint32_t dest, uint32_t arg_offset) {
        // gfx906 s_load_dwordx2 s[dest:dest+1], s[kernarg:kernarg+1], byte_offset.
        words.push_back(0xc0060000u | (dest << 6) | (kernarg / 2));
        words.push_back(arg_offset);
    };
    const bool near = INT16_MIN <= branch && branch <= INT16_MAX;
    if (!near) {
        // User SGPRs and initial workgroup state occupy at most s0-s19 on gfx906.
        // Leave room for the temporary pair plus the special registers above user SGPRs.
        uint32_t rsrc1 = At<uint32_t>(kernel.descriptor.data(),48);
        if (((rsrc1 >> 6) & 15u) < 4u) {
            rsrc1 = (rsrc1 & ~(15u << 6)) | (4u << 6);
            std::memcpy(kernel.descriptor.data() + 48, &rsrc1, sizeof(rsrc1));
        }
        load_pair(24, offset + 8);  // Read the original entry before overwriting an aliased base.
    }
    load_pair(id, offset);
    words.push_back(0xbf8cc07fu);     // s_waitcnt lgkmcnt(0)
    if (near) words.push_back(0xbf820000u | static_cast<uint16_t>(branch));  // s_branch (dwords from next PC)
    else words.push_back(0xbe801d18u); // s_setpc_b64 s[24:25]
    const auto bytes = words.size() * sizeof(uint32_t);
    if (!Fits(entry, bytes, max_mapped_bytes)) return false;
    image.loaded.resize(static_cast<size_t>(entry + bytes));
    std::memcpy(kernel.descriptor.data() + 16, &entry_delta, sizeof(entry_delta));
    std::memcpy(image.loaded.data() + descriptor, kernel.descriptor.data(), kernel.descriptor.size());
    std::memcpy(image.loaded.data() + entry, words.data(), bytes);
    kernel.descriptor_va = descriptor;
    return true;
}
} // namespace

int LoadHsaImage(const void* raw, size_t bytes, Image& out, uint64_t max_mapped_bytes) {
    if (!raw || bytes < 64 || bytes > PTRDIFF_MAX) return Pal792BadArgument;
    const auto data = static_cast<const uint8_t*>(raw);
    Image image;
    max_mapped_bytes = (std::min)(max_mapped_bytes, static_cast<uint64_t>(image.loaded.max_size()));
    Tags tags; Symbols symbols; std::vector<Symbol> by_index;
    const int load_status = LoadSegments(data,bytes,image,tags,max_mapped_bytes);
    if (load_status != Pal792Ok) return load_status;
    if (!SectionSymbols(data,bytes,tags,image,symbols,by_index) ||
        !ParseRelocations(tags,by_index,image)) return Pal792UnsupportedProgram;
    Data object; Node root,kernels; size_t count{};
    if (amd_comgr_create_data(AMD_COMGR_DATA_KIND_EXECUTABLE,&object.handle) ||
        amd_comgr_set_data(object.handle,bytes,static_cast<const char*>(raw)) ||
        amd_comgr_get_data_metadata(object.handle,&root.handle) || !root.key("amdhsa.kernels",kernels) ||
        !kernels.count(count) || count > 8192) return Pal792UnsupportedProgram;
    for (size_t i=0; i<count; ++i) {
        Node row; std::string name,reason; Kernel kernel;
        if (!kernels.index(i,row) || !row.text(".name",name) || name.empty() || image.kernels.count(name) ||
            image.unsupported.count(name) || !ReadKernel(row,name,data[8],image,symbols,kernel,reason)) return Pal792UnsupportedProgram;
        if (reason.empty()) image.kernels.emplace(std::move(name),std::move(kernel));
        else image.unsupported.emplace(std::move(name),std::move(reason));
    }
    // All entries above were checked against the original executable segments first.
    for (auto& item : image.kernels)
        if (item.second.dispatch_id_offset != UINT32_MAX && !AddDispatchIdEntry(image, item.second,max_mapped_bytes))
            return Pal792OutOfMemory;
    out = std::move(image);
    return Pal792Ok;
}
bool ApplyRelocations(Image& image, uint64_t base) {
    for (const auto& reloc : image.relocations) {
        if (reloc.target > UINT64_MAX - base || !Within(image,reloc.site,8,Write)) return false;
        const uint64_t address = base + reloc.target;
        std::memcpy(image.loaded.data()+reloc.site,&address,sizeof(address));
    }
    return true;
}
bool WriteHiddenArguments(const Kernel& kernel, const Pal792LaunchGeometry& geometry,
                          uint8_t* arguments, std::size_t bytes) {
    if (kernel.arg_bytes > bytes || (kernel.arg_bytes && !arguments) ||
        !geometry.dimensions || geometry.dimensions > 3) return false;
    if (kernel.grid_sync_arg_offset != UINT32_MAX) {
        if (!Fits(kernel.grid_sync_arg_offset, sizeof(uint64_t), kernel.arg_bytes)) return false;
        std::memset(arguments + kernel.grid_sync_arg_offset, 0, sizeof(uint64_t));
    }
    for (const auto& arg : kernel.hidden_args) {
        if (arg.axis >= 3) return false;
        const uint32_t grid = geometry.grid[arg.axis];
        const uint16_t block = geometry.block[arg.axis];
        if (!grid || !block) return false;
        // All gfx906 kernarg scalars are little-endian. Offsets can be unaligned.
        auto store = [&](const auto value) {
            if (!Fits(arg.offset,sizeof(value),kernel.arg_bytes)) return false;
            std::memcpy(arguments+arg.offset,&value,sizeof(value));
            return true;
        };
        switch (arg.kind) {
        case HiddenKind::BlockCount: if (!store(grid/block)) return false; break;
        case HiddenKind::GroupSize: if (!store(block)) return false; break;
        case HiddenKind::Remainder: if (!store(static_cast<uint16_t>(grid%block))) return false; break;
        case HiddenKind::GlobalOffset: if (!store(uint64_t{0})) return false; break;
        case HiddenKind::Dimensions: if (!store(static_cast<uint16_t>(geometry.dimensions))) return false; break;
        case HiddenKind::OrdinaryLaunchNull: if (!store(uint64_t{0})) return false; break;
        case HiddenKind::DynamicLdsSize: if (!store(geometry.dynamic_lds_bytes)) return false; break;
        }
    }
    return true;
}
int Resolve(const Image& image, const char* name, Kernel& kernel) {
    if (!name || strnlen_s(name,NameLimit) == NameLimit) return Pal792BadArgument;
    auto it = image.kernels.find(name);
    if (it == image.kernels.end()) return image.unsupported.count(name) ? Pal792UnsupportedKernel : Pal792UnknownKernel;
    kernel = it->second;
    return Pal792Ok;
}
} // namespace qwen_module
