// What the renderer holds of memory, for the module's memory line (memstat.h). The render thread writes the figures down with its
// 10 s report; any thread reads them through Sa12MemoryPools.
#pragma once
#include <cstdint>

namespace sa12
{
struct MemoryPools
{
    uint64_t adapterLuid = 0;       // the adapter the device was made on; 0 without a device
    uint64_t textureBytes = 0;      // all textures
    uint64_t textureHeapBytes = 0;  // of these, the shared heaps (used and free parts)
    uint64_t meshBytes = 0;         // shared vertex and index buffers
    uint64_t uploadBytes = 0;       // upload memory for the frames in flight
};
}
