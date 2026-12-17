// Material proxies: objects that change a material's variables each time the material is bound (animated textures,
// colour fades, entity-driven values). client.dll implements them and its factory makes them, so the layout of
// IMaterialProxy (four slots, the SDK's order) is forced by that binary.
#pragma once
#include "gmod/imaterial.h"

namespace g64ms {

class IMaterialProxy {
public:
    // `keyValues` is the game's KeyValues of the .vmt's proxy entry; this layer only hands it through.
    virtual bool Init(IMaterial* material, void* keyValues) = 0;   // 0
    virtual void OnBind(void* boundObject) = 0;                    // 1
    virtual void Release() = 0;                                    // 2
    virtual IMaterial* GetMaterial() = 0;                          // 3
};

class IMaterialProxyFactory {
public:
    virtual IMaterialProxy* CreateProxy(const char* proxyName) = 0;   // 0
    virtual void DeleteProxy(IMaterialProxy* proxy) = 0;              // 1
};

}   // namespace g64ms
