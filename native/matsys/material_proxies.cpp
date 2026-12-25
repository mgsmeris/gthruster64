#include "material_proxies.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>
#include <typeinfo>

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

// The classes of client.dll whose OnBind takes nothing but the time and variables, and the key that names the one they write
// (client.dll 0x2845A0, 0x2846E0, 0x285B60, 0x2E3B30, 0x169BD0). By class, not by name: Lua can take a name over (matproxy.Add).
struct RepeatableClass {
    const char* type;
    std::string_view resultKey;
};
constexpr RepeatableClass kRepeatable[] = {{".?AVCSineProxy@@", "resultvar"},
                                           {".?AVCEqualsProxy@@", "resultvar"},
                                           {".?AVCTextureTransformProxy@@", "resultvar"},
                                           {".?AVCTextureScrollMaterialProxy@@", "texturescrollvar"},
                                           {".?AVCAnimatedTextureProxy@@", "animatedtextureframenumvar"}};

const RepeatableClass* repeatableClass(IMaterialProxy& proxy) {
    try {
        const char* type = typeid(proxy).raw_name();
        for (const RepeatableClass& known : kRepeatable)
            if (std::strcmp(type, known.type) == 0) return &known;
    } catch (const std::bad_typeid&) {   // a proxy of a module built without type information
    }
    return nullptr;
}

// "$color[1]" is a part of "$color".
std::string_view variableOf(std::string_view text) { return text.substr(0, text.find('[')); }

bool reads(const VmtDoc& doc, uint32_t proxy, std::string_view resultKey, std::string_view variable) {
    for (uint32_t key = doc.firstChild(proxy); key != VmtDoc::kNone; key = doc.next(key))
        if (!equalsIgnoreCase(doc.node(key).key, resultKey) && equalsIgnoreCase(variableOf(doc.node(key).text), variable)) return true;
    return false;
}

struct ProxyNode {
    uint32_t node;
    const RepeatableClass* known;
};

bool runsAlike(const VmtDoc& doc, const std::vector<ProxyNode>& proxies) {
    for (size_t writer = 0; writer < proxies.size(); ++writer) {
        if (!proxies[writer].known) return false;
        const std::string_view resultKey = proxies[writer].known->resultKey;
        for (uint32_t key = doc.firstChild(proxies[writer].node); key != VmtDoc::kNone; key = doc.next(key)) {
            if (doc.firstChild(key) != VmtDoc::kNone) return false;
            if (!equalsIgnoreCase(doc.node(key).key, resultKey)) continue;
            const std::string_view result = variableOf(doc.node(key).text);
            for (size_t reader = 0; reader <= writer; ++reader)
                if (reads(doc, proxies[reader].node, proxies[reader].known->resultKey, result)) return false;
        }
    }
    return true;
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
    std::vector<ProxyNode> made;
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
        made.push_back({child, repeatableClass(*proxy)});
    }
    repeatable_ = runsAlike(doc, made);
}

void MaterialProxySet::bind(void* renderable) {
    // A proxy may be Lua that gives the material another shader, which ends the set: each is looked up anew, as in stock.
    for (size_t i = 0; i < proxies_.size(); ++i) proxies_[i]->OnBind(renderable);
}

void MaterialProxySet::release() {
    for (IMaterialProxy* proxy : proxies_) factory_->DeleteProxy(proxy);
    proxies_.clear();
    repeatable_ = true;
}

}   // namespace g64ms
