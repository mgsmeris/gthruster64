// ShaderSystem: the binding between materials and shader DLLs (section 3.6 of docs/materialsystem-rewrite.md).
//
//  - serves ShaderSystem002 (IShaderSystem) and the factory the shader DLLs are connected with;
//  - runs InitShaderParams / InitShaderInstance for a material and takes its state snapshots;
//  - draws: IMaterialInternal::DrawMesh runs the shader's dynamic pass, and the shader's DrawSnapshot calls reach
//    sa12's BeginPass / RenderPass.
//
// Every call into an IShader virtual is made with the entry lock held (the shaders keep their working state in
// statics). The lock is not recursive: the entry points are initialiseMaterial, releaseMaterial and drawMesh, and
// nothing below them takes it again. initialiseMaterial runs on any thread (the material load jobs) while the render
// thread draws: it holds the lock for one step at a time and reads the material's texture headers without it.
#pragma once
#include <windows.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "material.h"
#include "shader_dll.h"
#include "shader_services.h"

class IShaderAPI;
class IShaderShadow;

namespace g64ms {

class ShaderUtil;

class ShaderSystem final : public MaterialShaderRuntime {
public:
    // `hardwareConfig` and `systemConfig` are the objects the shader DLLs receive for MaterialSystemHardwareConfig012
    // and VMaterialSystemConfig002; `parentFactory` answers everything else they ask for (VEngineCvar004), may be null.
    // `textures` may be null until the device exists (setTextures): the shader DLLs load and the materials are made before it;
    // a shader is first initialised, and so a texture first loaded, once the runtime is set, after the device.
    ShaderSystem(IShaderAPI& api, IShaderShadow& shadow, TextureServices* textures, void* hardwareConfig,
                 void* systemConfig, CreateInterfaceFn parentFactory);
    ~ShaderSystem();
    ShaderSystem(const ShaderSystem&) = delete;
    ShaderSystem& operator=(const ShaderSystem&) = delete;
    void setTextures(TextureServices* textures) { textures_ = textures; }
    // mat_supportflashlight as the game thread last applied it. Groups are built on the render thread too (drawMesh): their
    // flashlight test reads this copy, not the configuration the game thread writes (the shaders still read that one, as stock's do).
    void setFlashlightSupport(bool on) { supportFlashlight_.store(on, std::memory_order_relaxed); }
    // Where the context's local cubemap (BindLocalCubemap) is read when a material's $envmap is env_cubemap.
    void setLocalCubemapSource(const ShaderUtil* util) { localCubemapSource_ = util; }

    // The factory handed to shader DLLs. One ShaderSystem per process serves it.
    CreateInterfaceFn factory() const;
    // The factory's own names only, without the parent: what the material system serves to the app systems, whose factory
    // is that parent (a name nobody serves would go round between the two).
    void* ownInterface(const char* name) const;

    // Loads a shader DLL and adds its shaders to the catalog. False with `error` set on failure.
    bool loadShaderDll(const std::wstring& path, std::string& error);
    const LoadedShaderCatalog& catalog() const { return catalog_; }

    // MaterialShaderRuntime
    void initialiseMaterial(Material& material) override;
    void releaseMaterial(Material& material) override;
    void drawMesh(Material& material, int vertexCompression) override;

    uint64_t snapshotsTaken() const { return snapshotsTaken_; }
    uint64_t contextsReleased() const { return contextsReleased_; }
    uint64_t passesDrawn() const { return passesDrawn_; }

private:
    class SystemFace;
    class InitFace;
    struct ActiveGroup;

    const ShaderDef* initialiseParams(Material& material);
    std::vector<ITexture*> readTextureHeaders(const ShaderDef& def, Material& material);
    // The shadow pass of one modulation group: fills its snapshots.
    void buildGroup(IShader& shader, ShaderRenderState& state, int modulation, IMaterialVar** params);
    void takeSnapshot();
    void drawSnapshot(bool makeActualDrawCall);
    ShaderApiTextureHandle textureHandle(ITexture* texture, int frame, int channel);
    ITexture* loadTextureFor(IMaterialVar* var, const char* group, int flags);

    IShaderAPI& api_;
    IShaderShadow& shadow_;
    TextureServices* textures_;
    const ShaderUtil* localCubemapSource_ = nullptr;
    void* hardwareConfig_;
    void* systemConfig_;
    CreateInterfaceFn parentFactory_;
    std::atomic<bool> supportFlashlight_{true};

    SRWLOCK entryLock_ = SRWLOCK_INIT;
    LoadedShaderCatalog catalog_;
    std::vector<std::unique_ptr<ShaderDll>> dlls_;
    std::unique_ptr<SystemFace> systemFace_;
    std::unique_ptr<InitFace> initFace_;
    std::unique_ptr<ActiveGroup> active_;   // the group a shader is currently snapshotting or drawing
    uint64_t snapshotsTaken_ = 0;
    uint64_t contextsReleased_ = 0;
    uint64_t passesDrawn_ = 0;
};

}   // namespace g64ms
