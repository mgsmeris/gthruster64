#include "material_proxies.h"

#include <cctype>

#include "diag.h"

namespace g64ms {

namespace {

constexpr std::string_view kProxiesKey = "Proxies";
constexpr std::string_view kPlayerLogoPrefix = "decals/playerlogo";
constexpr std::string_view kPlayerLogoProxy = "PlayerLogo";
constexpr std::string_view kAnimatedTextureProxy = "AnimatedTexture";
constexpr std::string_view kRenderShadowMaterial = "decals/rendershadow";
constexpr std::string_view kRenderModelShadowMaterial = "decals/rendermodelshadow";
constexpr std::string_view kShadowProxy = "Shadow";
constexpr std::string_view kShadowModelProxy = "ShadowModel";

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

bool startsWithIgnoreCase(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && equalsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

}   // namespace

// The stock rules: a player logo may only have the logo proxies, a logo proxy only goes on a logo, and the two
// shadow materials take exactly their own proxy. The stock loader prints the "PlayerLogo" message for the shadow
// materials too; Build does the same.
bool MaterialProxySet::allowed(std::string_view materialName, std::string_view proxyName) {
    if (startsWithIgnoreCase(materialName, kPlayerLogoPrefix))
        return equalsIgnoreCase(proxyName, kPlayerLogoProxy) || equalsIgnoreCase(proxyName, kAnimatedTextureProxy);
    if (equalsIgnoreCase(proxyName, kPlayerLogoProxy)) return false;
    if (equalsIgnoreCase(materialName, kRenderShadowMaterial)) return equalsIgnoreCase(proxyName, kShadowProxy);
    if (equalsIgnoreCase(materialName, kRenderModelShadowMaterial)) return equalsIgnoreCase(proxyName, kShadowModelProxy);
    return true;
}

void MaterialProxySet::build(MaterialProxyHost& host, IMaterial* material, std::string_view materialName,
                             const VmtDoc& doc, uint32_t section) {
    release();
    IMaterialProxyFactory* factory = host.factory();
    ProxyKeyValuesBridge* bridge = host.bridge();
    if (!factory || !bridge || doc.root() == VmtDoc::kNone) return;
    uint32_t block = section != VmtDoc::kNone ? doc.find(section, kProxiesKey) : VmtDoc::kNone;
    if (block == VmtDoc::kNone) block = doc.find(doc.root(), kProxiesKey);
    if (block == VmtDoc::kNone) return;

    factory_ = factory;
    const std::string name(materialName);
    for (uint32_t child = doc.firstChild(block); child != VmtDoc::kNone; child = doc.next(child)) {
        const std::string_view proxyName = doc.node(child).key;
        if (!allowed(materialName, proxyName)) {
            if (startsWithIgnoreCase(materialName, kPlayerLogoPrefix))
                Warn("%s matproxy is not allowed on playerlogo material!\n", std::string(proxyName).c_str());
            else
                Warn("PlayerLogo matproxy is not allowed on material %s!\n", name.c_str());
            continue;
        }
        if (proxies_.size() >= kMaxProxiesPerMaterial) {
            Warn("Error: Material \"%s\" has more than %lu proxies!\n", name.c_str(),
                 static_cast<unsigned long>(kMaxProxiesPerMaterial));
            break;
        }
        const std::string proxyKey(proxyName);
        IMaterialProxy* proxy = factory->CreateProxy(proxyKey.c_str());
        if (!proxy) continue;
        KeyValues* keyValues = bridge->build(doc, child);
        const bool ok = proxy->Init(material, keyValues);
        bridge->release(keyValues);
        if (!ok) {
            factory->DeleteProxy(proxy);
            Warn("Error: Material \"%s\" : proxy \"%s\" unable to initialize!\n", name.c_str(), proxyKey.c_str());
            continue;
        }
        proxies_.push_back(proxy);
    }
}

void MaterialProxySet::bind(void* renderable) {
    // A proxy may be Lua that gives the material another shader, which ends the set: each is looked up anew, as in stock.
    for (size_t i = 0; i < proxies_.size(); ++i) proxies_[i]->OnBind(renderable);
}

void MaterialProxySet::release() {
    for (IMaterialProxy* proxy : proxies_) factory_->DeleteProxy(proxy);
    proxies_.clear();
}

}   // namespace g64ms
