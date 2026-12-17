// G64DataCache001, the datacache's interface for our other modules (docs/datacache-rewrite.md 4.5).
#pragma once
#include "gmod/g64_ext.h"

namespace g64dc {

// The one object of the process; it forwards to the model cache.
ext::IG64DataCache* dataCacheExtension();

}   // namespace g64dc
