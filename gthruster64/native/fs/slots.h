// Names and failure values of the interface slots, for the slots this DLL does not implement yet.
#pragma once
#include <cstdint>

namespace g64fs {

const char* mainSlotName(int slot);
const char* baseSlotName(int slot);

// The value an unimplemented main slot returns: FSASYNC_ERR_FAILURE for the slots that return an
// FSAsyncStatus_t, 0 (false, null, no handle, no bytes) for everything else.
int64_t mainSlotFailureValue(int slot);

}   // namespace g64fs
