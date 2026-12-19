// The shader API's own view of the hardware config, as GMod x64's materialsystem.dll uses it.
// The public SDK has no such header; this one is written from the binary (gmod-vtables.md §7).
// GMod's CHardwareConfig vtable (shaderapidx9 rva 0x7a8f0) carries IMaterialSystemHardwareConfig's
// slots 0-72 (with SupportsBorderColor and SupportsFetch4 at 71 and 72, and no
// CanStretchRectFromTextures), then GetHWSpecificShaderDLLName at 73.
#pragma once
#include "materialsystem/imaterialsystemhardwareconfig.h"

class IHardwareConfigInternal : public IMaterialSystemHardwareConfig
{
public:
	// The shader DLL for this hardware (for example a vendor-specific stdshader), or null.
	virtual const char *GetHWSpecificShaderDLLName() const = 0;
};
