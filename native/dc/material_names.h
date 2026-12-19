// The material names a model can use, from its header: the list the studio renderer walks when it loads a model's
// materials, so the material system can read and parse those files before the renderer asks (docs 4.4).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace g64dc {

// Every texture name of the header joined with every $cdmaterials directory (a name that starts with a slash is
// taken as is, without the slash), with '/' separators and without duplicates. Names are relative to "materials/".
std::vector<std::string> materialNames(const uint8_t* header, size_t size);

}   // namespace g64dc
