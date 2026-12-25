// KeyValues in this header is the interfaces' opaque g64ms::KeyValues; key_values_bridge.cpp casts it to the SDK class.
// The two places the material system meets the game's KeyValues class.
//
// Callers (client.dll, Lua's CreateMaterial) hand over trees they built with their own copy of tier1's KeyValues, and proxies from
// the .vmt "Proxies" block read a tree we build. Both sides must agree on the object layout (0x40 bytes), the symbol table behind the
// key names (vstdlib's KeyValuesSystem) and the allocator, so this file is built with the SDK's own KeyValues.cpp and routes every
// allocation to the game's heap (gamesdk/game_heap.cpp, build-gamesdk.cmd). The stock DLL embeds the same class; fs-rewrite.md records the
// layout check against it.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "material_proxies.h"
#include "vmt.h"

namespace g64ms {

// The document of a tree handed to CreateMaterial or FindProceduralMaterial: the root is the shader name, its children the material's
// keys. Keys keep their order and duplicates; the types the .vmt reader makes (string, int, float, uint64, section) are read, the other
// value types (pointer, wide string, colour) make no key, as the stock loader's CreateMaterialVarFromKeyValue ignores them.
std::unique_ptr<VmtDoc> VmtFromKeyValues(KeyValues& root);

// Frees a tree the caller handed over: the material system owns it from the call on (stock: CMaterial keeps it, and
// FindProceduralMaterial deletes it when the material exists).
void DeleteKeyValues(KeyValues* tree);

// A new, empty tree for an interface that fills one in (GetRecommendedConfigurationInfo). Freed with DeleteKeyValues.
KeyValues* NewKeyValues(const char* name);

// The direct values of a tree as text, in order; sections are left out.
struct KeyValueText {
    std::string key;
    std::string value;
};
std::vector<KeyValueText> TextValues(KeyValues& tree);

// Builds and frees the tree a proxy's Init reads from a node of a document.
class KeyValuesProxyBridge final : public ProxyKeyValuesBridge {
public:
    KeyValues* build(const VmtDoc& doc, uint32_t node) override;
    void release(KeyValues* keyValues) override;
    std::unique_ptr<VmtDoc> read(KeyValues& tree) override { return VmtFromKeyValues(tree); }
};

}   // namespace g64ms
