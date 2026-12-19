#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum Pal792Status {
    Pal792Ok, Pal792BadArgument, Pal792DriverUnavailable, Pal792OutOfMemory,
    Pal792PlatformFailure, Pal792OperationFailed, Pal792CompletionUnknown,
    Pal792BadDevice, Pal792BadHandle, Pal792AlreadyOpen
};

typedef uint64_t Pal792Session;
typedef uint64_t Pal792Buffer;

typedef struct Pal792DeviceInfo {
    uint32_t vendor_id, device_id, revision_id, gfx_stepping;
    uint32_t luid_low, luid_high;
    uint64_t cpu_visible_local_bytes, invisible_local_bytes;
} Pal792DeviceInfo;

typedef struct Pal792ResourceApi {
    int (*open)(Pal792Session* session, uint32_t* count);
    int (*describe)(Pal792Session session, uint32_t ordinal, Pal792DeviceInfo* device);
    int (*allocate)(Pal792Session session, uint32_t ordinal, uint64_t bytes,
                    Pal792Buffer* buffer, uint64_t* gpu_address);
    int (*write)(Pal792Session session, Pal792Buffer buffer, uint64_t offset, const void* data, uint64_t bytes);
    int (*read)(Pal792Session session, Pal792Buffer buffer, uint64_t offset, void* data, uint64_t bytes);
    /* The verified gfx906 test kernel transforms the first 1..256 floats of two same-device buffers. */
    int (*affine)(Pal792Session session, Pal792Buffer input, Pal792Buffer output, uint32_t elements);
    int (*release)(Pal792Session session, Pal792Buffer buffer);
    /* Closing releases remaining buffers before queues, both devices, and the platform. */
    int (*close)(Pal792Session session);
} Pal792ResourceApi;

// Internal to the linked PAL and ROCclr objects. The public v1 table and its output size stay fixed.
typedef struct Pal792ComputeProperties {
    uint32_t available_cus;
    uint32_t max_engine_clock_mhz;
} Pal792ComputeProperties;
int strataPal792QueryComputeProperties(Pal792Session session, uint32_t ordinal, Pal792ComputeProperties* out);

// Internal device-buffer copy. Unavailable peer mappings permit a staged fallback before either buffer is touched.
int strataPal792CopyDeviceBuffers(Pal792Session session, Pal792Buffer source, uint64_t source_offset,
                                  Pal792Buffer destination, uint64_t destination_offset, uint64_t bytes);

typedef int (*Pal792GetResources)(uint32_t version, uint32_t table_bytes, Pal792ResourceApi* api);
#if defined(STRATA_PAL792_PERSISTENT_RESOURCES) && defined(_WIN32)
__declspec(dllexport)
#endif
int strataPal792GetResourceInterface(uint32_t version, uint32_t table_bytes, Pal792ResourceApi* api);
#ifdef __cplusplus
}
#endif
