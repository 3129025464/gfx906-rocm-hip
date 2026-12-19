#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

struct Pal792LaunchGeometry;

namespace qwen_module {
enum class Operation { Generic, Embedding, Scale, Add };
struct ArgLayout { uint32_t offset{}, size{}; bool buffer{}; };
enum class HiddenKind { BlockCount, GroupSize, Remainder, GlobalOffset, Dimensions, OrdinaryLaunchNull, DynamicLdsSize };
struct HiddenArg { uint32_t offset; HiddenKind kind; unsigned axis; };
struct Kernel {
    Operation operation = Operation::Generic;
    uint64_t descriptor_va{};
    bool dynamic_stack{}, queue_sgpr{};
    uint32_t queue_arg_offset = UINT32_MAX;
    uint32_t heap_arg_offset = UINT32_MAX;
    uint32_t hostcall_arg_offset = UINT32_MAX;
    uint32_t grid_sync_arg_offset = UINT32_MAX;
    uint32_t dispatch_id_offset = UINT32_MAX;  // Provider trailer after the complete kernarg segment.
    uint64_t original_entry_va{};
    uint32_t arg_bytes{}, max_group{}, group_bytes{}, private_bytes{}, scratch_vgprs{};
    std::array<uint8_t,64> descriptor{};
    std::vector<ArgLayout> args;
    std::vector<HiddenArg> hidden_args;
};
struct Segment { uint64_t start, size; uint32_t flags; };
struct Relocation { uint64_t site, target; };
struct DataSymbol { uint64_t address, size; };
struct Image {
    std::vector<uint8_t> loaded;
    std::vector<Segment> segments;
    std::vector<Relocation> relocations;
    std::unordered_map<std::string, Kernel> kernels;
    std::unordered_map<std::string, std::string> unsupported;
    std::unordered_map<std::string, DataSymbol> globals;
};
int LoadHsaImage(const void* hsaco, size_t bytes, Image& image, uint64_t max_mapped_bytes);
bool ApplyRelocations(Image& image, uint64_t gpu_base);
int Resolve(const Image& image, const char* name, Kernel& kernel);
bool WriteHiddenArguments(const Kernel& kernel, const Pal792LaunchGeometry& geometry,
                          uint8_t* arguments, std::size_t bytes);
}
