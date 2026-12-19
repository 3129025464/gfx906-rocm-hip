#include "Win32ImageDescriptors.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <vector>

namespace Pal792Clr::Official {
namespace {
using Microsoft::WRL::ComPtr;
struct Failure { cl_int status; };
void check(VkResult status, cl_int fallback = CL_OUT_OF_RESOURCES) {
  if (status == VK_SUCCESS) return;
  if (status == VK_ERROR_DEVICE_LOST) throw Failure{CL_DEVICE_NOT_AVAILABLE};
  if (status == VK_ERROR_OUT_OF_HOST_MEMORY) throw Failure{CL_OUT_OF_HOST_MEMORY};
  if (status == VK_ERROR_OUT_OF_DEVICE_MEMORY) throw Failure{CL_MEM_OBJECT_ALLOCATION_FAILURE};
  if (status == VK_ERROR_INVALID_EXTERNAL_HANDLE) throw Failure{CL_INVALID_MEM_OBJECT};
  if (status == VK_ERROR_FORMAT_NOT_SUPPORTED || status == VK_ERROR_FEATURE_NOT_PRESENT ||
      status == VK_ERROR_EXTENSION_NOT_PRESENT || status == VK_ERROR_INCOMPATIBLE_DRIVER)
    throw Failure{CL_INVALID_OPERATION};
  throw Failure{fallback};
}
template<class T, class U> T entry(U p) {
  if (!p) throw Failure{CL_INVALID_OPERATION};
  T fn;
  static_assert(sizeof(fn) == sizeof(p));
  std::memcpy(&fn, &p, sizeof(fn));
  return fn;
}
bool contains(const std::vector<VkExtensionProperties>& extensions, const char* name) {
  return std::any_of(extensions.begin(), extensions.end(),
                     [name](const auto& ext) { return !std::strcmp(ext.extensionName, name); });
}
void checkD3D(HRESULT hr, cl_int fallback) {
  if (SUCCEEDED(hr)) return;
  if (hr == E_OUTOFMEMORY) throw Failure{CL_MEM_OBJECT_ALLOCATION_FAILURE};
  if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG)
    throw Failure{CL_DEVICE_NOT_AVAILABLE};
  throw Failure{fallback};
}
VkImageUsageFlags resourceUsage(LUID luid, HANDLE handle, unsigned width, unsigned height, unsigned levels) {
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12Resource> texture;
  checkD3D(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), CL_DEVICE_NOT_AVAILABLE);
  checkD3D(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)), CL_DEVICE_NOT_AVAILABLE);
  checkD3D(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), CL_DEVICE_NOT_AVAILABLE);
  checkD3D(device->OpenSharedHandle(handle, IID_PPV_ARGS(&texture)), CL_INVALID_MEM_OBJECT);
  const auto info = texture->GetDesc();
  if (info.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || info.Format != DXGI_FORMAT_R32_UINT ||
      info.SampleDesc.Count != 1 || info.DepthOrArraySize != 1) throw Failure{CL_INVALID_OPERATION};
  if (info.Width != width || info.Height != height || info.MipLevels != levels) throw Failure{CL_INVALID_IMAGE_SIZE};
  VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if (!(info.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
  if (info.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
  if (!(usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT))) throw Failure{CL_INVALID_OPERATION};
  return usage;
}
// Vulkan's opaque capture address has no generic GPU-VA interpretation. The
// device-address-binding report identifies the address and size for the exact
// VkDeviceMemory handle. This messenger is private to one resource's import.
struct BindingReport {
  struct Binding { uint64_t object, address, bytes; };
  std::array<Binding, 16> observed{};
  size_t count{};
  bool overflow{};
  std::mutex lock;

  uint64_t get(VkDeviceMemory memory, VkDeviceSize bytes) {
    uint64_t handle;
    static_assert(sizeof(handle) == sizeof(memory));
    std::memcpy(&handle, &memory, sizeof(handle));
    const std::lock_guard guard(lock);
    uint64_t found = 0;
    if (overflow) throw Failure{CL_INVALID_OPERATION};
    for (size_t i = 0; i < count; ++i) {
      const auto& b = observed[i];
      if (b.object != handle || b.bytes < bytes) continue;
      if (found && found != b.address) throw Failure{CL_INVALID_OPERATION};
      found = b.address;
    }
    if (!found) throw Failure{CL_INVALID_OPERATION};
    return found;
  }
  static VKAPI_ATTR VkBool32 VKAPI_CALL callback(VkDebugUtilsMessageSeverityFlagBitsEXT,
      VkDebugUtilsMessageTypeFlagsEXT type, const VkDebugUtilsMessengerCallbackDataEXT* data, void* userdata) {
    if (!(type & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) || !data) return VK_FALSE;
    auto& self = *static_cast<BindingReport*>(userdata);
    for (auto* link = static_cast<const VkBaseInStructure*>(data->pNext); link; link = link->pNext) {
      if (link->sType != VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT) continue;
      auto& event = *reinterpret_cast<const VkDeviceAddressBindingCallbackDataEXT*>(link);
      if (event.bindingType != VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT ||
          (event.flags & VK_DEVICE_ADDRESS_BINDING_INTERNAL_OBJECT_BIT_EXT)) continue;
      const std::lock_guard guard(self.lock);
      for (uint32_t i = 0; i < data->objectCount; ++i) {
        if (data->pObjects[i].objectType != VK_OBJECT_TYPE_DEVICE_MEMORY) continue;
        if (self.count == self.observed.size()) { self.overflow = true; continue; }
        self.observed[self.count++] = {data->pObjects[i].objectHandle, event.baseAddress, event.size};
      }
    }
    return VK_FALSE;
  }
};
}

struct Win32ImageDescriptors::State {
  HMODULE loader{};
  VkInstance instance{};
  VkDevice device{};
  VkImage image{};
  VkDeviceMemory memory{};
  VkDebugUtilsMessengerEXT messenger{};
  PFN_vkGetInstanceProcAddr instanceProc{};
  PFN_vkGetDeviceProcAddr deviceProc{};
  PFN_vkDestroyInstance destroyInstance{};
  PFN_vkDestroyDevice destroyDevice{};
  PFN_vkDestroyImage destroyImage{};
  PFN_vkFreeMemory freeMemory{};
  PFN_vkCreateImageView createView{};
  PFN_vkDestroyImageView destroyView{};
  PFN_vkGetDescriptorEXT getDescriptor{};
  PFN_vkDestroyDebugUtilsMessengerEXT destroyMessenger{};
  BindingReport report;
  uint64_t base{}, allocationSize{};
  unsigned levels{};
  VkImageUsageFlags usage{};
  struct View {
    unsigned first, count;
    bool storage;
    VkImageView view;
    std::array<uint32_t,8> words;
  };
  std::vector<View> views;
  std::mutex viewLock;

  template<class T> T inst(const char* name) { return entry<T>(instanceProc(instance, name)); }
  template<class T> T dev(const char* name) { return entry<T>(deviceProc(device, name)); }
  ~State() {
    for (const auto& v : views) destroyView(device, v.view, nullptr);
    if (image) destroyImage(device, image, nullptr);
    if (memory) freeMemory(device, memory, nullptr);
    if (messenger) destroyMessenger(instance, messenger, nullptr);
    if (device) destroyDevice(device, nullptr);
    if (instance) destroyInstance(instance, nullptr);
    if (loader) FreeLibrary(loader);
  }

  void init(LUID luid, HANDLE handle, unsigned width, unsigned height, unsigned mipLevels) {
    levels = mipLevels;
    usage = resourceUsage(luid, handle, width, height, levels);
    loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loader) throw Failure{CL_INVALID_OPERATION};
    instanceProc = entry<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_3;
    const char* debug = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app; ic.enabledExtensionCount = 1; ic.ppEnabledExtensionNames = &debug;
    check(inst<PFN_vkCreateInstance>("vkCreateInstance")(&ic, nullptr, &instance));
    destroyInstance = inst<PFN_vkDestroyInstance>("vkDestroyInstance");
    deviceProc = inst<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
    auto enumerate = inst<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices");
    auto properties = inst<PFN_vkGetPhysicalDeviceProperties2>("vkGetPhysicalDeviceProperties2");
    uint32_t n = 0;
    check(enumerate(instance, &n, nullptr)); if (!n) throw Failure{CL_DEVICE_NOT_AVAILABLE};
    std::vector<VkPhysicalDevice> devices(n); check(enumerate(instance, &n, devices.data())); devices.resize(n);
    VkPhysicalDevice physical{};
    for (auto candidate : devices) {
      VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; props.pNext = &id;
      properties(candidate, &props);
      if (!id.deviceLUIDValid || std::memcmp(id.deviceLUID, &luid, sizeof(luid)) || props.properties.vendorID != 0x1002) continue;
      if (physical) throw Failure{CL_DEVICE_NOT_AVAILABLE};
      physical = candidate;
    }
    if (!physical) throw Failure{CL_DEVICE_NOT_AVAILABLE};
    static constexpr const char* required[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
      VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME};
    auto ext = inst<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
    n = 0; check(ext(physical, nullptr, &n, nullptr));
    std::vector<VkExtensionProperties> extensions(n); check(ext(physical, nullptr, &n, extensions.data())); extensions.resize(n);
    for (const auto* name : required) if (!contains(extensions, name)) throw Failure{CL_INVALID_OPERATION};
    VkPhysicalDeviceDescriptorBufferPropertiesEXT sizes{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; props.pNext = &sizes; properties(physical, &props);
    if (((usage & VK_IMAGE_USAGE_SAMPLED_BIT) && sizes.sampledImageDescriptorSize != 32) ||
        ((usage & VK_IMAGE_USAGE_STORAGE_BIT) && sizes.storageImageDescriptorSize != 32)) throw Failure{CL_INVALID_OPERATION};

    VkPhysicalDeviceBufferDeviceAddressFeatures bda{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceDescriptorBufferFeaturesEXT db{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
    VkPhysicalDeviceAddressBindingReportFeaturesEXT br{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; features.pNext=&bda; bda.pNext=&db; db.pNext=&br;
    inst<PFN_vkGetPhysicalDeviceFeatures2>("vkGetPhysicalDeviceFeatures2")(physical,&features);
    if (!bda.bufferDeviceAddress || !db.descriptorBuffer || !br.reportAddressBinding) throw Failure{CL_INVALID_OPERATION};
    bda.bufferDeviceAddressCaptureReplay = bda.bufferDeviceAddressMultiDevice = VK_FALSE;
    db.descriptorBufferCaptureReplay = db.descriptorBufferImageLayoutIgnored = db.descriptorBufferPushDescriptors = VK_FALSE;
    auto queues = inst<PFN_vkGetPhysicalDeviceQueueFamilyProperties>("vkGetPhysicalDeviceQueueFamilyProperties");
    n = 0; queues(physical, &n, nullptr); std::vector<VkQueueFamilyProperties> families(n); queues(physical, &n, families.data());
    uint32_t family = 0; while (family < n && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    if (family == n) throw Failure{CL_DEVICE_NOT_AVAILABLE};
    const float priority=1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qi.queueFamilyIndex=family; qi.queueCount=1; qi.pQueuePriorities=&priority;
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dc.pNext=&bda; dc.pQueueCreateInfos=&qi; dc.queueCreateInfoCount=1;
    dc.ppEnabledExtensionNames=required; dc.enabledExtensionCount=static_cast<uint32_t>(std::size(required));
    check(inst<PFN_vkCreateDevice>("vkCreateDevice")(physical,&dc,nullptr,&device));
    destroyDevice=dev<PFN_vkDestroyDevice>("vkDestroyDevice");
    destroyImage=dev<PFN_vkDestroyImage>("vkDestroyImage");
    freeMemory=dev<PFN_vkFreeMemory>("vkFreeMemory");
    createView=dev<PFN_vkCreateImageView>("vkCreateImageView");
    destroyView=dev<PFN_vkDestroyImageView>("vkDestroyImageView");
    getDescriptor=dev<PFN_vkGetDescriptorEXT>("vkGetDescriptorEXT");

    VkPhysicalDeviceExternalImageFormatInfo ei{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    ei.handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    VkPhysicalDeviceImageFormatInfo2 fi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
    fi.pNext=&ei; fi.format=VK_FORMAT_R32_UINT; fi.type=VK_IMAGE_TYPE_2D; fi.tiling=VK_IMAGE_TILING_OPTIMAL; fi.usage=usage;
    VkExternalImageFormatProperties ef{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 fp{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2}; fp.pNext=&ef;
    check(inst<PFN_vkGetPhysicalDeviceImageFormatProperties2>("vkGetPhysicalDeviceImageFormatProperties2")(physical,&fi,&fp));
    if (!(ef.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) throw Failure{CL_INVALID_OPERATION};
    VkExternalMemoryImageCreateInfo em{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO}; em.handleTypes=ei.handleType;
    VkImageCreateInfo im{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; im.pNext=&em; im.imageType=VK_IMAGE_TYPE_2D; im.format=fi.format;
    im.extent={width,height,1}; im.mipLevels=levels; im.arrayLayers=1; im.samples=VK_SAMPLE_COUNT_1_BIT; im.tiling=fi.tiling; im.usage=usage;
    im.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
    check(dev<PFN_vkCreateImage>("vkCreateImage")(device,&im,nullptr,&image));
    VkMemoryRequirements req{}; dev<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(device,image,&req);
    VkMemoryWin32HandlePropertiesKHR mp{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    check(dev<PFN_vkGetMemoryWin32HandlePropertiesKHR>("vkGetMemoryWin32HandlePropertiesKHR")(device,ei.handleType,handle,&mp));
    auto mask=req.memoryTypeBits & mp.memoryTypeBits; if (!mask) throw Failure{CL_INVALID_MEM_OBJECT};
    uint32_t type=0; while (!(mask & (1u << type))) ++type;

    destroyMessenger=inst<PFN_vkDestroyDebugUtilsMessengerEXT>("vkDestroyDebugUtilsMessengerEXT");
    VkDebugUtilsMessengerCreateInfoEXT msg{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    msg.messageSeverity=VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT; msg.messageType=VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT;
    msg.pfnUserCallback=BindingReport::callback; msg.pUserData=&report;
    check(inst<PFN_vkCreateDebugUtilsMessengerEXT>("vkCreateDebugUtilsMessengerEXT")(instance,&msg,nullptr,&messenger));
    VkImportMemoryWin32HandleInfoKHR in{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR}; in.handleType=ei.handleType; in.handle=handle;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO}; dedicated.image=image; dedicated.pNext=&in;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; alloc.pNext=&dedicated; alloc.allocationSize=req.size; alloc.memoryTypeIndex=type;
    check(dev<PFN_vkAllocateMemory>("vkAllocateMemory")(device,&alloc,nullptr,&memory));
    check(dev<PFN_vkBindImageMemory>("vkBindImageMemory")(device,image,memory,0));
    base=report.get(memory,req.size); allocationSize=req.size;
    destroyMessenger(instance,messenger,nullptr); messenger=VK_NULL_HANDLE;
  }

  cl_int describe(unsigned first, unsigned count, bool storage, uint32_t out[8]) {
    if (!out || !count || first >= levels || count > levels-first) return CL_INVALID_VALUE;
    if (!(usage & (storage ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT))) return CL_INVALID_OPERATION;
    const std::lock_guard guard(viewLock);
    const auto match = std::find_if(views.begin(),views.end(),[&](const View& v){
      return v.first==first && v.count==count && v.storage==storage;
    });
    if (match!=views.end()) {std::memcpy(out,match->words.data(),sizeof(match->words)); return CL_SUCCESS;}
    views.reserve(views.size()+1); // Reserve before allocating the native view.
    View v{first,count,storage,VK_NULL_HANDLE,{}};
    VkImageViewCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; ci.image=image; ci.viewType=VK_IMAGE_VIEW_TYPE_2D;
    ci.format=VK_FORMAT_R32_UINT; ci.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,first,count,0,1};
    check(createView(device,&ci,nullptr,&v.view));
    VkDescriptorImageInfo ii{}; ii.imageView=v.view; ii.imageLayout=VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorGetInfoEXT get{VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT}; get.type=storage?VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    if (storage) get.data.pStorageImage=&ii; else get.data.pSampledImage=&ii;
    getDescriptor(device,&get,sizeof(v.words),v.words.data());
    // GFX9 image SRDs encode BASE_ADDRESS[47:8] in word 0 and the low 8 bits
    // of word 1. Reject a descriptor that cannot be tied to this allocation.
    const uint64_t target=(static_cast<uint64_t>(v.words[1]&0xffu)<<40)|(static_cast<uint64_t>(v.words[0])<<8);
    if(target<base || target-base>=allocationSize){destroyView(device,v.view,nullptr);return CL_INVALID_OPERATION;}
    views.push_back(v); std::memcpy(out,v.words.data(),sizeof(v.words));
    return CL_SUCCESS;
  }
};

Win32ImageDescriptors::Win32ImageDescriptors(std::unique_ptr<State> state) : state_(std::move(state)) {}
Win32ImageDescriptors::~Win32ImageDescriptors() = default;
uint64_t Win32ImageDescriptors::address() const { return state_->base; }

cl_int Win32ImageDescriptors::Open(uint32_t low, int32_t high, void* handle, unsigned width,
                                  unsigned height, unsigned levels, std::shared_ptr<Win32ImageDescriptors>& out) try {
  if (!handle || handle==INVALID_HANDLE_VALUE) return CL_INVALID_MEM_OBJECT;
  if (!width || !height || !levels) return CL_INVALID_IMAGE_SIZE;
  auto state=std::make_unique<State>(); state->init(LUID{low,high},handle,width,height,levels);
  out.reset(new Win32ImageDescriptors(std::move(state))); return CL_SUCCESS;
} catch (const Failure& e) {return e.status;} catch (const std::bad_alloc&) {return CL_OUT_OF_HOST_MEMORY;}

cl_int Win32ImageDescriptors::describe(unsigned first, unsigned count, bool storage, uint32_t out[8]) try {
  return state_->describe(first,count,storage,out);
} catch (const Failure& e) {return e.status;} catch (const std::bad_alloc&) {return CL_OUT_OF_HOST_MEMORY;}
}

