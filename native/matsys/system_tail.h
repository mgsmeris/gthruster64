// The IMaterialSystem slots no earlier phase owns, as plain methods the material system's front forwards to:
//
//   55/56  GetMaterialProxyFactory / SetMaterialProxyFactory        (client.dll installs the proxy factory)
//   120    FlushIfRenderQueueTooLarge                               GMod-only
//   121    TextureExistsByName                                      GMod-only
//   122    IsMissing                                                GMod-only
//   123    GetErrorMaterialRealTimeVersion                          GMod-only
//   124    NoteMissing                                              GMod-only
//   125    ClearMissing(unloadUnreferenced), stock name GMOD_ClearMissing   GMod-only
//   128    SetFlag(bool): a byte at +0x2003030 of the stock object (initially 1) that nothing in the stock DLL
//          reads; kept so a caller can store and read it back.
//
// The meaning of each GMod slot is from the stock disassembly (CMaterialSystem vtable RVA 0xB0960,
// sha256 2f26f006...e788); docs/materialsystem-rewrite.md lists the evidence. The callers are GMod's game DLLs,
// which is why the slot numbers are fixed.
#pragma once
#include "material_dict.h"

namespace g64ms {

class SystemTailHost {
public:
    virtual ~SystemTailHost() = default;
    // The current thread's render context has a call queue that has grown past the engine's limit.
    virtual bool renderQueueTooLarge() = 0;
    virtual void waitForRenderQueue() = 0;
    virtual void flushRenderQueue() = 0;
    virtual bool textureExists(const char* name) = 0;
    // The "gmod_unload_test" console variable.
    virtual bool unloadTestEnabled() = 0;
    virtual int threadMode() = 0;
    virtual void uncacheUnusedMaterials() = 0;
    virtual void message(const char* text) = 0;
};

class SystemTail {
public:
    SystemTail(MaterialDict& materials, SystemTailHost& host) : materials_(materials), host_(host) {}

    IMaterialProxyFactory* getProxyFactory() { return materials_.proxyHost().factory(); }
    void setProxyFactory(IMaterialProxyFactory* factory) { materials_.proxyHost().setFactory(factory); }

    void flushIfRenderQueueTooLarge();
    bool textureExistsByName(const char* name) { return host_.textureExists(name); }
    bool isMissing(const char* name) const { return materials_.isMissing(name); }
    IMaterial* errorMaterialRealTimeVersion();
    void noteMissing(const char* name) { materials_.noteMissingName(name); }
    void clearMissing(bool unloadUnreferenced);
    void setFlag(bool value) { flag_ = value; }
    bool flag() const { return flag_; }

private:
    MaterialDict& materials_;
    SystemTailHost& host_;
    bool flag_ = true;
};

}   // namespace g64ms
