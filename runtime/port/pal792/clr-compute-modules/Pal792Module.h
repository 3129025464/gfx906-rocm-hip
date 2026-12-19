#pragma once
#include "../clr-compute/Pal792Resources.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t Pal792Program;
typedef uint64_t Pal792Function;
/* Pal792BadHandle and other shared resource statuses retain their original values. */
enum { Pal792UnsupportedProgram = 10, Pal792UnknownKernel = 11, Pal792UnsupportedKernel = 12 };

typedef struct Pal792KernelArg {
    const void* value;          /* Scalar bytes for a by_value argument. */
    uint64_t value_bytes;
    Pal792Buffer buffer;        /* A same-device allocation for global_buffer arguments. */
    uint64_t offset;
    uint64_t span;              /* Available byte extent from offset. A null pointer uses zeroes. */
} Pal792KernelArg;

typedef struct Pal792ModuleApi {
    int (*load)(Pal792Session, uint32_t ordinal, const void* hsaco, uint64_t bytes, Pal792Program*);
    int (*function)(Pal792Session, Pal792Program, const char* mangled_name, Pal792Function*);
    int (*launch_1d)(Pal792Session, Pal792Function, uint32_t grid_x, uint16_t block_x,
                     const Pal792KernelArg* args, uint32_t count);
    int (*unload)(Pal792Session, Pal792Program);
} Pal792ModuleApi;

/* One reference to the module allocation, released with Pal792ResourceApi.release. */
typedef struct Pal792GlobalView {
    Pal792Buffer buffer;
    uint64_t gpu_address, offset, bytes;
} Pal792GlobalView;
#ifdef STRATA_PAL792_HSA_MODULES
__declspec(dllexport)
#endif
int strataPal792RetainGlobal(Pal792Session session, Pal792Program program, const char* name,
                             Pal792GlobalView* result);

/* Grid extents are work-items, as in an HSA kernel dispatch packet. */
typedef struct Pal792LaunchGeometry {
    uint32_t dimensions;
    uint32_t grid[3];
    uint16_t block[3];
    uint32_t dynamic_lds_bytes;
} Pal792LaunchGeometry;

/* The CLR soft stack limit is per device. Keep it outside the V1/V2/V3 structures so
   binaries using those layouts retain their original ABI. */
#ifdef STRATA_PAL792_HSA_MODULES
__declspec(dllexport)
#endif
int strataPal792LaunchWithStack(Pal792Session session, Pal792Function function,
                                const Pal792LaunchGeometry* geometry, const Pal792KernelArg* args,
                                uint32_t count, uint64_t device_stack_bytes);

typedef struct Pal792ModuleApiV2 {
    Pal792ModuleApi v1;
    int (*launch)(Pal792Session, Pal792Function, const Pal792LaunchGeometry*,
                  const Pal792KernelArg*, uint32_t count);
} Pal792ModuleApiV2;

/* V3 accepts 2 to 8 ordered kernels on one device (mixed devices return BadDevice).
   On success they share one GPU submission that has
   completed. Only BatchUnavailable requests a retry using separate launches. A completion-unknown
   error must never be retried automatically. Existing V1/V2 tables are unchanged. */
enum { Pal792BatchUnavailable = 13, Pal792MaxBatchItems = 8 };
typedef struct Pal792ModuleBatchItem {
    Pal792Function function;
    Pal792LaunchGeometry geometry;
    const Pal792KernelArg* args;
    uint32_t count;
} Pal792ModuleBatchItem;

/* Internal single-dispatch entry for validating the GFX9 sync record. It supplies the
   record only. Queue reservation and cooperative scheduling are separate services. */
int strataPal792LaunchSingleGridRecord(Pal792Session session, const Pal792ModuleBatchItem* item,
                                       uint64_t device_stack_bytes);

typedef struct Pal792ModuleApiV3 {
    Pal792ModuleApiV2 v2;
    int (*launch_batch)(Pal792Session, const Pal792ModuleBatchItem* items, uint32_t count);
} Pal792ModuleApiV3;

#ifdef STRATA_PAL792_HSA_MODULES
__declspec(dllexport)
#endif
int strataPal792GetModuleInterface(uint32_t version, uint32_t table_bytes, Pal792ModuleApi* out);
#ifdef __cplusplus
}
#endif
