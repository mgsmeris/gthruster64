// Offline test of phase 4: real materials from the game's VPKs with their real textures (the texture library through
// TextureStack) and a lightmap page, bound and drawn through ShaderSystem and the immediate context to a D3D12
// render target (sa12 on this machine's adapter or WARP), with the stock stdshader_dx9.dll doing the shader work.
// The pixels are checked against what the files say. Nothing is written to the game's folder.
//   drawtest [path to GMod's bin\win64]
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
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
#include "lightmaps.h"
#include "render_context.h"
#include "queued_context.h"
#include "material_dict.h"
#include "occlusion_queries.h"
#include "parallel_draws.h"
#include "shader_system.h"
#include "shader_util.h"
#include "texture_services.h"
#include "texture_stack.h"
#include "tone_mapping.h"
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
            const g64fs::PackEntryId entry = archive->find(key);
            if (entry == g64fs::kNoPackEntry) continue;
            bytes.resize(static_cast<size_t>(archive->entrySize(entry)));
            return g64fs::readEntry(*archive, entry, reinterpret_cast<uint8_t*>(bytes.data()));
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

// The materials the pixel comparison is made on: opaque unlit materials over textures of the game, whose drawn colour
// the files themselves predict. They are served as .vmt files under materials/g64test/ on top of the game's files.
const char* const kReferenceTextures[] = {"nature/sandfloor009a", "nature/rockfloor005a", "dev/dev_measuregeneric01", "concrete/forest_road01",
                                          "concrete/concretefloor_bunker02a", "brick/brickwall003a", "nature/blendsandsand008a", "metal/metalfloor001a"};

class ReferenceVmts final : public VmtFileSource {
public:
    explicit ReferenceVmts(VpkFiles& files) : files_(files) {}
    bool read(std::string_view path, std::vector<char>& bytes) override {
        constexpr std::string_view kPrefix = "materials/g64test/unlit";
        if (path.substr(0, kPrefix.size()) != kPrefix) return files_.read(path, bytes);
        const size_t index = static_cast<size_t>(std::atoi(std::string(path.substr(kPrefix.size())).c_str()));
        if (index >= std::size(kReferenceTextures)) return false;
        const std::string text = std::string("\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"") + kReferenceTextures[index] + "\"\n}\n";
        bytes.assign(text.begin(), text.end());
        return true;
    }

private:
    VpkFiles& files_;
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

// The vtable slot a virtual method occupies, from MSVC's vcall thunk for its member pointer:
// mov rax,[rcx]; jmp qword ptr [rax+disp] (disp8 or disp32). -1 if the thunk has another shape.
template <class F>
int slotOf(F method) {
    void* code;
    std::memcpy(&code, &method, sizeof code);
    auto* b = static_cast<const unsigned char*>(code);
    for (int hop = 0; hop < 2 && b[0] == 0xE9; ++hop) {   // incremental-link jumps
        int32_t relative;
        std::memcpy(&relative, b + 1, 4);
        b += 5 + relative;
    }
    if (b[0] != 0x48 || b[1] != 0x8B || b[2] != 0x01 || b[3] != 0xFF) return -1;
    if (b[4] == 0x20) return 0;
    if (b[4] == 0x60) return b[5] / 8;
    if (b[4] == 0xA0) {
        int32_t displacement;
        std::memcpy(&displacement, b + 5, 4);
        return displacement / 8;
    }
    return -1;
}

// A proxy that counts its binds, as client.dll's proxies change their material's variables on every bind.
class CountingProxy final : public g64ms::IMaterialProxy {
public:
    bool Init(g64ms::IMaterial* material, g64ms::KeyValues*) override { material_ = material; return true; }
    void OnBind(void* boundObject) override { ++binds; lastObject = boundObject; }
    void Release() override { ++releases; }
    g64ms::IMaterial* GetMaterial() override { return material_; }
    int binds = 0;
    int releases = 0;
    void* lastObject = nullptr;

private:
    g64ms::IMaterial* material_ = nullptr;
};

class CountingProxyFactory final : public g64ms::IMaterialProxyFactory {
public:
    g64ms::IMaterialProxy* CreateProxy(const char*) override { return nullptr; }
    void DeleteProxy(g64ms::IMaterialProxy* proxy) override { proxy->Release(); }
};

constexpr int kCells = 8;

struct Scene {
    std::string shader;
    Material* material;
    std::string baseTexture;   // the $basetexture name as the .vmt gave it
};

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const bool verbose = argc > 1 && !std::strcmp(argv[1], "--list");
    const std::string bin = argc > 1 && !verbose ? argv[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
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
    // The material system's IShaderUtil reaches the shader API through the factory it is connected with.
    static ShaderUtil* utilForFactory = nullptr;
    check(manager->Connect([](const char* name, int* returnCode) -> void* {
              if (returnCode) *returnCode = 0;
              return !std::strcmp(name, SHADER_UTIL_INTERFACE_VERSION) ? static_cast<void*>(utilForFactory) : nullptr;
          }) && manager->Init() == INIT_OK,
          "device manager connected (with IShaderUtil) and initialised");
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
    LightmapPages lightmaps(*api);
    ShaderUtil util(config, lightmaps);
    util.setShaderApi(api);
    utilForFactory = &util;

    // 2. textures and shader DLLs
    std::printf("textures\n");
    std::vector<std::string> searchPaths = {root + "\\garrysmod"};
    for (const char* pack : {"garrysmod\\garrysmod_dir.vpk", "garrysmod\\fallbacks_dir.vpk", "sourceengine\\hl2_misc_dir.vpk",
                             "sourceengine\\hl2_textures_dir.vpk", "sourceengine\\hl2_pak_dir.vpk"})
        searchPaths.push_back(root + "\\" + pack);
    std::unique_ptr<TextureStack> stack = TextureStack::create(searchPaths);
    check(stack != nullptr, "texture library started on sa12's device");
    if (!stack) return 1;

    std::printf("shader DLLs\n");
    HMODULE vstdlib = LoadLibraryExA((bin + "\\vstdlib.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (vstdlib) g_vstdlibFactory = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(vstdlib, "CreateInterface"));
    ShaderSystem shaders(*api, *shadow, &stack->services(), hardware, &config, vstdlib ? &cvarFactory : nullptr);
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
    ReferenceVmts referenceFiles(files);
    MaterialDict dict(referenceFiles, shaders.catalog());
    dict.setShaderRuntime(&shaders);
    std::vector<std::string> names;
    for (const char* directory : {"materials/dev", "materials/brick", "materials/concrete", "materials/metal", "materials/models/props_c17",
                                  "materials/models/props_junk", "materials/sprites", "materials/effects", "materials/nature", "materials/glass",
                                  "materials/tile", "materials/wood", "materials/vgui", "materials/console", "materials/models/props_combine",
                                  "materials/models/props_lab", "materials/models/props_debris"})
        files.collect(directory, names.size() + 40, names);
    std::map<std::string, int> perShader;
    std::vector<Scene> scene;
    for (size_t i = 0; i < std::size(kReferenceTextures); ++i) {
        Material* material = dict.find("g64test/unlit" + std::to_string(i), "Other textures", false);
        if (material && !material->IsErrorMaterial() && material->shader()) scene.push_back({material->shaderName(), material, kReferenceTextures[i]});
    }
    check(scene.size() == std::size(kReferenceTextures), "the reference materials were made");
    for (const std::string& path : names) {
        if (scene.size() >= kCells * kCells) break;
        const std::string name = path.substr(10, path.size() - 14);   // without "materials/" and ".vmt"
        Material* material = dict.find(name, "Other textures", false);
        if (!material || material->IsErrorMaterial() || !material->shader()) continue;
        // the full-screen effects of materials/dev need render targets the texture library does not provide yet
        if (!isSceneShader(material->shaderName()) || perShader[material->shaderName()]++ >= 12) continue;
        Scene entry{material->shaderName(), material, ""};
        bool found = false;
        if (g64ms::IMaterialVar* var = material->FindVar("$basetexture", &found, false); found && var && var->IsDefined() && var->type() == MATERIAL_VAR_TYPE_STRING)
            entry.baseTexture = var->GetStringValue();
        scene.push_back(entry);
    }
    std::printf("  %zu materials of %zu shaders found in %zu .vmt files\n", scene.size(), perShader.size(), names.size());
    check(scene.size() >= 8 && perShader.size() >= 3, "a scene of real materials of several shaders");

    // 4. precache every material (this loads their textures), wait for the textures, and make the lightmap page
    std::printf("draws\n");
    constexpr int kSize = 512, kCell = kSize / kCells;
    intptr_t colorTarget = api->CreateTexture(kSize, kSize, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "drawtest rt", "test");
    intptr_t depthTarget = api->CreateDepthTexture(IMAGE_FORMAT_NV_DST24, kSize, kSize, "drawtest depth", true);
    check(colorTarget && depthTarget, "render target and depth buffer");
    ImmediateContext context(*api, *device);
    context.setRenderTarget(colorTarget, depthTarget);
    context.setPixelSpaceMatrices(kSize, kSize);
    for (Scene& entry : scene) context.bind(*entry.material);
    check(stack->settle(60000), "every texture of the scene loaded and published");

    constexpr int kPageSize = 256;
    lightmaps.setPageSize(kPageSize, kPageSize);
    const int rampPage = lightmaps.allocatePage();
    check(rampPage != LightmapPages::kInvalidPage, "lightmap page allocated");
    std::vector<uint8_t> ramp(static_cast<size_t>(kPageSize) * kPageSize * 4);
    for (int y = 0; y < kPageSize; ++y)
        for (int x = 0; x < kPageSize; ++x) {
            uint8_t* texel = &ramp[(static_cast<size_t>(y) * kPageSize + x) * 4];
            texel[0] = texel[1] = texel[2] = static_cast<uint8_t>(32 + x * 223 / (kPageSize - 1));   // dark on the left, bright on the right
            texel[3] = 255;
        }
    check(lightmaps.updateRect(rampPage, 0, 0, kPageSize, kPageSize, ramp.data(), 0), "lightmap page written");

    struct Pass {
        const char* name;
        int page;
        std::vector<uint8_t> pixels;
    };
    Pass passes[2] = {{"gradient lightmap", rampPage, {}}, {"white lightmap", LightmapPages::kInvalidPage, {}}};
    int expectedPasses = 0, translucentMismatch = 0;
    uint64_t drawsBefore = 0, psosBefore = 0, skippedBefore = 0, drawsAfter = 0, psosAfter = 0, skippedAfter = 0;
    const char* drawError = "";
    Sa12DrawStats(&drawsBefore, &psosBefore, &skippedBefore, &drawError);
    for (Pass& pass : passes) {
        lightmaps.setCurrentPage(pass.page);
        context.clear(255, 0, 255, 255, true, kSize, kSize);
        for (size_t i = 0; i < scene.size(); ++i) {
            Material& material = *scene[i].material;
            context.bind(material);
            const ShaderRenderState* state = material.renderState();
            if (!state) continue;
            const SnapshotGroup& group = state->groups[0];
            bool anyTranslucent = false;
            for (int p = 0; p < group.passCount; ++p) anyTranslucent |= api->IsTranslucent(group.snapshots[p]);
            if (anyTranslucent != material.IsTranslucent()) ++translucentMismatch;
            if (group.passCount == 0 || state->vertexFormat == 0) continue;
            const float cell = static_cast<float>(kCell);
            context.drawQuad(material, static_cast<float>(i % kCells) * cell + 2, static_cast<float>(i / kCells) * cell + 2, cell - 4, cell - 4);
            expectedPasses += group.passCount;
        }
        pass.pixels.resize(static_cast<size_t>(kSize) * kSize * 4);
        context.readPixels(0, 0, kSize, kSize, pass.pixels.data());
    }
    Sa12DrawStats(&drawsAfter, &psosAfter, &skippedAfter, &drawError);
    char first[300];
    const int validationErrors = Sa12DebugErrors(first, sizeof first);
    std::printf("  %llu quads, %d passes expected, sa12 drew %llu with %llu new pipelines, %llu skipped; %llu snapshots taken; %llu texture handles imported, %llu retargeted\n",
                static_cast<unsigned long long>(context.drawCalls()), expectedPasses, static_cast<unsigned long long>(drawsAfter - drawsBefore),
                static_cast<unsigned long long>(psosAfter - psosBefore), static_cast<unsigned long long>(skippedAfter - skippedBefore),
                static_cast<unsigned long long>(shaders.snapshotsTaken()), static_cast<unsigned long long>(stack->imports()),
                static_cast<unsigned long long>(stack->retargets()));
    check(context.drawCalls() >= 8, "materials drew");
    check(drawsAfter - drawsBefore == static_cast<uint64_t>(expectedPasses), "sa12 drew exactly one call per pass of each material's snapshots");
    check(skippedAfter == skippedBefore && !*drawError, "no draw was skipped by sa12", drawError);
    check(translucentMismatch == 0, "Material::IsTranslucent agrees with sa12's IsTranslucent over every snapshot", std::to_string(translucentMismatch) + " differ");
    check(validationErrors == 0, "D3D12 validation layer: no errors", validationErrors ? first : "");
    check(stack->imports() > 0, "textures reached the shader API as imported resources");

    // 5. what the render target holds, against what the files say
    const auto cellMean = [&](const std::vector<uint8_t>& pixels, size_t index, int firstColumn, int columns, double mean[3]) {
        // Ortho puts y up: grid row 0 is the bottom row of the image
        const int x0 = static_cast<int>(index % kCells) * kCell + 2, y0 = (kCells - 1 - static_cast<int>(index / kCells)) * kCell + 2;
        mean[0] = mean[1] = mean[2] = 0;
        int count = 0;
        for (int y = y0; y < y0 + kCell - 4; ++y)
            for (int x = x0 + firstColumn; x < x0 + firstColumn + columns; ++x, ++count)
                for (int c = 0; c < 3; ++c) mean[c] += pixels[(static_cast<size_t>(y) * kSize + x) * 4 + c];
        for (int c = 0; c < 3; ++c) mean[c] /= count;
    };
    const auto isClear = [](const double mean[3]) { return mean[0] > 254 && mean[1] < 1 && mean[2] > 254; };
    const auto brightness = [](const double mean[3]) { return (mean[0] + mean[1] + mean[2]) / 3; };

    std::map<std::string, std::array<int, 4>> perShaderResult;   // quads, left the clear colour, black, textured
    int unlitCompared = 0, unlitAgree = 0, lightmapPairs = 0, lightmapDarker = 0, lightmapRamps = 0, lightmapRampsRising = 0;
    const int span = kCell - 4;
    for (size_t i = 0; i < scene.size(); ++i) {
        double gradient[3], white[3], left[3], right[3];
        cellMean(passes[0].pixels, i, 0, span, gradient);
        cellMean(passes[1].pixels, i, 0, span, white);
        cellMean(passes[0].pixels, i, 0, span / 4, left);
        cellMean(passes[0].pixels, i, span - span / 4, span / 4, right);
        auto& result = perShaderResult[scene[i].shader];
        ++result[0];
        if (verbose) std::printf("  quad %zu %s (%s) base %s%s: %.0f %.0f %.0f\n", i, scene[i].material->GetName(), scene[i].shader.c_str(), scene[i].baseTexture.c_str(),
                                 !scene[i].baseTexture.empty() && stack->failed(scene[i].baseTexture.c_str()) ? " [failed to load]" : "", white[0], white[1], white[2]);
        if (isClear(white)) { ++result[1]; continue; }
        if (brightness(white) < 3) { ++result[2]; std::printf("  black: %s (%s) base %s\n", scene[i].material->GetName(), scene[i].shader.c_str(), scene[i].baseTexture.c_str()); continue; }
        ++result[3];
        if (lower(scene[i].shader) == "unlitgeneric" && !scene[i].baseTexture.empty() && !scene[i].material->IsTranslucent()) {
            float expected[4];
            if (stack->averageColour(scene[i].baseTexture.c_str(), expected)) {
                ++unlitCompared;
                double worst = 0;
                for (int c = 0; c < 3; ++c) worst = (std::max)(worst, std::abs(white[c] - expected[c] * 255.0));
                if (worst <= 40) ++unlitAgree;
                else std::printf("  unlit differs: %s base %s drawn %.0f %.0f %.0f file %.0f %.0f %.0f\n", scene[i].material->GetName(), scene[i].baseTexture.c_str(),
                                 white[0], white[1], white[2], expected[0] * 255, expected[1] * 255, expected[2] * 255);
            }
        }
        if (lower(scene[i].shader) == "lightmappedgeneric") {
            ++lightmapPairs;
            lightmapDarker += brightness(gradient) < brightness(white);
            ++lightmapRamps;
            lightmapRampsRising += brightness(right) > brightness(left) * 1.5;
        }
    }
    int totalTextured = 0;
    for (const auto& [shaderName, counts] : perShaderResult) {
        std::printf("  %-22s %d materials: %d left the clear colour unchanged, %d black, %d with colour\n", shaderName.c_str(), counts[0], counts[1], counts[2], counts[3]);
        totalTextured += counts[3];
    }
    check(totalTextured >= static_cast<int>(scene.size() / 2), "at least half of the materials put colour into the render target", std::to_string(totalTextured));
    check(unlitCompared >= 3 && unlitAgree * 10 >= unlitCompared * 8, "UnlitGeneric quads match their files' average colour (within 40/255)",
          std::to_string(unlitAgree) + " of " + std::to_string(unlitCompared));
    check(lightmapPairs >= 3 && lightmapDarker == lightmapPairs, "LightmappedGeneric quads are darker with the gradient page than with white",
          std::to_string(lightmapDarker) + " of " + std::to_string(lightmapPairs));
    check(lightmapRamps >= 3 && lightmapRampsRising * 10 >= lightmapRamps * 8, "LightmappedGeneric quads follow the lightmap's gradient (right quarter brighter than left)",
          std::to_string(lightmapRampsRising) + " of " + std::to_string(lightmapRamps));

    // 6. the render context: GMod's 199-slot vtable, binds with proxies, state forwarded to the shader API
    std::printf("render context\n");
    {
        OcclusionQueries rcQueries(*api);
        RenderContext rc({*api, *device, context, lightmaps, util, stack->services(), rcQueries});
        struct Anchor { const char* name; int found; int expected; };
        using Ctx = g64ms::IMatRenderContext;
        const Anchor anchors[] = {
            {"BeginRender", slotOf(&Ctx::BeginRender), 0},
            {"SetRenderTarget", slotOf(&Ctx::SetRenderTarget), 4},
            {"CullMode", slotOf(&Ctx::CullMode), 38},
            {"CreateStaticMesh", slotOf(&Ctx::CreateStaticMesh), 52},
            {"DestroyStaticMesh", slotOf(&Ctx::DestroyStaticMesh), 53},
            {"SetFloatRenderingParameter", slotOf(&Ctx::SetFloatRenderingParameter), 112},
            {"SetStencilEnable", slotOf(&Ctx::SetStencilEnable), 115},
            {"BeginBatch", slotOf(&Ctx::BeginBatch), 141},
            {"GetCallQueue", slotOf(&Ctx::GetCallQueue), 145},
            {"SetShadowDepthBiasFactors", slotOf(&Ctx::SetShadowDepthBiasFactors), 153},
            {"FogMaxDensity", slotOf(&Ctx::FogMaxDensity), 165},
            {"GetCurrentMaterial", slotOf(&Ctx::GetCurrentMaterial), 166},
            {"GetCurrentProxy", slotOf(&Ctx::GetCurrentProxy), 168},
            {"LockRenderData", slotOf(&Ctx::LockRenderData), 183},
            {"Knob", slotOf(&Ctx::Knob), 190},
            {"OverrideAlphaWriteEnable", slotOf(&Ctx::OverrideAlphaWriteEnable), 191},
            {"ClearBuffersObeyStencilEx", slotOf(&Ctx::ClearBuffersObeyStencilEx), 193},
            {"OverrideTextureFilter", slotOf(&Ctx::OverrideTextureFilter), 194},
            {"GetFogMaxDensity", slotOf(&Ctx::GetFogMaxDensity), 198},
        };
        int wrongSlots = 0;
        for (const Anchor& anchor : anchors)
            if (anchor.found != anchor.expected) {
                ++wrongSlots;
                std::printf("    %s is slot %d, GMod's is %d\n", anchor.name, anchor.found, anchor.expected);
            }
        check(wrongSlots == 0, "IMatRenderContext slots agree with the stock context's anchors (docs/gmod-materialsystem.md section 5)");

        static CountingProxy proxy;   // the material holds them until the dictionary is destroyed, after this block
        static CountingProxyFactory proxyFactory;
        Material* probe = scene[0].material;
        probe->addProxy(&proxy, &proxyFactory);
        int boundObject = 0;
        rc.BeginRender();
        rc.Bind(probe, &boundObject);
        rc.Bind(probe, nullptr);
        rc.EndRender();
        check(proxy.binds == 2 && proxy.lastObject == nullptr && rc.GetCurrentMaterial() == static_cast<g64ms::IMaterial*>(probe) && rc.renderDepth() == 0,
              "Bind runs the material's proxies before binding it and GetCurrentMaterial reports the material");
        rc.FogMode(MATERIAL_FOG_LINEAR);
        rc.FogColor3f(1.0f, 0.5f, 0.0f);
        unsigned char fog[3] = {};
        rc.GetFogColor(fog);
        check(rc.GetFogMode() == MATERIAL_FOG_LINEAR && fog[0] == 255 && fog[1] == 128 && fog[2] == 0, "fog state goes through the shader API and comes back");
        rc.FogMode(MATERIAL_FOG_NONE);
        rc.Viewport(1, 2, 30, 40);
        int vx = 0, vy = 0, vw = 0, vh = 0;
        rc.GetViewport(vx, vy, vw, vh);
        check(vx == 1 && vy == 2 && vw == 30 && vh == 40, "Viewport and GetViewport");
        rc.Viewport(0, 0, kSize, kSize);
        void* data = rc.LockRenderData(64);
        check(data && rc.IsRenderData(data), "LockRenderData hands out memory IsRenderData recognises");
        rc.UnlockRenderData(data);
        rc.BindLightmapTexture(nullptr);   // still outside the immediate context
        check(rc.unsupportedCalls().size() == 1, "a call that needs a later phase is reported once", rc.unsupportedCalls().empty() ? "" : rc.unsupportedCalls()[0]);
    }

    // 6b. the same scene drawn through the immediate context and through the queued context, inline and on the render thread
    std::printf("queued render context\n");
    {
        OcclusionQueries queries(*api);
        ToneMapping toneMapping(*hardware, nullptr);
        RenderContext executor({*api, *device, context, lightmaps, util, stack->services(), queries});
        int backWidth = 0, backHeight = 0;
        device->GetBackBufferDimensions(backWidth, backHeight);
        lightmaps.setCurrentPage(LightmapPages::kInvalidPage);
        const auto drawScene = [&](g64ms::IMatRenderContext& ctx) {
            ctx.ClearColor4ub(255, 0, 255, 255);
            ctx.ClearBuffers(true, true, false);
            for (size_t i = 0; i < scene.size(); ++i) {
                Material& material = *scene[i].material;
                const ShaderRenderState* state = material.renderState();
                if (!state || state->groups[0].passCount == 0 || state->vertexFormat == 0) continue;
                const float cell = static_cast<float>(kCell);
                ctx.Bind(static_cast<g64ms::IMaterial*>(&material), nullptr);
                drawQuadInMesh(*ctx.GetDynamicMesh(true, nullptr, nullptr, nullptr), material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED,
                               static_cast<float>(i % kCells) * cell + 2, static_cast<float>(i / kCells) * cell + 2, cell - 4, cell - 4);
            }
            // a static mesh made, drawn and destroyed in the frame, in the top right corner
            Material& first = *scene[0].material;
            const VertexFormat_t format = first.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
            ctx.Bind(static_cast<g64ms::IMaterial*>(&first), nullptr);
            if (IMesh* mesh = ctx.CreateStaticMesh(format, "drawtest", static_cast<g64ms::IMaterial*>(&first))) {
                drawQuadInMesh(*mesh, format, kSize - 60.0f, 4.0f, 50.0f, 50.0f);
                ctx.DestroyStaticMesh(mesh);
            }
        };

        uint64_t beforeDraws = 0, beforePsos = 0, beforeSkipped = 0;
        const auto statsDraws = [&]() {
            uint64_t draws = 0, psos = 0, skipped = 0;
            const char* error = "";
            Sa12DrawStats(&draws, &psos, &skipped, &error);
            return draws;
        };
        (void)beforePsos;
        (void)beforeSkipped;
        std::vector<uint8_t> direct(static_cast<size_t>(kSize) * kSize * 4), viaQueue(direct.size()), viaThread(direct.size()), viaSync(direct.size());

        beforeDraws = statsDraws();
        drawScene(executor);
        context.readPixels(0, 0, kSize, kSize, direct.data());
        const uint64_t directDraws = statsDraws() - beforeDraws;
        std::vector<uint8_t> directAgain(direct.size());
        drawScene(executor);
        context.readPixels(0, 0, kSize, kSize, directAgain.data());
        check(directAgain == direct, "drawing the scene twice through the immediate context gives the same pixels");

        uint64_t inlineDraws = 0, threadedDraws = 0;
        for (const bool threaded : {false, true}) {
            g64ms::RenderQueue queue({&executor, 2, threaded});
            g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
            beforeDraws = statsDraws();
            for (int frame = 0; frame < 3; ++frame) {
                drawScene(queued);
                queued.endFrame();
            }
            queued.finish();
            (threaded ? threadedDraws : inlineDraws) = (statsDraws() - beforeDraws) / 3;
            context.readPixels(0, 0, kSize, kSize, (threaded ? viaThread : viaQueue).data());
            if (threaded) {
                queued.ReadPixels(0, 0, kSize, kSize, viaSync.data(), IMAGE_FORMAT_RGBA8888);
                check(viaSync == viaThread, "ReadPixels through the queued context returns what the immediate context reads");
            }
            const g64ms::RenderQueueStats stats = queue.stats();
            std::printf("  %s: %llu frames, %llu commands, %llu buffers, game thread waited %llu times\n", threaded ? "threaded" : "inline",
                        static_cast<unsigned long long>(stats.framesExecuted), static_cast<unsigned long long>(stats.commandsExecuted),
                        static_cast<unsigned long long>(stats.buffersExecuted), static_cast<unsigned long long>(stats.gameWaits));
            check(stats.framesExecuted == 3, "every queued frame was executed");
            check(queued.unsupportedCalls().empty(), "the scene needs nothing the queued context cannot do",
                  queued.unsupportedCalls().empty() ? "" : queued.unsupportedCalls()[0]);

            // getters answer from the game thread's shadow and agree with what the shader API holds after the frames ran
            queued.MatrixMode(MATERIAL_MODEL);
            queued.LoadIdentity();
            queued.Translate(1.0f, 2.0f, 3.0f);
            queued.Rotate(30.0f, 0.0f, 0.0f, 1.0f);
            queued.MatrixMode(MATERIAL_VIEW);
            queued.LoadIdentity();
            queued.Translate(-5.0f, 6.0f, 7.0f);
            queued.Viewport(3, 4, 100, 50);
            queued.FogMode(MATERIAL_FOG_LINEAR);
            queued.FogColor3f(1.0f, 0.5f, 0.0f);
            ::VMatrix shadowModel, shadowView, apiModel, apiView;
            queued.GetMatrix(MATERIAL_MODEL, &shadowModel);
            queued.GetMatrix(MATERIAL_VIEW, &shadowView);
            Vector shadowCamera;
            queued.GetWorldSpaceCameraPosition(&shadowCamera);
            queued.finish();
            executor.GetMatrix(MATERIAL_MODEL, &apiModel);
            executor.GetMatrix(MATERIAL_VIEW, &apiView);
            Vector apiCamera;
            executor.GetWorldSpaceCameraPosition(&apiCamera);
            check(!std::memcmp(shadowModel.Base(), apiModel.Base(), 64) && !std::memcmp(shadowView.Base(), apiView.Base(), 64) &&
                      shadowCamera == apiCamera,
                  "matrices and the camera position read from the game thread equal the shader API's after the frame ran");
            int vx = 0, vy = 0, vw = 0, vh = 0, ax = 0, ay = 0, aw = 0, ah = 0;
            queued.GetViewport(vx, vy, vw, vh);
            executor.GetViewport(ax, ay, aw, ah);
            unsigned char shadowFog[3], apiFog[3];
            queued.GetFogColor(shadowFog);
            executor.GetFogColor(apiFog);
            check(vx == ax && vy == ay && vw == aw && vh == ah && !std::memcmp(shadowFog, apiFog, 3) && queued.GetFogMode() == executor.GetFogMode(),
                  "viewport and fog read from the game thread equal the executor's");
            queued.FogMode(MATERIAL_FOG_NONE);
            queued.finish();
            // the state the next run draws with
            context.setViewport({0, 0, kSize, kSize});
            context.setPixelSpaceMatrices(kSize, kSize);
        }
        check(directDraws > 0 && inlineDraws == directDraws && threadedDraws == directDraws, "the queued frames made the same sa12 draw calls as the immediate context",
              std::to_string(directDraws) + " / " + std::to_string(inlineDraws) + " / " + std::to_string(threadedDraws));
        size_t differ = 0, differInline = 0, differThreaded = 0;
        int minX = kSize, minY = kSize, maxX = -1, maxY = -1;
        for (size_t i = 0; i < direct.size(); ++i) {
            differInline += direct[i] != viaQueue[i];
            differThreaded += direct[i] != viaThread[i];
            differ += direct[i] != viaQueue[i] || direct[i] != viaThread[i];
            if (direct[i] != viaQueue[i] || direct[i] != viaThread[i]) {
                const int x = static_cast<int>(i / 4 % kSize), y = static_cast<int>(i / 4 / kSize);
                minX = (std::min)(minX, x);
                maxX = (std::max)(maxX, x);
                minY = (std::min)(minY, y);
                maxY = (std::max)(maxY, y);
            }
        }
        if (differ) std::printf("  differing bytes: %zu inline, %zu threaded, in x %d..%d y %d..%d\n", differInline, differThreaded, minX, maxX, minY, maxY);
        check(differ == 0, "the pixels drawn through the queued context, inline and on the render thread, equal the immediate context's", std::to_string(differ) + " bytes differ");
        size_t drawn = 0;
        for (size_t i = 0; i < direct.size(); i += 4) drawn += direct[i] != 255 || direct[i + 1] != 0 || direct[i + 2] != 255;
        check(drawn > 1000, "the compared scene is not empty", std::to_string(drawn) + " pixels differ from the clear colour");
        const int validation = Sa12DebugErrors(first, sizeof first);
        check(validation == 0, "D3D12 validation layer: no errors from the queued frames", validation ? first : "");
    }

    // 6c. a scene of many draws through the queued context, its runs recorded on worker threads with copies of the shader DLL
    // (docs/parallel-draw-recording.md): the pixels and sa12's draw count equal those of the render thread alone
    std::printf("parallel draw recording\n");
    {
        OcclusionQueries queries(*api);
        ToneMapping toneMapping(*hardware, nullptr);
        RenderContext executor({*api, *device, context, lightmaps, util, stack->services(), queries});
        int backWidth = 0, backHeight = 0;
        device->GetBackBufferDimensions(backWidth, backHeight);
        lightmaps.setCurrentPage(rampPage);
        std::vector<Material*> drawable;
        for (Scene& entry : scene) {
            const ShaderRenderState* state = entry.material->renderState();
            if (state && state->groups[0].passCount > 0 && state->vertexFormat != 0) drawable.push_back(entry.material);
        }
        constexpr int kGrid = 24;   // 576 quads a frame, each a bind and a draw
        const auto drawMany = [&](g64ms::IMatRenderContext& ctx) {
            ctx.ClearColor4ub(255, 0, 255, 255);
            ctx.ClearBuffers(true, true, false);
            const float cell = static_cast<float>(kSize) / kGrid;
            for (int i = 0; i < kGrid * kGrid; ++i) {
                Material& material = *drawable[static_cast<size_t>(i) % drawable.size()];
                ctx.Bind(static_cast<g64ms::IMaterial*>(&material), nullptr);
                drawQuadInMesh(*ctx.GetDynamicMesh(true, nullptr, nullptr, nullptr), material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED,
                               static_cast<float>(i % kGrid) * cell + 1, static_cast<float>(i / kGrid) * cell + 1, cell - 2, cell - 2);
            }
        };
        const auto statsDraws = [] {
            uint64_t draws = 0, psos = 0, skipped = 0;
            const char* error = "";
            Sa12DrawStats(&draws, &psos, &skipped, &error);
            return draws;
        };
        const auto render = [&](g64ms::BufferExecutor* parallel, std::vector<uint8_t>& pixels) {
            g64ms::RenderQueue queue({&executor, 2, true, parallel});
            g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
            const uint64_t before = statsDraws();
            for (int frame = 0; frame < 3; ++frame) {
                drawMany(queued);
                queued.endFrame();
            }
            queued.finish();
            pixels.resize(static_cast<size_t>(kSize) * kSize * 4);
            context.readPixels(0, 0, kSize, kSize, pixels.data());
            return statsDraws() - before;
        };
        check(drawable.size() >= 4, "materials to draw many times");

        // The render thread alone first: it makes the pipelines, samplers and texture bindings the workers then only read.
        std::vector<uint8_t> alone, withWorkers;
        const uint64_t aloneDraws = render(nullptr, alone);
        wchar_t exePath[MAX_PATH];
        const DWORD exeLength = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring copies(exePath, exeLength);
        copies = copies.substr(0, copies.find_last_of(L'\\')) + L"\\shadercopies";
        std::unique_ptr<ParallelDraws> parallel = ParallelDraws::create(ParallelDrawsParts{
            *api, *device, lightmaps, util, config, stack->services(), queries, nullptr, hardware, shaders, nullptr, executor, copies, 3, 40});
        check(parallel != nullptr && parallel->workers() == 3, "three draw workers with their own copies of stdshader_dx9.dll");
        if (parallel) {
            const uint64_t parallelDraws = render(parallel.get(), withWorkers);
            const ParallelDraws::Totals totals = parallel->totals();
            std::printf("  %llu draws on the workers, %llu on the render thread, %llu runs, %llu dropped%s%s\n",
                        static_cast<unsigned long long>(totals.workerDraws), static_cast<unsigned long long>(totals.renderThreadDraws),
                        static_cast<unsigned long long>(totals.runs), static_cast<unsigned long long>(totals.dropped),
                        totals.lastHazard ? ", last hazard: " : "", totals.lastHazard ? totals.lastHazard : "");
            check(totals.runs >= 3 && totals.dropped == 0 && totals.workerDraws >= 3u * kGrid * kGrid, "every frame's run was recorded on the workers",
                  totals.lastHazard ? totals.lastHazard : "");
            check(parallelDraws == aloneDraws, "the workers made the same sa12 draw calls as the render thread alone",
                  std::to_string(aloneDraws) + " / " + std::to_string(parallelDraws));
            size_t differ = 0;
            for (size_t i = 0; i < alone.size(); ++i) differ += alone[i] != withWorkers[i];
            check(differ == 0, "the pixels recorded by 3 workers equal the render thread's alone", std::to_string(differ) + " bytes differ");
            size_t drawn = 0;
            for (size_t i = 0; i < alone.size(); i += 4) drawn += alone[i] != 255 || alone[i + 1] != 0 || alone[i + 2] != 255;
            check(drawn > 10000, "the compared scene is not empty", std::to_string(drawn) + " pixels drawn");
            const int validation = Sa12DebugErrors(first, sizeof first);
            check(validation == 0, "D3D12 validation layer: no errors from the workers' lists", validation ? first : "");

            // 6d. runs dropped in the middle of a slice every other frame (a material at an alpha it was never drawn with, a vertex
            // format no pipeline was made for) and kept in the others, between draws the render thread makes alone before and after
            // them. The workers go first, so that their runs meet the new states; then the render thread alone draws the same frames.
            // Pixels, draw calls and the textures marked bound for streaming must be the same, and neither a dropped run nor a kept
            // one may leave anything behind that shows in the frames after it.
            std::printf("parallel runs dropped mid-slice\n");
            auto& streaming = static_cast<StreamingTextureServices&>(stack->services());
            constexpr int kMixedFrames = 6, kMixedGrid = 20;
            const float mixedCell = static_cast<float>(kSize) / kMixedGrid;
            const auto mixedQuad = [&](g64ms::IMatRenderContext& ctx, int i, size_t materialOffset) {
                Material& material = *drawable[(static_cast<size_t>(i) + materialOffset) % drawable.size()];
                ctx.Bind(static_cast<g64ms::IMaterial*>(&material), nullptr);
                drawQuadInMesh(*ctx.GetDynamicMesh(true, nullptr, nullptr, nullptr), material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED,
                               static_cast<float>(i % kMixedGrid) * mixedCell + 1, static_cast<float>(i / kMixedGrid) * mixedCell + 1,
                               mixedCell - 2, mixedCell - 2);
            };
            // A material drawn with an alpha it was never drawn with: a modulation group whose snapshots are not taken yet.
            const auto fadedQuad = [&](g64ms::IMatRenderContext& ctx, int i, Material& material) {
                material.AlphaModulate(0.5f);
                ctx.Bind(static_cast<g64ms::IMaterial*>(&material), nullptr);
                material.AlphaModulate(1.0f);
                drawQuadInMesh(*ctx.GetDynamicMesh(true, nullptr, nullptr, nullptr), material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED,
                               static_cast<float>(i % kMixedGrid) * mixedCell + 3, static_cast<float>(i / kMixedGrid) * mixedCell + 3,
                               mixedCell - 6, mixedCell - 6);
            };
            // A dynamic mesh with streams the material's format lacks: an input layout and pipeline not made yet.
            const auto widerQuad = [&](g64ms::IMatRenderContext& ctx, int i, VertexFormat_t extra) {
                Material& material = *drawable[static_cast<size_t>(i) % drawable.size()];
                const VertexFormat_t format = (material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED) | extra;
                ctx.Bind(static_cast<g64ms::IMaterial*>(&material), nullptr);
                drawQuadInMesh(*ctx.GetDynamicMeshEx(format, true, nullptr, nullptr, nullptr), format,
                               static_cast<float>(i % kMixedGrid) * mixedCell + 3, static_cast<float>(i / kMixedGrid) * mixedCell + 3,
                               mixedCell - 6, mixedCell - 6);
            };
            // A static mesh made, filled and drawn in the frame.
            const auto staticQuad = [&](g64ms::IMatRenderContext& ctx, int i) {
                Material& material = *drawable[static_cast<size_t>(i) % drawable.size()];
                const VertexFormat_t format = material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
                ctx.Bind(static_cast<g64ms::IMaterial*>(&material), nullptr);
                if (IMesh* mesh = ctx.CreateStaticMesh(format, "drawtest", static_cast<g64ms::IMaterial*>(&material))) {
                    drawQuadInMesh(*mesh, format, static_cast<float>(i % kMixedGrid) * mixedCell + 3,
                                   static_cast<float>(i / kMixedGrid) * mixedCell + 3, mixedCell - 6, mixedCell - 6);
                    ctx.DestroyStaticMesh(mesh);
                }
            };
            const VertexFormat_t widerFormats[] = {VERTEX_SPECULAR, VERTEX_COLOR | VERTEX_SPECULAR, VERTEX_SPECULAR | VERTEX_TANGENT_S | VERTEX_TANGENT_T};
            const auto drawMixed = [&](g64ms::IMatRenderContext& ctx, int frame) {
                ctx.ClearColor4ub(255, 0, 255, 255);
                ctx.ClearBuffers(true, true, false);
                for (int i = 0; i < 20; ++i) mixedQuad(ctx, i, 5);   // too few for a run: the render thread's
                ctx.PushRenderTargetAndViewport();
                ctx.PopRenderTargetAndViewport();
                for (int i = 20; i < kMixedGrid * kMixedGrid - 40; ++i) {
                    mixedQuad(ctx, i, static_cast<size_t>(frame));
                    if (frame % 2 == 0 && i == 150) fadedQuad(ctx, i, *drawable[static_cast<size_t>(frame / 2) % drawable.size()]);
                    if (frame % 2 == 0 && i == 230) widerQuad(ctx, i, widerFormats[frame / 2 % 3]);
                }
                ctx.PushRenderTargetAndViewport();
                ctx.PopRenderTargetAndViewport();
                for (int i = kMixedGrid * kMixedGrid - 40; i < kMixedGrid * kMixedGrid; ++i) mixedQuad(ctx, i, 11);
                staticQuad(ctx, kMixedGrid * kMixedGrid - 1);
            };
            struct Mixed {
                std::vector<std::vector<uint8_t>> frames;
                uint64_t draws = 0, boundMarks = 0;
            };
            const auto renderMixed = [&](g64ms::BufferExecutor* executorOfRuns) {
                Mixed out;
                context.setRenderTarget(0, 0);   // the queued context's target stack starts at the back buffer
                context.setViewport({0, 0, kSize, kSize});
                g64ms::RenderQueue queue({&executor, 2, true, executorOfRuns});
                g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
                for (int frame = 0; frame < kMixedFrames; ++frame) {
                    stack->beginFrame();
                    const uint64_t draws = statsDraws(), marks = streaming.boundMarks();
                    drawMixed(queued, frame);
                    queued.endFrame();
                    queued.finish();
                    out.draws += statsDraws() - draws;
                    out.boundMarks += streaming.boundMarks() - marks;
                    out.frames.emplace_back(static_cast<size_t>(kSize) * kSize * 4);
                    context.readPixels(0, 0, kSize, kSize, out.frames.back().data());
                }
                return out;
            };
            const ParallelDraws::Totals beforeMixed = parallel->totals();
            const Mixed mixedWorkers = renderMixed(parallel.get());
            const Mixed mixedAlone = renderMixed(nullptr);
            const ParallelDraws::Totals afterMixed = parallel->totals();
            const uint64_t mixedRuns = afterMixed.runs - beforeMixed.runs, mixedDropped = afterMixed.dropped - beforeMixed.dropped;
            std::printf("  %llu runs kept, %llu dropped%s%s\n", static_cast<unsigned long long>(mixedRuns), static_cast<unsigned long long>(mixedDropped),
                        afterMixed.lastHazard ? ", last hazard: " : "", afterMixed.lastHazard ? afterMixed.lastHazard : "");
            check(mixedDropped >= 3 && mixedRuns >= 3, "runs were dropped and kept in turn", std::to_string(mixedRuns) + " kept, " + std::to_string(mixedDropped) + " dropped");
            std::string mixedDiffer;
            for (int frame = 0; frame < kMixedFrames; ++frame) {
                size_t bytes = 0;
                for (size_t i = 0; i < mixedAlone.frames[static_cast<size_t>(frame)].size(); ++i)
                    bytes += mixedAlone.frames[static_cast<size_t>(frame)][i] != mixedWorkers.frames[static_cast<size_t>(frame)][i];
                if (bytes) mixedDiffer += "frame " + std::to_string(frame) + ": " + std::to_string(bytes) + " bytes; ";
            }
            check(mixedDiffer.empty(), "every frame with runs dropped and kept equals the render thread's alone", mixedDiffer);
            check(mixedWorkers.draws == mixedAlone.draws, "the same sa12 draw calls with dropped runs as alone",
                  std::to_string(mixedAlone.draws) + " / " + std::to_string(mixedWorkers.draws));
            check(mixedWorkers.boundMarks == mixedAlone.boundMarks && mixedAlone.boundMarks > 0,
                  "the textures marked bound for streaming are the same with workers as alone",
                  std::to_string(mixedAlone.boundMarks) + " / " + std::to_string(mixedWorkers.boundMarks));
            const int mixedValidation = Sa12DebugErrors(first, sizeof first);
            check(mixedValidation == 0, "D3D12 validation layer: no errors with runs dropped", mixedValidation ? first : "");
            parallel.reset();
            context.setRenderTarget(colorTarget, depthTarget);
        }
        lightmaps.setCurrentPage(LightmapPages::kInvalidPage);
        context.setViewport({0, 0, kSize, kSize});
        context.setPixelSpaceMatrices(kSize, kSize);
    }

    // 7. the shader's per-material cache is released with the material's render state
    {
        const uint64_t releasedBefore = shaders.contextsReleased();
        for (Scene& entry : scene) entry.material->RefreshPreservingMaterialVars();   // uncaches, then precaches again
        check(shaders.contextsReleased() > releasedBefore, "uncaching materials releases the shaders' per-material caches (CBasePerMaterialContextData)",
              std::to_string(shaders.contextsReleased() - releasedBefore) + " released");
        context.bind(*scene[0].material);
        check(scene[0].material->shaderReady(), "a material precaches again after its caches were released");
    }

    stack->releaseUnusedHandles();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "all passed", g_failures);
    return g_failures ? 1 : 0;
}
