// Material proxies: small objects client.dll supplies that change a material's variables each time it is bound
// (animated textures, colour pulses, entity-driven tints). A material's "Proxies" block names them; the factory
// client.dll installs through IMaterialSystem::SetMaterialProxyFactory creates them.
//
// client.dll forces the interfaces below (IMaterialProxy, IMaterialProxyFactory and the KeyValues each proxy's Init
// reads). Which proxies a material may have, the limit and the messages are the stock loader's (CMaterial proxy
// setup at RVA 0xF2B0 of materialsystem.dll, sha256 2f26f006...e788).
#pragma once
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "gmod/imaterial.h"
#include "vmt.h"

namespace g64ms {

class IMaterialProxy {
public:
    virtual bool Init(IMaterial* material, KeyValues* keyValues) = 0;   // 0
    virtual void OnBind(void* renderable) = 0;                          // 1
    virtual void Release() = 0;                                         // 2
    virtual IMaterial* GetMaterial() = 0;                               // 3
protected:
    virtual ~IMaterialProxy() = default;                                // 4
};

class IMaterialProxyFactory {
public:
    virtual IMaterialProxy* CreateProxy(const char* proxyName) = 0;     // 0
    virtual void DeleteProxy(IMaterialProxy* proxy) = 0;                // 1
};

// Builds the KeyValues a proxy's Init reads from a node of a parsed .vmt. KeyValues is a tier1 type owned by the
// engine, so the integration (which links it) supplies this; tests supply a recording one.
class ProxyKeyValuesBridge {
public:
    virtual ~ProxyKeyValuesBridge() = default;
    virtual KeyValues* build(const VmtDoc& doc, uint32_t node) = 0;
    virtual void release(KeyValues* keyValues) = 0;
    // The document of a tree the caller keeps (IMaterial::SetShaderAndParams).
    virtual std::unique_ptr<VmtDoc> read(KeyValues& tree) = 0;
};

constexpr size_t kMaxProxiesPerMaterial = 256;

// The factory and bridge a material system holds. The generation changes when the factory does, so a material
// can tell its proxies are from a replaced factory.
class MaterialProxyHost {
public:
    IMaterialProxyFactory* factory() const { return factory_; }
    void setFactory(IMaterialProxyFactory* factory) {
        factory_ = factory;
        ++generation_;
    }
    uint32_t generation() const { return generation_; }
    ProxyKeyValuesBridge* bridge() const { return bridge_; }
    void setBridge(ProxyKeyValuesBridge* bridge) { bridge_ = bridge; }

private:
    IMaterialProxyFactory* factory_ = nullptr;
    ProxyKeyValuesBridge* bridge_ = nullptr;
    uint32_t generation_ = 0;
};

// The proxies of one material.
class MaterialProxySet {
public:
    MaterialProxySet() = default;
    ~MaterialProxySet() { release(); }
    MaterialProxySet(const MaterialProxySet&) = delete;
    MaterialProxySet& operator=(const MaterialProxySet&) = delete;

    // Creates the proxies the document's "Proxies" block names. Skipped (with a warning) are the ones the
    // material may not have; failed ones are deleted. Replaces any previous set.
    // The "Proxies" of `section`, when it is given and has them, take the place of the root's.
    void build(MaterialProxyHost& host, IMaterial* material, std::string_view materialName, const VmtDoc& doc, uint32_t section = VmtDoc::kNone);
    // Adopts one proxy made by `factory` (tests; build() is the loader's path). The set gives it back to the factory.
    void add(IMaterialProxy* proxy, IMaterialProxyFactory* factory) {
        factory_ = factory;
        proxies_.push_back(proxy);
        repeatable_ = false;
    }
    void bind(void* renderable);
    void release();
    void swap(MaterialProxySet& other) noexcept {
        proxies_.swap(other.proxies_);
        std::swap(factory_, other.factory_);
        std::swap(repeatable_, other.repeatable_);
    }
    // True when nobody can tell how often, in which order and for whom the proxies run within one frame: all are the client's own, take
    // the time and the material's variables alone, and none reads what itself or a later one writes.
    bool repeatable() const { return repeatable_; }
    bool empty() const { return proxies_.empty(); }
    size_t size() const { return proxies_.size(); }

    // True when a proxy named `proxyName` may be created on a material called `materialName`.
    static bool allowed(std::string_view materialName, std::string_view proxyName);

private:
    std::vector<IMaterialProxy*> proxies_;
    IMaterialProxyFactory* factory_ = nullptr;
    bool repeatable_ = true;
};

}   // namespace g64ms
