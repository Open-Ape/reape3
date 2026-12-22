#pragma once

#include "runtime/gs/gs_backend.h"

// Both sides of the dynamic call must name the same C++ parameter type.
// Keep the version and field order compatible with existing GPU DLLs.
struct PS2xGsGpuAbi
{
    uint32_t version;
    uint32_t sizeofPrimitiveBatch;
    uint32_t sizeofPresentationRequest;
    uint32_t sizeofPresentationFrame;
    uint32_t sizeofTransferCommand;
    uint32_t sizeofTransferSnapshot;
};

using PS2xGsGpuCreateFn = GSRasterBackend *(*)(const PS2xGsGpuAbi *, GSRasterBackend *(*)(), char *, size_t);
