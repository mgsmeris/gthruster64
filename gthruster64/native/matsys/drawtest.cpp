// Offline test of phase 4: real materials from the game's VPKs, bound and drawn through ShaderSystem and the
// immediate context to a D3D12 render target (sa12 on this machine's adapter or WARP), with the stock
// stdshader_dx9.dll doing the shader work. Nothing is written to the game's folder.
//   drawtest [path to GMod's bin\win64]
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishadershadow.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/materialsystem_config.h"
#include "materialsystem/imesh.h"

#include "diag.h"
#include "immediate_context.h"
#include "material_dict.h"
#include "shader_system.h"
#include "vpk.h"

extern "C" void* Sa12CreateInterface(const char* name, int* rc);
extern "C" void Sa12SetLog(void (*log)(const char*), void* stockFactory);
extern "C" void Sa12SetGameRoot(const wchar_t* root);
extern "C" int Sa12DebugErrors(char* first, size_t n);
extern "C" void Sa12DrawStats(uint64_t* draws, uint64_t* pipelines, uint64_t* skipped, const char** lastError);

// CMeshBuilder::End references materialsystem's index generators; the test never generates indices.
void GenerateSequentialIndexBuffer(unsigned short*, int, int) {}
void GenerateQuadIndexBuffer(unsigned short*, int, int) {}
void GeneratePolygonIndexBuffer(unsigned short*, int, int) {}
void GenerateLineStripIndexBuffer(unsigned short*, int, int) {}
void GenerateLineLoopIndexBuffer(unsigned short*, int, int) {}

namespace {

using namespace g64ms;

int g_failures = 0;

void check(bool ok, const char* what, const std::string& detail = "") {
    std::printf("  %s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : ": ", detail.c_str());
    if (!ok) ++g_failures;
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// ---- the game's files, read-only

class VpkFiles final : public VmtFileSource {
public:
    bool mount(const std::string& root) {
        const char* packs[] = {"garrysmod\\garrysmod_dir.vpk", "garrysmod\\fallbacks_dir.vpk", "sourceengine\\hl2_misc_dir.vpk",
                               "sourceengine\\hl2_textures_dir.vpk", "sourceengine\\hl2_pak_dir.vpk", "hl2\\hl2_misc_dir.vpk"};
        for (const char* pack : packs) {
            std::string error;
            if (auto archive = g64fs::VpkArchive::mount(root + pack, error)) archives_.push_back(std::move(archive));
        }
        return !archives_.empty();
    }
    bool read(std::string_view path, std::vector<char>& bytes) override {
        const std::string key = lower(std::string(path));
        for (const auto& archive : archives_) {
            const g64fs::VpkEntry* entry = archive->find(key);
            if (!entry) continue;
            bytes.resize(static_cast<size_t>(archive->entrySize(*entry)));
            if (entry->preloadBytes) std::memcpy(bytes.data(), archive->preloadBytes(*entry), entry->preloadBytes);
            if (entry->length) {
                const g64fs::IoFile* file = archive->dataFile(*entry);
                if (!file || file->readAt(archive->dataOffset(*entry), bytes.data() + entry->preloadBytes, entry->length) != entry->length) return false;
            }
            return true;
        }
        return false;
    }
    void collect(const std::string& directory, size_t limit, std::vector<std::string>& out) const {
        for (const auto& archive : archives_) collectIn(*archive, directory, limit, out);
    }

private:
    static void collectIn(const g64fs::VpkArchive& archive, const std::string& directory, size_t limit, std::vector<std::string>& out) {
        archive.forEachInDirectory(directory, [&](std::string_view leaf, bool isDirectory) {
            if (out.size() >= limit) return;
            const std::string path = directory + "/" + std::string(leaf);
            if (isDirectory) collectIn(archive, path, limit, out);
            else if (path.size() > 4 && path.compare(path.size() - 4, 4, ".vmt") == 0) out.push_back(path);
        });
    }
    std::vector<std::shared_ptr<g64fs::VpkArchive>> archives_;
};

// ---- stand-in for phase 3: every texture name is a 4x4 solid colour made from the name's hash

// The shaders call ITexture methods while they snapshot (sizes for texel constants, frame count), so a texture
// object needs the 2013 SDK ITexture vtable: name, sizes and frame count answer, every other slot answers 0.
const char* fakeName(void*) { return "faketexture"; }
intptr_t fakeSize(void*) { return 4; }
intptr_t fakeFrames(void*) { return 1; }
intptr_t fakeZero(void*) { return 0; }

struct FakeTexture {
    static constexpr int kSlots = 64;
    static void** vtable() {
        static void* slots[kSlots] = {};
        if (!slots[0]) {
            for (void*& slot : slots) slot = reinterpret_cast<void*>(&fakeZero);
            slots[0] = reinterpret_cast<void*>(&fakeName);
            for (int size : {1, 2, 3, 4, 18, 19}) slots[size] = reinterpret_cast<void*>(&fakeSize);   // mapping, actual and depth sizes
            slots[5] = reinterpret_cast<void*>(&fakeFrames);
        }
        return slots;
    }
    void** vt = vtable();
    intptr_t handle = 0;
};

class FakeTextures final : public TextureServices {
public:
    explicit FakeTextures(IShaderAPI& api) : api_(api) {}
    g64ms::ITexture* load(const char* name, const char*, int) override { return find(name, false); }
    g64ms::ITexture* loadCubeMap(const char* name, int) override { return find(name, true); }
    ShaderApiTextureHandle apiHandle(g64ms::ITexture* texture, int, int) override {
        ++lookups;
        return reinterpret_cast<FakeTexture*>(texture)->handle;
    }
    size_t count() const { return made_.size(); }
    uint64_t lookups = 0;

private:
    g64ms::ITexture* find(const char* name, bool cube) {
        const std::string key = lower(name) + (cube ? "#cube" : "");
        auto it = made_.find(key);
        if (it != made_.end()) return reinterpret_cast<g64ms::ITexture*>(it->second.get());
        const uint32_t hash = static_cast<uint32_t>(std::hash<std::string>{}(key));
        uint8_t pixels[4 * 4 * 4];
        for (int i = 0; i < 16; ++i) {
            pixels[i * 4 + 0] = static_cast<uint8_t>(64 + (hash & 0x7F));
            pixels[i * 4 + 1] = static_cast<uint8_t>(64 + ((hash >> 8) & 0x7F));
            pixels[i * 4 + 2] = static_cast<uint8_t>(64 + ((hash >> 16) & 0x7F));
            pixels[i * 4 + 3] = 255;
        }
        auto texture = std::make_unique<FakeTexture>();
        texture->handle = api_.CreateTexture(4, 4, 1, IMAGE_FORMAT_RGBA8888, 1, 1, cube ? TEXTURE_CREATE_CUBEMAP : 0, name, "test");
        api_.ModifyTexture(texture->handle);
        for (int face = 0; face < (cube ? 6 : 1); ++face)
            api_.TexImage2D(0, face, IMAGE_FORMAT_RGBA8888, 0, 4, 4, IMAGE_FORMAT_RGBA8888, false, pixels);
        return reinterpret_cast<g64ms::ITexture*>(made_.emplace(key, std::move(texture)).first->second.get());
    }
    IShaderAPI& api_;
    std::map<std::string, std::unique_ptr<FakeTexture>> made_;
};

// ---- the GMod install's own vstdlib answers VEngineCvar004 for the shader DLLs

g64ms::CreateInterfaceFn g_vstdlibFactory = nullptr;
void* cvarFactory(const char* name, int* returnCode) {
    return g_vstdlibFactory ? g_vstdlibFactory(name, returnCode) : nullptr;
}

bool isSceneShader(const std::string& name) {
    for (const char* wanted : {"LightmappedGeneric", "UnlitGeneric", "VertexLitGeneric", "WorldVertexTransition", "UnlitTwoTexture", "Sprite",
                               "SpriteCard", "Modulate", "DecalModulate", "Cable", "LightmappedReflective"})
        if (lower(name) == lower(wanted)) return true;
    return false;
}

struct Scene {
    std::string shader;
    Material* material;
};

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* e) -> LONG {
        if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
        HMODULE m = nullptr; char name[260] = "?";
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)e->ExceptionRecord->ExceptionAddress, &m);
        if (m) GetModuleFileNameA(m, name, sizeof name);
        std::printf("DBG access violation at %p (%s + 0x%llx), address %p\n", e->ExceptionRecord->ExceptionAddress, name, (unsigned long long)((char*)e->ExceptionRecord->ExceptionAddress - (char*)m), (void*)e->ExceptionRecord->ExceptionInformation[1]);
        return EXCEPTION_CONTINUE_SEARCH;
    });
    const std::string bin = argc > 1 ? argv[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
    std::string root = bin.substr(0, bin.rfind('\\'));
    root = root.substr(0, root.rfind('\\'));   // ...\GarrysMod
    std::printf("drawtest: materials drawn through the shader binding and sa12 (%s)\n", root.c_str());

    // 1. device
    Sa12SetLog([](const char* line) { std::printf("    sa12: %s\n", line); }, nullptr);
    std::printf("device\n");
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"drawtest";
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(0, L"drawtest", L"drawtest", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
    auto* manager = static_cast<IShaderDeviceMgr*>(Sa12CreateInterface(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr));
    check(manager->Connect(nullptr) && manager->Init() == INIT_OK, "device manager connected and initialised");
    ShaderDeviceInfo_t mode;
    mode.m_DisplayMode.m_nWidth = 640;
    mode.m_DisplayMode.m_nHeight = 480;
    mode.m_bWindowed = true;
    mode.m_nBackBufferCount = 1;
    const std::wstring wroot(root.begin(), root.end());
    Sa12SetGameRoot(wroot.c_str());
    SetEnvironmentVariableA("SA12_DEBUG", "1");
    SetEnvironmentVariableA("SA12_SYNC_SHADERS", "1");
    check(manager->SetMode(window, 0, mode) != nullptr, "SetMode made the device");
    auto* api = static_cast<IShaderAPI*>(Sa12CreateInterface(SHADERAPI_INTERFACE_VERSION, nullptr));
    auto* device = static_cast<IShaderDevice*>(Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
    auto* shadow = static_cast<IShaderShadow*>(Sa12CreateInterface(SHADERSHADOW_INTERFACE_VERSION, nullptr));
    auto* hardware = static_cast<IMaterialSystemHardwareConfig*>(Sa12CreateInterface(MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, nullptr));
    MaterialSystem_Config_t config;
    config.dxSupportLevel = hardware->GetDXSupportLevel();
    std::printf("  dx level %d, MaterialSystem_Config_t is %zu bytes (GMod's: 124)\n", hardware->GetDXSupportLevel(), sizeof config);
    check(sizeof config >= 124, "the SDK's MaterialSystem_Config_t covers GMod's 124 bytes (its 4 extra bytes trail the struct)");

    // 2. shader DLLs
    std::printf("shader DLLs\n");
    HMODULE vstdlib = LoadLibraryExA((bin + "\\vstdlib.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (vstdlib) g_vstdlibFactory = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(vstdlib, "CreateInterface"));
    FakeTextures textures(*api);
    ShaderSystem shaders(*api, *shadow, textures, hardware, &config, vstdlib ? &cvarFactory : nullptr);
    std::string error;
    check(shaders.loadShaderDll(std::wstring(bin.begin(), bin.end()) + L"\\stdshader_dx9.dll", error), "stdshader_dx9.dll loaded and connected", error);
    check(shaders.catalog().find("UnlitGeneric") && shaders.catalog().find("LightmappedGeneric") && shaders.catalog().find("VertexLitGeneric"),
          "UnlitGeneric, LightmappedGeneric and VertexLitGeneric are in the catalog");
    const ShaderDef* unlit = shaders.catalog().find("UnlitGeneric");
    check(unlit && unlit->shader && unlit->params.size() > 13 && unlit->params[0].name == "$flags" && unlit->params[4].name == "$color",
          "IShader slots 0, 2, 6, 9 agree with the DLL (name, parameter list starting with $flags)",
          unlit ? std::to_string(unlit->params.size()) + " params" : "");

    // 3. materials from the VPKs
    std::printf("materials\n");
    VpkFiles files;
    check(files.mount(root + "\\"), "game VPKs mounted");
    MaterialDict dict(files, shaders.catalog());
    dict.setShaderRuntime(&shaders);
    std::vector<std::string> names;
    for (const char* directory : {"materials/dev", "materials/brick", "materials/concrete", "materials/metal", "materials/models/props_c17",
                                  "materials/models/props_junk", "materials/sprites", "materials/effects", "materials/nature", "materials/glass",
                                  "materials/tile", "materials/wood"})
        files.collect(directory, names.size() + 40, names);
    std::map<std::string, int> perShader;
    std::vector<Scene> scene;
    for (const std::string& path : names) {
        if (scene.size() >= 36) break;
        const std::string name = path.substr(10, path.size() - 14);   // without "materials/" and ".vmt"
        Material* material = dict.find(name, "Other textures", false);
        if (!material || material->IsErrorMaterial() || !material->shader()) continue;
        // the full-screen effects of materials/dev need render targets the stand-in textures do not provide
        if (!isSceneShader(material->shaderName()) || perShader[material->shaderName()]++ >= 4) continue;
        scene.push_back({material->shaderName(), material});
    }
    std::printf("  %zu materials of %zu shaders found in %zu .vmt files\n", scene.size(), perShader.size(), names.size());
    check(scene.size() >= 8 && perShader.size() >= 3, "a scene of real materials of several shaders");

    // 4. draw
    std::printf("draws\n");
    constexpr int kSize = 512, kCells = 8, kCell = kSize / kCells;
    intptr_t colorTarget = api->CreateTexture(kSize, kSize, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "drawtest rt", "test");
    intptr_t depthTarget = api->CreateDepthTexture(IMAGE_FORMAT_NV_DST24, kSize, kSize, "drawtest depth", true);
    check(colorTarget && depthTarget, "render target and depth buffer");
    ImmediateContext context(*api, *device);
    context.setRenderTarget(colorTarget, depthTarget);
    context.setPixelSpaceMatrices(kSize, kSize);
    context.clear(255, 0, 255, 255, true, kSize, kSize);

    uint64_t drawsBefore = 0, psosBefore = 0, skippedBefore = 0;
    const char* drawError = "";
    Sa12DrawStats(&drawsBefore, &psosBefore, &skippedBefore, &drawError);
    int expectedPasses = 0, translucentMismatch = 0, noFormat = 0;
    for (size_t i = 0; i < scene.size(); ++i) {
        Material& material = *scene[i].material;
        std::printf("  [%zu] %s (%s)\n", i, material.GetName(), scene[i].shader.c_str());
        context.bind(material);   // precaches: InitShaderParams, InitShaderInstance, snapshots
        const ShaderRenderState* state = material.renderState();
        if (!state) { ++noFormat; continue; }
        const SnapshotGroup& group = state->groups[0];
        bool anyTranslucent = false;
        for (int pass = 0; pass < group.passCount; ++pass) anyTranslucent |= api->IsTranslucent(group.snapshots[pass]);
        if (anyTranslucent != material.IsTranslucent()) ++translucentMismatch;
        if (group.passCount == 0 || state->vertexFormat == 0) { ++noFormat; continue; }
        const float cell = static_cast<float>(kCell);
        context.drawQuad(material, static_cast<float>(i % kCells) * cell + 2, static_cast<float>(i / kCells) * cell + 2, cell - 4, cell - 4);
        expectedPasses += group.passCount;
    }
    std::vector<uint8_t> pixels(kSize * kSize * 4);
    context.readPixels(0, 0, kSize, kSize, pixels.data());
    uint64_t drawsAfter = 0, psosAfter = 0, skippedAfter = 0;
    Sa12DrawStats(&drawsAfter, &psosAfter, &skippedAfter, &drawError);
    char first[300];
    const int validationErrors = Sa12DebugErrors(first, sizeof first);

    std::printf("  %llu quads, %d passes expected, sa12 drew %llu with %llu new pipelines, %llu skipped; %llu snapshots taken, %llu passes through DrawSnapshot, %zu fake textures bound %llu times\n",
                static_cast<unsigned long long>(context.drawCalls()), expectedPasses, static_cast<unsigned long long>(drawsAfter - drawsBefore),
                static_cast<unsigned long long>(psosAfter - psosBefore), static_cast<unsigned long long>(skippedAfter - skippedBefore),
                static_cast<unsigned long long>(shaders.snapshotsTaken()), static_cast<unsigned long long>(shaders.passesDrawn()),
                textures.count(), static_cast<unsigned long long>(textures.lookups));
    check(context.drawCalls() >= 4, "materials drew");
    check(drawsAfter - drawsBefore == static_cast<uint64_t>(expectedPasses), "sa12 drew exactly one call per pass of each material's snapshots");
    check(shaders.passesDrawn() == static_cast<uint64_t>(expectedPasses), "ShaderSystem::DrawSnapshot ran once per pass");
    check(skippedAfter == skippedBefore && !*drawError, "no draw was skipped by sa12", drawError);
    check(translucentMismatch == 0, "Material::IsTranslucent agrees with sa12's IsTranslucent over every snapshot", std::to_string(translucentMismatch) + " differ");
    check(validationErrors == 0, "D3D12 validation layer: no errors", validationErrors ? first : "");
    check(textures.lookups > 0, "textures reached the shader API through IShaderSystem::BindTexture");

    // 5. what the render target holds
    {
        size_t other = 0, firstX = 0, firstY = 0;
        for (size_t px = 0; px < static_cast<size_t>(kSize) * kSize; ++px) {
            const uint8_t* p = &pixels[px * 4];
            if (p[0] == 255 && p[1] == 0 && p[2] == 255) continue;
            if (!other++) { firstX = px % kSize; firstY = px / kSize; }
        }
        std::printf("  %zu of %d pixels differ from the clear colour, first at %zu,%zu\n", other, kSize * kSize, firstX, firstY);
    }
    std::map<std::string, std::pair<int, int>> drawnPerShader;   // shader -> {quads, quads that changed the clear colour}
    for (size_t i = 0; i < scene.size(); ++i) {
        // Ortho puts y up: grid row 0 is the bottom row of the image
        const size_t x = (i % kCells) * kCell + kCell / 2, y = (kCells - 1 - i / kCells) * kCell + kCell / 2;
        const uint8_t* p = &pixels[(y * kSize + x) * 4];
        const bool changed = !(p[0] == 255 && p[1] == 0 && p[2] == 255);
        if (i < 8) std::printf("  quad %zu centre %d %d %d %d\n", i, p[0], p[1], p[2], p[3]);
        auto& entry = drawnPerShader[scene[i].shader];
        ++entry.first;
        entry.second += changed;
    }
    int totalChanged = 0;
    for (const auto& [shaderName, counts] : drawnPerShader) {
        std::printf("  %-22s %d materials, %d changed their pixels\n", shaderName.c_str(), counts.first, counts.second);
        totalChanged += counts.second;
    }
    check(totalChanged >= static_cast<int>(scene.size() / 3), "at least a third of the materials put colour into the render target", std::to_string(totalChanged));

    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "all passed", g_failures);
    return g_failures ? 1 : 0;
}
