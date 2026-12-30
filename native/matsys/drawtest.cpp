// Offline test of phase 4: real materials from the game's VPKs with their real textures (the texture library through
// TextureStack) and a lightmap page, bound and drawn through ShaderSystem and the immediate context to a D3D12
// render target (sa12 on this machine's adapter or WARP), with the stock stdshader_dx9.dll doing the shader work.
// The pixels are checked against what the files say. Nothing is written to the game's folder.
//   drawtest [path to GMod's bin\win64]
//   drawtest --bare   a nearly empty material of every shader, on every path (bare_shaders_test.h)
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "gamesdk/console_interface.h"
#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishadershadow.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/materialsystem_config.h"
#include "materialsystem/imesh.h"

#include "bare_shaders_test.h"
#include "diag.h"
#include "immediate_context.h"
#include "lightmaps.h"
#include "render_context.h"
#include "queued_context.h"
#include "queued_mesh.h"
#include "material_dict.h"
#include "far_impostor_test.h"
#include "kept_vertices_test.h"
#include "sky_coverage_test.h"
#include "occluded_props.h"
#include "occlusion_queries.h"
#include "parallel_draws.h"
#include "sa12/gpu_passes.h"
#include "sa12/group_tally.h"
#include "shader_system.h"
#include "shader_util.h"
#include "software_occlusion.h"
#include "texture_services.h"
#include "texture_stack.h"
#include "tone_mapping.h"
#include "var_block.h"
#include "vpk.h"

extern "C" uint64_t Sa12GpuPassTotals(sa12::GpuPassTotals* out);
extern "C" void Sa12SampleGpuPasses(uint32_t passesEvery, uint32_t shadingEvery);
extern "C" void* Sa12CreateInterface(const char* name, int* rc);
extern "C" void Sa12SetLog(void (*log)(const char*), void* stockFactory);
extern "C" void Sa12SetGameRoot(const wchar_t* root);
extern "C" int Sa12DebugErrors(char* first, size_t n);
extern "C" void Sa12DrawStats(uint64_t* draws, uint64_t* pipelines, uint64_t* skipped, const char** lastError);
extern "C" void Sa12SetInstancing(bool on);
extern "C" bool Sa12SamplerOf(intptr_t handle, D3D12_SAMPLER_DESC* out);
extern "C" uint64_t Sa12UploadBlocksMade();
extern "C" void Sa12GroupDraws(bool on);
extern "C" void Sa12GroupTotals(sa12::GroupTotals* out);
extern "C" void Sa12SampleGroups(uint32_t every);
extern "C" void Sa12InstancingStats(uint64_t* held, uint64_t* instancedDraws, uint64_t* instances);
extern "C" void Sa12LiveState(int* compiling, int* queued, int* shaders, int* pipelines, char* now, size_t nowSize);
extern "C" void Sa12SetOccludedProps(bool on);
extern "C" void Sa12SetRenderScale(int percent);
extern "C" void Sa12RenderScaleStats(uint64_t* scenes, uint64_t* depthPasses, uint32_t* width, uint32_t* height);
extern "C" void Sa12SetSoftwareOcclusion(bool on);
extern "C" const G64Core* G64CoreGet();
extern "C" uint64_t Sa12SkyCoverageMadeLate();
extern "C" void Sa12SceneEffectStats(uint64_t*, uint64_t*, bool*, bool*);
extern "C" void Sa12OccluderStats(uint64_t* recorded, uint64_t* fromSamples);
extern "C" void Sa12OccluderRefusals(uint64_t* sceneEnded, uint64_t* foreignDepth);
extern "C" void Sa12SetImageQuality(bool antiAlias, bool mipBias, bool shadowRes, bool ssao, bool softShadows, bool hdrTonemap, bool reversedZ);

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
    void collect(const std::string& directory, size_t limit, std::vector<std::string>& out, const char* extension = ".vmt") const {
        for (const auto& archive : archives_) collectIn(*archive, directory, limit, out, extension);
    }

private:
    static void collectIn(const g64fs::VpkArchive& archive, const std::string& directory, size_t limit, std::vector<std::string>& out, const char* extension) {
        archive.forEachInDirectory(directory, [&](std::string_view leaf, bool isDirectory) {
            if (out.size() >= limit) return;
            const std::string path = directory + "/" + std::string(leaf);
            if (isDirectory) collectIn(archive, path, limit, out, extension);
            else if (path.size() > 4 && path.compare(path.size() - 4, 4, extension) == 0) out.push_back(path);
        });
    }
    std::vector<std::shared_ptr<g64fs::VpkArchive>> archives_;
};

// The materials the pixel comparison is made on: opaque unlit materials over textures of the game, whose drawn colour
// the files themselves predict. They are served as .vmt files under materials/g64test/ on top of the game's files, with the
// model materials of the instanced props test (g64test/prop#: VertexLitGeneric over the first of those textures). kAlphaTestedProp
// is alpha tested: its draws bind another D9Fixed buffer than those of the others, which they take turns with.
constexpr size_t kAlphaTestedProp = 1;
const char* const kReferenceTextures[] = {"nature/sandfloor009a", "nature/rockfloor005a", "dev/dev_measuregeneric01", "concrete/forest_road01",
                                          "concrete/concretefloor_bunker02a", "brick/brickwall003a", "nature/blendsandsand008a", "metal/metalfloor001a"};

class ReferenceVmts final : public VmtFileSource {
public:
    explicit ReferenceVmts(VpkFiles& files) : files_(files) {}
    // Served as materials/g64test/first#.vmt, in the order given: unlit materials whose textures nothing has drawn with yet.
    std::vector<std::string> firstTextures;
    std::map<std::string, std::string> given;    // whole files, by path
    bool read(std::string_view path, std::vector<char>& bytes) override {
        if (const auto file = given.find(std::string(path)); file != given.end()) {
            bytes.assign(file->second.begin(), file->second.end());
            return true;
        }
        constexpr std::string_view kPrefix = "materials/g64test/unlit", kPropPrefix = "materials/g64test/prop";
        if (path == "materials/g64test/animated.vmt") {
            constexpr std::string_view kAnimated = "\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"effects/breenscreen_static01_\"\n\t\"$frame\" 0\n}\n";
            bytes.assign(kAnimated.begin(), kAnimated.end());
            return true;
        }
        // materials/g64test/shader_<name>.vmt: that shader with nothing but a base texture
        constexpr std::string_view kOfShader = "materials/g64test/shader_";
        if (path.substr(0, kOfShader.size()) == kOfShader) {
            const std::string shader(path.substr(kOfShader.size(), path.size() - kOfShader.size() - 4));
            const std::string text = "\"" + shader + "\"\n{\n\t\"$basetexture\" \"nature/sandfloor009a\"\n}\n";
            bytes.assign(text.begin(), text.end());
            return true;
        }
        constexpr std::string_view kFirstPrefix = "materials/g64test/first";
        if (path.substr(0, kFirstPrefix.size()) == kFirstPrefix) {
            const size_t first = static_cast<size_t>(std::atoi(std::string(path.substr(kFirstPrefix.size())).c_str()));
            if (first >= firstTextures.size()) return false;
            const std::string unlit = "\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"" + firstTextures[first] + "\"\n}\n";
            bytes.assign(unlit.begin(), unlit.end());
            return true;
        }
        const bool prop = path.substr(0, kPropPrefix.size()) == kPropPrefix;
        if (!prop && path.substr(0, kPrefix.size()) != kPrefix) return files_.read(path, bytes);
        const size_t index = static_cast<size_t>(std::atoi(std::string(path.substr(prop ? kPropPrefix.size() : kPrefix.size())).c_str()));
        if (index >= std::size(kReferenceTextures)) return false;
        const char* const alphaTest = index == kAlphaTestedProp ? "\t\"$alphatest\" \"1\"\n\t\"$alphatestreference\" \"0.3\"\n" : "";
        const std::string text = prop ? std::string("\"VertexLitGeneric\"\n{\n\t\"$basetexture\" \"") + kReferenceTextures[index] + "\"\n\t\"$model\" \"1\"\n" + alphaTest + "}\n"
                                      : std::string("\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"") + kReferenceTextures[index] + "\"\n}\n";
        bytes.assign(text.begin(), text.end());
        return true;
    }

private:
    VpkFiles& files_;
};

// ---- the engine's ICvar as the shader DLLs use it: they look up mat_color_projection, which engine.dll registers, and read its value

constexpr size_t kCvarSlots = 40, kRegisterSlot = 6, kFindVarSlot = 13, kConVarParent = 0x38 / 8, kConVarWords = 24;
void* g_colorProjection[kConVarWords] = {};      // a ConVar with the value 0: its parent is itself, all else null
void* answerNothing() { return nullptr; }
void* findVar() { return g_colorProjection; }
std::set<std::string> g_registered;               // the names the shader DLLs registered
void registerCommand(void*, void* command) { g_registered.insert(static_cast<const char* const*>(command)[3]); }   // ConCommandBase::m_pszName

void* cvarFactory(const char* name, int* returnCode) {
    static void* slots[kCvarSlots];
    static void** cvar = slots;
    std::fill(std::begin(slots), std::end(slots), reinterpret_cast<void*>(&answerNothing));
    slots[kRegisterSlot] = reinterpret_cast<void*>(&registerCommand);
    slots[kFindVarSlot] = reinterpret_cast<void*>(&findVar);
    g_colorProjection[kConVarParent] = g_colorProjection;
    const bool known = !std::strcmp(name, "VEngineCvar004");
    if (returnCode) *returnCode = known ? 0 : 1;
    return known ? &cvar : nullptr;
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

// What a variable without a texture answers with, as the material system gives it: the error texture. No local cubemap is bound.
class Fallbacks final : public g64ms::TextureFallbacks {
public:
    explicit Fallbacks(TextureServices& textures) : error_(textures.load("error", "Other textures", 0)) { SetTextureFallbacks(this); }
    ~Fallbacks() { SetTextureFallbacks(nullptr); }
    Fallbacks(const Fallbacks&) = delete;
    Fallbacks& operator=(const Fallbacks&) = delete;
    g64ms::ITexture* localCubemap() override { return nullptr; }
    g64ms::ITexture* errorTexture() override { return error_; }
    g64ms::ITexture* defaultCubemap() override { return nullptr; }
    g64ms::ITexture* startingCubemap() override { return nullptr; }
    void reflectivity(g64ms::ITexture*, float&, float&, float&) override {}
    const char* textureName(g64ms::ITexture* texture) override { return reinterpret_cast<g64tex::gmod::ITexture*>(texture)->GetName(); }

private:
    g64ms::ITexture* error_;
};

constexpr int kCells = 8;

struct Scene {
    std::string shader;
    Material* material;
    std::string baseTexture;   // the $basetexture name as the .vmt gave it
};

// Two triangles a cell over a rectangle of the plane z = 0, each cell with corners of its own, as the world's surfaces: a static
// mesh's vertices and the indices that draw it.
std::vector<uint16_t> fillWallMesh(IMesh& mesh, VertexFormat_t format, float x, float y, float width, float height, int columns, int rows) {
    MeshDesc_t desc;
    const int cells = columns * rows;
    mesh.SetPrimitiveType(MATERIAL_TRIANGLES);
    mesh.LockMesh(cells * 4, 0, desc);
    std::vector<uint16_t> indices;
    for (int cell = 0; cell < cells; ++cell) {
        for (int corner = 0; corner < 4; ++corner) {
            const int column = cell % columns + (corner == 1 || corner == 2), row = cell / columns + (corner >= 2);
            const int vertex = cell * 4 + corner;
            const float u = static_cast<float>(column) / static_cast<float>(columns), v = static_cast<float>(row) / static_cast<float>(rows);
            const auto at = [&](auto* base, int stride) { return reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(base) + vertex * stride); };
            const float position[3] = {x + u * width, y + v * height, 0.0f}, normal[3] = {0.0f, 0.0f, 1.0f};
            std::memcpy(at(desc.m_pPosition, desc.m_VertexSize_Position), position, sizeof position);
            if (desc.m_VertexSize_Normal && !(format & VERTEX_FORMAT_COMPRESSED)) std::memcpy(at(desc.m_pNormal, desc.m_VertexSize_Normal), normal, sizeof normal);
            if (desc.m_VertexSize_Color) std::memset(at(desc.m_pColor, desc.m_VertexSize_Color), 0xFF, 4);
            for (int t = 0; t < 2; ++t)
                if (desc.m_VertexSize_TexCoord[t]) {
                    float* coordinate = at(desc.m_pTexCoord[t], desc.m_VertexSize_TexCoord[t]);
                    coordinate[0] = u;
                    coordinate[1] = v;
                }
        }
        // clockwise seen from +z
        const auto first = static_cast<uint16_t>(cell * 4);
        for (const int corner : {0, 3, 2, 0, 2, 1}) indices.push_back(static_cast<uint16_t>(first + corner));
    }
    mesh.UnlockMesh(cells * 4, 0, desc);
    return indices;
}

// The range of a static mesh's triangles the game draws in a view: indices written into a dynamic mesh over the static vertices.
void drawIndexed(g64ms::IMatRenderContext& context, IMesh* vertices, const std::vector<uint16_t>& indices) {
    IMesh* mesh = context.GetDynamicMesh(false, vertices, nullptr, nullptr);
    MeshDesc_t desc;
    mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
    mesh->LockMesh(0, static_cast<int>(indices.size()), desc);
    for (size_t i = 0; i < indices.size(); ++i) desc.m_pIndices[i] = static_cast<unsigned short>(indices[i] + desc.m_nFirstVertex);
    mesh->UnlockMesh(0, static_cast<int>(indices.size()), desc);
    mesh->Draw();
}

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const bool verbose = argc > 1 && !std::strcmp(argv[1], "--list");
    if (argc > 1 && !std::strcmp(argv[1], "--bare")) return bareshaderstest::runAll();
    const bool bare = argc > 3 && !std::strcmp(argv[1], "--bare-from");
    const std::string bin = argc > 1 && !verbose && !bare ? argv[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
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
    const Fallbacks fallbacks(stack->services());

    std::printf("shader DLLs\n");
    ShaderSystem shaders(*api, *shadow, &stack->services(), hardware, &config, &cvarFactory);
    std::string error;
    if (bare)   // as the material system loads them; stdshader_dx9 is next, and the game's own replaces shaders of all of them
        for (const wchar_t* dll : {L"\\stdshader_dbg.dll", L"\\stdshader_dx6.dll", L"\\stdshader_dx7.dll", L"\\stdshader_dx8.dll"})
            check(shaders.loadShaderDll(std::wstring(bin.begin(), bin.end()) + dll, error), "a shader DLL of an older level loaded", error);
    check(shaders.loadShaderDll(std::wstring(bin.begin(), bin.end()) + L"\\stdshader_dx9.dll", error), "stdshader_dx9.dll loaded and connected", error);
    check(g_registered.contains("r_waterforceexpensive"), "the shader DLL's console variables are registered");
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
    if (bare) {
        check(shaders.loadShaderDll(wroot + L"\\garrysmod\\bin\\win64\\game_shader_generic_garrysmod.dll", error), "the game's shader DLL loaded", error);
        HANDLE mapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, argv[3]);
        bareshaderstest::g_progress = mapping ? static_cast<bareshaderstest::Progress*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(bareshaderstest::Progress))) : nullptr;
        if (g_failures || !bareshaderstest::g_progress) return 1;
        SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
        SetUnhandledExceptionFilter(printCrash);
        bareshaderstest::Vmts bareFiles(shaders.catalog(), files);
        MaterialDict bareDict(bareFiles, shaders.catalog());
        bareDict.setShaderRuntime(&shaders);
        ImmediateContext context(*api, *device);
        OcclusionQueries queries(*api);
        ToneMapping toneMapping(*hardware, nullptr);
        RenderContext executor({*api, *device, context, lightmaps, util, stack->services(), queries});
        shaders.setLocalCubemapSource(&util);
        util.setTextures(&stack->services());
        util.setRenderTargetSource(&executor);
        int backWidth = 0, backHeight = 0;
        device->GetBackBufferDimensions(backWidth, backHeight);
        context.setRenderTarget(0, 0);
        context.setViewport({0, 0, backWidth, backHeight});
        context.setPixelSpaceMatrices(backWidth, backHeight);
        wchar_t exePath[MAX_PATH];
        std::wstring copies(exePath, GetModuleFileNameW(nullptr, exePath, MAX_PATH));
        copies = copies.substr(0, copies.find_last_of(L'\\')) + L"\\shadercopies";
        std::unique_ptr<ParallelDraws> parallel = ParallelDraws::create(ParallelDrawsParts{
            *api, *device, lightmaps, util, config, stack->services(), queries, nullptr, hardware, shaders, nullptr, executor, copies, 2, 40});
        if (!parallel) return 1;
        bareshaderstest::Test({bareDict, shaders, executor, context, stack->services(), queries, toneMapping, *device, *parallel, [&] { stack->settle(60000); }, backWidth, backHeight})
            .runFrom(std::atoi(argv[2]));
        std::printf("  %llu worker draws, %llu runs, %llu dropped\n", static_cast<unsigned long long>(parallel->totals().workerDraws),
                    static_cast<unsigned long long>(parallel->totals().runs), static_cast<unsigned long long>(parallel->totals().dropped));
        bareshaderstest::g_progress->finished = true;
        std::fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 0);
    }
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
            // As stock (materialsystem 0x100D0): a fade or $translucent makes a material translucent whatever its snapshots blend.
            const bool expected = anyTranslucent || material.GetAlphaModulation() < 1.0f || material.GetMaterialVarFlag(g64ms::MATERIAL_VAR_TRANSLUCENT);
            if (expected != material.IsTranslucent()) ++translucentMismatch;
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
    check(translucentMismatch == 0, "Material::IsTranslucent agrees with sa12's IsTranslucent over every snapshot, the alpha and $translucent", std::to_string(translucentMismatch) + " differ");
    check(validationErrors == 0, "D3D12 validation layer: no errors", validationErrors ? first : "");
    check(stack->imports() > 0, "textures reached the shader API as imported resources");
    {
        g64ms::TextureServices& textures = stack->services();
        g64ms::ITexture* wall = textures.load("brick/brickwall001a", "World textures", 0);
        check(stack->settle(60000), "a wall texture loaded");
        const auto filterWith = [&](bool trilinear, int anisotropicLevel) {
            const intptr_t handle = textures.apiHandle(wall, 0, 0);
            stack->setFiltering(trilinear, anisotropicLevel);
            api->SetAnisotropicLevel(anisotropicLevel);
            D3D12_SAMPLER_DESC sampler = {};
            return Sa12SamplerOf(handle, &sampler) ? sampler.Filter : D3D12_FILTER_MIN_MAG_MIP_POINT;
        };
        check(filterWith(false, 1) == D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT && filterWith(false, 8) == D3D12_FILTER_ANISOTROPIC &&
                  filterWith(true, 1) == D3D12_FILTER_MIN_MAG_MIP_LINEAR,
              "a loaded texture follows the game's filtering mode");
        textures.release(wall);

        g64ms::ITexture* grass = textures.load("gm_construct/grass1", "World textures", 0);   // it has the anisotropic flag
        check(stack->settle(60000), "a ground texture loaded");
        api->SetAnisotropicLevel(1);
        D3D12_SAMPLER_DESC sampler = {};
        check(Sa12SamplerOf(textures.apiHandle(grass, 0, 0), &sampler) && sampler.Filter == D3D12_FILTER_ANISOTROPIC && sampler.MaxAnisotropy == 4,
              "a texture with the anisotropic flag is filtered four times without a filtering mode");
        textures.release(grass);

        g64ms::RenderTargetRequest request;
        request.width = request.height = 64;
        g64ms::ITexture* target = stack->createRenderTarget("_rt_drawtest_fresh", "RenderTargets", request);
        std::vector<uint8_t> fresh(64 * 64 * 4);
        context.setRenderTarget(textures.apiHandle(target, 0, 0), 0);
        context.readPixels(0, 0, 64, 64, fresh.data());
        context.setRenderTarget(colorTarget, depthTarget);
        bool opaqueBlack = true;
        for (size_t i = 0; i < fresh.size(); ++i) opaqueBlack &= fresh[i] == (i % 4 == 3 ? 255 : 0);
        check(opaqueBlack, "a render target nothing has drawn into is opaque black");
        textures.release(target);
    }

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

    // 6a. what a material's first bind costs the game thread: a block of its variables' copies is made; later binds fill a spare one
    {
        const auto captureAll = [&] {
            const auto start = std::chrono::steady_clock::now();
            for (const Scene& entry : scene) g64ms::VarBlock::capture(*entry.material, stack->services())->release();
            return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / static_cast<double>(scene.size());
        };
        size_t variables = 0, wrong = 0;
        for (const Scene& entry : scene) variables += entry.material->varCount();
        const double firstUs = captureAll(), laterUs = captureAll();
        for (const Scene& entry : scene) {
            g64ms::VarBlock* block = g64ms::VarBlock::capture(*entry.material, stack->services());
            for (size_t i = 0; i < block->size(); ++i) {
                const g64ms::IMaterialVar& copy = *block->params()[i];
                const g64ms::MaterialVar& source = *entry.material->varAt(i);
                wrong += std::strcmp(copy.GetName(), source.GetName()) != 0 || copy.GetNameAsSymbol() != source.GetNameAsSymbol() || copy.type() != source.type() ||
                         std::strcmp(copy.GetStringValue(), source.GetStringValue()) != 0;
            }
            block->release();
        }
        std::printf("  a material's variables copied (%zu on average): %.1f us the first time, %.1f us later\n", variables / scene.size(), firstUs, laterUs);
        check(wrong == 0, "the copies have the names, symbols, types and texts of the variables", std::to_string(wrong) + " differ");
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
            Material& first = *scene[0].material;
            const VertexFormat_t format = first.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
            ctx.Bind(static_cast<g64ms::IMaterial*>(&first), nullptr);
            // a dynamic mesh filled three times and drawn in ranges, then whole twice, then filled again, below the static mesh
            IMesh* batches = ctx.GetDynamicMesh(true, nullptr, nullptr, nullptr);
            for (int quad = 0; quad < 3; ++quad) fillQuadMesh(*batches, format, kSize - 60.0f, 60.0f + 24.0f * static_cast<float>(quad), 20.0f, 20.0f);
            batches->Draw(6, 6);
            batches->Draw(0, 6);
            batches->Draw();
            batches->Draw(12, 6);
            fillQuadMesh(*batches, format, kSize - 30.0f, 60.0f, 20.0f, 20.0f);
            batches->Draw();
            // a static mesh made, drawn and destroyed in the frame, in the top right corner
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
            // The first run in each frame slot takes no longer than later ones: what a worker needs is made before it (docs/long-frames.md)
            {
                const uint64_t blocksBefore = Sa12UploadBlocksMade();
                g64ms::RenderQueue queue({&executor, 2, false, parallel.get()});
                g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
                std::array<double, 9> frameMs{};
                for (double& ms : frameMs) {
                    const auto start = std::chrono::steady_clock::now();
                    drawMany(queued);
                    queued.endFrame();
                    queued.finish();
                    ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                    device->Present();
                }
                std::printf("  frames from the workers' first run on:");
                for (const double ms : frameMs) std::printf(" %.2f", ms);
                std::printf(" ms\n");
                const uint64_t blocksMade = Sa12UploadBlocksMade() - blocksBefore;
                check(parallel->totals().runs >= frameMs.size() && blocksMade == 0, "the workers' first runs make no upload memory", std::to_string(blocksMade) + " blocks made");
            }
            // The first frame of a new place: every draw has a texture nothing was drawn with. Their handles are made before the run,
            // which is kept, and the picture is the one the render thread alone draws of it.
            {
                constexpr size_t kFirstTextures = 192;
                std::vector<std::string> paths;
                for (const char* directory : {"materials/nature", "materials/concrete", "materials/brick", "materials/wood", "materials/metal", "materials/tile"})
                    files.collect(directory, paths.size() + kFirstTextures / 6, paths, ".vtf");
                for (const std::string& path : paths) referenceFiles.firstTextures.push_back(path.substr(10, path.size() - 14));
                std::vector<Material*> first;
                for (size_t i = 0; i < referenceFiles.firstTextures.size(); ++i) {
                    Material* material = dict.find("g64test/first" + std::to_string(i), "Other textures", false);
                    if (!material || material->IsErrorMaterial()) continue;
                    material->Precache();
                    first.push_back(material);
                }
                stack->settle(60000);
                std::vector<Material*> known = drawable;
                const auto frameOf = [&](g64ms::BufferExecutor* workers, std::vector<uint8_t>& pixels) {
                    g64ms::RenderQueue queue({&executor, 2, false, workers});
                    g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
                    const auto start = std::chrono::steady_clock::now();
                    drawMany(queued);
                    queued.endFrame();
                    queued.finish();
                    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                    pixels.resize(static_cast<size_t>(kSize) * kSize * 4);
                    context.readPixels(0, 0, kSize, kSize, pixels.data());
                    return ms;
                };
                const ParallelDraws::Totals before = parallel->totals();
                const uint64_t importsBefore = stack->imports();
                std::vector<uint8_t> newPlace, again, byRenderThread;
                drawable = first;
                const double firstMs = frameOf(parallel.get(), newPlace);
                const uint64_t made = stack->imports() - importsBefore;
                const ParallelDraws::Totals after = parallel->totals();
                const double laterMs = frameOf(parallel.get(), again);
                frameOf(nullptr, byRenderThread);
                drawable = known;
                std::printf("  the first frame with %zu new textures (%llu handles made): %.2f ms, the next %.2f ms; %llu runs, %llu cut, %llu dropped\n", first.size(),
                            static_cast<unsigned long long>(made), firstMs, laterMs, static_cast<unsigned long long>(after.runs - before.runs),
                            static_cast<unsigned long long>(after.cut - before.cut), static_cast<unsigned long long>(after.dropped - before.dropped));
                check(made > first.size() / 2 && after.runs > before.runs && after.cut == before.cut && after.dropped == before.dropped,
                      "a run with textures nothing was drawn with is kept whole", after.lastHazard ? after.lastHazard : "");
                check(newPlace == byRenderThread, "its first picture is the render thread's");
            }
            // the picture to compare with, drawn after those presents
            render(nullptr, alone);
            const uint64_t firstRuns = parallel->totals().runs, firstWorkerDraws = parallel->totals().workerDraws;
            // every frame's passes timed, the frames in flight read before and after
            const auto passTotals = [&] {
                for (UINT i = 0; i <= sa12::GpuTimer::Slots; ++i) device->Present();
                sa12::GpuPassTotals totals;
                Sa12GpuPassTotals(&totals);
                return totals;
            };
            Sa12SampleGpuPasses(1, 0);
            const sa12::GpuPassTotals passesBefore = passTotals();
            const uint64_t parallelDraws = render(parallel.get(), withWorkers);
            const sa12::GpuPassTotals passesAfter = passTotals();
            Sa12SampleGpuPasses(8, 64);
            uint64_t timedDraws = 0, timedTicks = 0;
            for (size_t p = 0; p < sa12::GpuPassCount; ++p) {
                timedDraws += passesAfter.draws[p] - passesBefore.draws[p];
                timedTicks += passesAfter.ticks[p] - passesBefore.ticks[p];
            }
            const ParallelDraws::Totals totals = parallel->totals();
            std::printf("  %llu draws on the workers, %llu on the render thread, %llu runs, %llu dropped%s%s\n",
                        static_cast<unsigned long long>(totals.workerDraws), static_cast<unsigned long long>(totals.renderThreadDraws),
                        static_cast<unsigned long long>(totals.runs), static_cast<unsigned long long>(totals.dropped),
                        totals.lastHazard ? ", last hazard: " : "", totals.lastHazard ? totals.lastHazard : "");
            check(totals.runs - firstRuns >= 3 && totals.dropped == 0 && totals.workerDraws - firstWorkerDraws >= 3u * kGrid * kGrid, "every frame's run was recorded on the workers",
                  totals.lastHazard ? totals.lastHazard : "");
            check(timedDraws == parallelDraws && timedTicks > 0 && passesAfter.truncated == passesBefore.truncated,
                  "the GPU time per pass has the draws of the workers' lists", std::to_string(timedDraws) + " of " + std::to_string(parallelDraws));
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

            // 6d. runs cut in the middle of a slice every other frame (a material at an alpha it was never drawn with), with draws whose
            // layout and pipeline a worker makes (a vertex format no pipeline was made for), and kept whole in the others, between draws the render thread makes alone before and after
            // them. The workers go first, so that their runs meet the new states; then the render thread alone draws the same frames.
            // Pixels, draw calls and the textures marked bound for streaming must be the same, and neither a cut run nor a kept
            // one may leave anything behind that shows in the frames after it.
            std::printf("parallel runs cut mid-slice\n");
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
            const auto renderMixed = [&](g64ms::BufferExecutor* executorOfRuns, int frames, const auto& draw, const auto& beforeFrame) {
                Mixed out;
                context.setRenderTarget(0, 0);   // the queued context's target stack starts at the back buffer
                context.setViewport({0, 0, kSize, kSize});
                g64ms::RenderQueue queue({&executor, 2, true, executorOfRuns});
                g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
                for (int frame = 0; frame < frames; ++frame) {
                    stack->beginFrame();
                    beforeFrame(frame);
                    const uint64_t draws = statsDraws(), marks = streaming.boundMarks();
                    draw(queued, frame);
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
            const auto differingFrames = [](const Mixed& a, const Mixed& b) {
                std::string differ;
                for (size_t frame = 0; frame < a.frames.size(); ++frame) {
                    size_t bytes = 0;
                    for (size_t i = 0; i < a.frames[frame].size(); ++i) bytes += a.frames[frame][i] != b.frames[frame][i];
                    if (bytes) differ += "frame " + std::to_string(frame) + ": " + std::to_string(bytes) + " bytes; ";
                }
                return differ;
            };
            const auto nothing = [](int) {};
            const Mixed mixedWorkers = renderMixed(parallel.get(), kMixedFrames, drawMixed, nothing);
            const Mixed mixedAlone = renderMixed(nullptr, kMixedFrames, drawMixed, nothing);
            const ParallelDraws::Totals afterMixed = parallel->totals();
            const uint64_t mixedRuns = afterMixed.runs - beforeMixed.runs, mixedCut = afterMixed.cut - beforeMixed.cut + afterMixed.dropped - beforeMixed.dropped;
            std::printf("  %llu runs kept whole, %llu cut%s%s\n", static_cast<unsigned long long>(mixedRuns), static_cast<unsigned long long>(mixedCut),
                        afterMixed.lastHazard ? ", last hazard: " : "", afterMixed.lastHazard ? afterMixed.lastHazard : "");
            check(mixedCut == 3 && mixedRuns >= 3, "only the untaken snapshots cut runs", std::to_string(mixedRuns) + " kept, " + std::to_string(mixedCut) + " cut");
            const std::string mixedDiffer = differingFrames(mixedAlone, mixedWorkers);
            check(mixedDiffer.empty(), "every frame with runs cut and kept equals the render thread's alone", mixedDiffer);
            check(mixedWorkers.draws == mixedAlone.draws, "the same sa12 draw calls with cut runs as alone",
                  std::to_string(mixedAlone.draws) + " / " + std::to_string(mixedWorkers.draws));
            check(mixedWorkers.boundMarks == mixedAlone.boundMarks && mixedAlone.boundMarks > 0,
                  "the textures marked bound for streaming are the same with workers as alone",
                  std::to_string(mixedAlone.boundMarks) + " / " + std::to_string(mixedWorkers.boundMarks));
            const int mixedValidation = Sa12DebugErrors(first, sizeof first);
            check(mixedValidation == 0, "D3D12 validation layer: no errors with runs cut", mixedValidation ? first : "");

            // 6d2. many frames, each cut by a hazard of a kind and at a point drawn at random (the same every time the test runs): in the
            // worker's material bind, in a shader that finds a texture not bound yet (it gets no texture, which its caches must not
            // keep), at a shader state not made, or on the replaying render thread. The draws themselves are a random mix with static
            // meshes filled in the frame, new vertex formats and materials at another alpha; workers make what those lack.
            std::printf("parallel runs cut at random points\n");
            {
                constexpr int kForcedFrames = 60, kForcedMeshes = 6, kForcedPoints = 700;
                constexpr uint32_t kForcedSeed = 20641;
                const auto drawForced = [&](g64ms::IMatRenderContext& ctx, int frame) {
                    std::mt19937 random(kForcedSeed + static_cast<uint32_t>(frame));
                    const auto pick = [&random](size_t count) { return static_cast<size_t>(random()) % count; };
                    ctx.ClearColor4ub(255, 0, 255, 255);
                    ctx.ClearBuffers(true, true, false);
                    struct Filled {
                        IMesh* mesh;
                        Material* material;
                    };
                    std::vector<Filled> meshes;
                    for (int m = 0; m < kForcedMeshes; ++m) {
                        Material& material = *drawable[pick(drawable.size())];
                        const VertexFormat_t format = material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
                        IMesh* mesh = ctx.CreateStaticMesh(format, "drawtest", static_cast<g64ms::IMaterial*>(&material));
                        fillQuadMesh(*mesh, format, static_cast<float>(pick(kSize / 2)), static_cast<float>(pick(kSize / 2)), 24.0f, 24.0f);
                        meshes.push_back({mesh, &material});
                    }
                    const size_t offset = pick(drawable.size());
                    for (int i = 0; i < kMixedGrid * kMixedGrid; ++i) {
                        mixedQuad(ctx, i, offset);
                        const size_t extra = pick(40);
                        if (extra == 0) fadedQuad(ctx, i, *drawable[pick(drawable.size())]);
                        if (extra == 1) widerQuad(ctx, i, widerFormats[pick(std::size(widerFormats))]);
                        if (extra > 1 && extra < 5) {
                            const Filled& filled = meshes[pick(meshes.size())];
                            ctx.Bind(static_cast<g64ms::IMaterial*>(filled.material), nullptr);
                            filled.mesh->Draw();
                        }
                    }
                    for (const Filled& filled : meshes) ctx.DestroyStaticMesh(filled.mesh);
                };
                ForcedHazard forced;
                std::mt19937 points(kForcedSeed);
                const auto forceNext = [&](int) {
                    constexpr DrawRunSite kSites[] = {DrawRunSite::Material, DrawRunSite::TextureBinding, DrawRunSite::ShaderState};
                    forced.site = kSites[points() % std::size(kSites)];
                    forced.countdown = static_cast<int>(points() % kForcedPoints) + 1;
                };
                const ParallelDraws::Totals beforeForced = parallel->totals();
                // A material's first fade changes how it is drawn from then on, on the render thread alone too: every one is faded first.
                renderMixed(nullptr, 1, [&](g64ms::IMatRenderContext& ctx, int) {
                    for (size_t m = 0; m < drawable.size(); ++m) fadedQuad(ctx, static_cast<int>(m), *drawable[m]);
                }, nothing);
                parallel->forceHazard(&forced);
                const Mixed forcedWorkers = renderMixed(parallel.get(), kForcedFrames, drawForced, forceNext);
                parallel->forceHazard(nullptr);
                const ParallelDraws::Totals afterForced = parallel->totals();
                const Mixed forcedAlone = renderMixed(nullptr, kForcedFrames, drawForced, nothing);
                const uint64_t whole = afterForced.runs - beforeForced.runs, cut = afterForced.cut - beforeForced.cut, dropped = afterForced.dropped - beforeForced.dropped;
                const std::string counts = std::to_string(whole) + " runs kept whole, " + std::to_string(cut) + " cut short, " + std::to_string(dropped) + " dropped; " +
                                           std::to_string(afterForced.workerDraws - beforeForced.workerDraws) + " draws on the workers, " +
                                           std::to_string(afterForced.renderThreadDraws - beforeForced.renderThreadDraws) + " on the render thread";
                std::printf("  %d frames: %s\n", kForcedFrames, counts.c_str());
                check(whole >= 10 && cut >= 10 && dropped >= 3, "runs were kept whole, cut short and dropped", counts);
                const std::string forcedDiffer = differingFrames(forcedAlone, forcedWorkers);
                check(forcedDiffer.empty(), "every frame cut at a random point equals the render thread's alone", forcedDiffer);
                check(forcedWorkers.draws == forcedAlone.draws, "the same sa12 draw calls with runs cut at random points as alone",
                      std::to_string(forcedAlone.draws) + " / " + std::to_string(forcedWorkers.draws));
                check(forcedWorkers.boundMarks == forcedAlone.boundMarks, "the same textures marked bound with runs cut at random points as alone",
                      std::to_string(forcedAlone.boundMarks) + " / " + std::to_string(forcedWorkers.boundMarks));
                const int forcedValidation = Sa12DebugErrors(first, sizeof first);
                check(forcedValidation == 0, "D3D12 validation layer: no errors with runs cut at random points", forcedValidation ? first : "");
            }

            // 6e. instanced props (docs/instanced-props.md): a quad mesh of each of three model materials drawn many times, each with
            // its own model matrix, ambient cube and place in a shared colour mesh (or none), marked as static props' model passes and
            // given their colours the way the studio services do. Grouped, they must give the pixels they give drawn one by one, on the
            // render thread alone and on the workers, with far fewer draw calls.
            std::printf("instanced props\n");
            constexpr int kPropMaterials = 3, kPropGrid = 12, kProps = kPropGrid * kPropGrid, kPropFrames = 3, kWarmFrames = 1, kQuadCorners = 4, kColorBytes = 4;
            std::vector<Material*> propMaterials;
            for (int i = 0; i < kPropMaterials; ++i) {
                Material* material = dict.find("g64test/prop" + std::to_string(i), "Model textures", false);
                if (!material || material->IsErrorMaterial() || !material->shader()) continue;
                context.bind(*material);
                propMaterials.push_back(material);
            }
            check(propMaterials.size() == kPropMaterials && stack->settle(60000), "VertexLitGeneric model materials made and their textures loaded");
            struct GroupMark {
                bool on;
            };
            struct ColorMark {
                QueuedMesh* mesh;
                QueuedMesh* colors;
                int offset;
            };
            // Sa12GroupDraws as the studio services call it around a prop's model pass, on the thread that draws it
            const auto markGroup = [](g64ms::RenderQueue& queue, bool on) {
                auto* command = queue.recording().append<GroupMark>([](void*, const void* payload) { Sa12GroupDraws(static_cast<const GroupMark*>(payload)->on); });
                command->on = on;
                queue.recording().markLast(CommandKind::State);
            };
            // a prop's colour stream as the studio services set it: on the static mesh's twin, from the thread that draws
            const auto setColors = [](g64ms::RenderQueue& queue, QueuedMesh* mesh, QueuedMesh* colors, int offset) {
                auto* command = queue.recording().append<ColorMark>([](void*, const void* payload) {
                    const auto* mark = static_cast<const ColorMark*>(payload);
                    mark->mesh->backing()->SetColorMesh(mark->colors ? mark->colors->backing() : nullptr, mark->offset);
                });
                *command = {mesh, colors, offset};
                queue.recording().markLast(CommandKind::State);
            };
            struct PropFrames {
                std::vector<uint8_t> pixels;
                uint64_t draws = 0, held = 0, instancedDraws = 0, instances = 0;
                ParallelDraws::Totals runs;   // over the counted frames
            };
            const auto instancingStats = [](uint64_t (&out)[3]) { Sa12InstancingStats(&out[0], &out[1], &out[2]); };
            // `meshPerProp`: each coloured prop has a colour mesh of its own, as the engine makes them; else all share one.
            const auto renderProps = [&](g64ms::BufferExecutor* runs, bool instanced, bool meshPerProp) {
                PropFrames out;
                Sa12SetInstancing(instanced);
                context.setRenderTarget(0, 0);
                context.setViewport({0, 0, kSize, kSize});
                g64ms::RenderQueue queue({&executor, 2, true, runs});
                g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
                std::vector<QueuedMesh*> meshes;
                for (Material* material : propMaterials) {
                    const VertexFormat_t format = material->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
                    IMesh* mesh = queued.CreateStaticMesh(format, "drawtest", static_cast<g64ms::IMaterial*>(material));
                    fillQuadMesh(*mesh, format, -0.5f, -0.5f, 1.0f, 1.0f);
                    meshes.push_back(static_cast<QueuedMesh*>(mesh));
                }
                const int propsPerMesh = meshPerProp ? 1 : kProps;
                std::vector<QueuedMesh*> colors;
                for (int first = 0; first < kProps; first += propsPerMesh) colors.push_back(static_cast<QueuedMesh*>(queued.CreateStaticMesh(VERTEX_SPECULAR, "drawtest", nullptr)));
                const auto fillColours = [&](int first) {
                    QueuedMesh* mesh = colors[static_cast<size_t>(first / propsPerMesh)];
                    MeshDesc_t desc;
                    mesh->SetPrimitiveType(MATERIAL_HETEROGENOUS);
                    mesh->LockMesh(propsPerMesh * kQuadCorners, 0, desc);
                    for (int i = 0; i < propsPerMesh * kQuadCorners; ++i) {
                        const int v = first * kQuadCorners + i;
                        uint8_t* colour = desc.m_pSpecular + static_cast<size_t>(i) * static_cast<size_t>(desc.m_VertexSize_Specular);
                        colour[0] = static_cast<uint8_t>(v * 37);
                        colour[1] = static_cast<uint8_t>(255 - v * 11);
                        colour[2] = static_cast<uint8_t>(64 + v * 5);
                        colour[3] = 255;
                    }
                    mesh->UnlockMesh(0, 0, desc);   // as the engine does for baked colours
                };
                // The engine fills each prop's mesh on the thread that has read its colours, while the game thread records.
                std::vector<std::thread> loaders;
                std::atomic<int> loading{0};
                for (int t = 0; meshPerProp && t < 2; ++t) {
                    ++loading;
                    loaders.emplace_back([&, t] {
                        for (int prop = t; prop < kProps; prop += 2) fillColours(prop);
                        --loading;
                    });
                }
                do queued.DisableAllLocalLights();
                while (loading > 0);
                for (std::thread& loader : loaders) loader.join();
                for (int first = 0; !meshPerProp && first < kProps; first += propsPerMesh) fillColours(first);
                const float cell = static_cast<float>(kSize) / kPropGrid;
                // the first frame uploads the meshes and asks for the instanced shaders and
                // pipelines; the frames after it are counted
                uint64_t drawsBefore = 0, before[3] = {}, after[3];
                for (int frame = 0; frame < kPropFrames; ++frame) {
                    if (frame == kWarmFrames) {
                        // a frame's last props stay held until something else goes on the list (here the read back; in the game
                        // the present), so the counts are taken after one
                        uint8_t pixel[4];
                        queued.finish();
                        context.readPixels(0, 0, 1, 1, pixel);
                        drawsBefore = statsDraws();
                        instancingStats(before);
                        if (runs) out.runs = parallel->totals();
                    }
                    queued.ClearColor4ub(255, 0, 255, 255);
                    queued.ClearBuffers(true, true, false);
                    queued.MatrixMode(MATERIAL_PROJECTION);
                    queued.LoadIdentity();
                    queued.Ortho(0, 0, kSize, kSize, -1, 1);
                    queued.MatrixMode(MATERIAL_VIEW);
                    queued.LoadIdentity();
                    queued.DisableAllLocalLights();
                    queued.SetNumBoneWeights(0);
                    for (int i = 0; i < kProps; ++i) {
                        // the materials interleaved, every other pair of props with its own four colours of the shared mesh
                        const size_t m = static_cast<size_t>(i % kPropMaterials);
                        const bool coloured = i / kPropMaterials % 2 == 0;
                        queued.Bind(static_cast<g64ms::IMaterial*>(propMaterials[m]), nullptr);
                        Vector4D cube[6];
                        for (int side = 0; side < 6; ++side)
                            cube[side].Init(0.2f + 0.08f * static_cast<float>((i * 7 + side) % 10), 0.3f + 0.06f * static_cast<float>(i * 3 % 11),
                                            0.25f + 0.07f * static_cast<float>((i + side * 5) % 9), 1.0f);
                        queued.SetAmbientLightCube(cube);
                        queued.MatrixMode(MATERIAL_MODEL);
                        queued.LoadIdentity();
                        queued.Translate((static_cast<float>(i % kPropGrid) + 0.5f) * cell, (static_cast<float>(i / kPropGrid) + 0.5f) * cell, 0.0f);
                        queued.Rotate(static_cast<float>(i * 23 % 90), 0.0f, 0.0f, 1.0f);
                        const float size = cell * (0.45f + 0.05f * static_cast<float>(i % 5));
                        queued.Scale(size, size, 1.0f);
                        markGroup(queue, true);
                        if (coloured) setColors(queue, meshes[m], colors[static_cast<size_t>(i / propsPerMesh)], i % propsPerMesh * kQuadCorners * kColorBytes);
                        static_cast<IMesh*>(meshes[m])->Draw();
                        if (coloured) setColors(queue, meshes[m], nullptr, 0);
                        markGroup(queue, false);
                    }
                    queued.endFrame();
                }
                queued.finish();
                out.pixels.resize(static_cast<size_t>(kSize) * kSize * 4);
                context.readPixels(0, 0, kSize, kSize, out.pixels.data());
                instancingStats(after);
                if (runs) {
                    const ParallelDraws::Totals now = parallel->totals();
                    out.runs = {now.workerDraws - out.runs.workerDraws, now.renderThreadDraws - out.runs.renderThreadDraws, now.runs - out.runs.runs,
                                now.dropped - out.runs.dropped, now.lastHazard};
                }
                out.draws = statsDraws() - drawsBefore;
                out.held = after[0] - before[0];
                out.instancedDraws = after[1] - before[1];
                out.instances = after[2] - before[2];
                for (QueuedMesh* mesh : meshes) queued.DestroyStaticMesh(mesh);
                for (QueuedMesh* mesh : colors) queued.DestroyStaticMesh(mesh);
                queued.finish();
                return out;
            };
            const uint64_t propDraws = static_cast<uint64_t>(kProps) * (kPropFrames - kWarmFrames);
            // The instanced shaders and pipelines are made in the background, the pipelines on a thread of their own that Sa12LiveState does
            // not count: drawn until every prop is an instance (a driver without the pipelines in its cache takes longer than a few frames).
            for (int attempt = 0; attempt < 200 && renderProps(nullptr, true, false).instances != propDraws; ++attempt) Sleep(10);
            for (int compiling = 1, queued = 1, shaderCount, pipelines; compiling || queued; Sleep(1)) {
                char now[2];
                Sa12LiveState(&compiling, &queued, &shaderCount, &pipelines, now, sizeof now);
            }
            const PropFrames oneByOne = renderProps(nullptr, false, false);
            const PropFrames grouped = renderProps(nullptr, true, false);
            // the workers' draws tallied: the frames between two presents are one to the tally
            Sa12SampleGroups(1);
            device->Present();
            sa12::GroupTotals tallyBefore, tally;
            Sa12GroupTotals(&tallyBefore);
            const PropFrames groupedOnWorkers = renderProps(parallel.get(), true, false);
            Sa12SampleGroups(0);
            device->Present();
            Sa12GroupTotals(&tally);
            const PropFrames ownColors = renderProps(nullptr, true, true);
            const PropFrames ownColorsOnWorkers = renderProps(parallel.get(), true, true);
            const ParallelDraws::Totals& workerRuns = groupedOnWorkers.runs;
            Sa12SetInstancing(false);
            std::printf("  %d props of %d materials, %d counted frames: %llu sa12 draws one by one; grouped %llu draws (%llu instanced, %llu instances, %llu props held) "
                        "on the render thread, %llu draws (%llu instanced, %llu instances) with workers (%llu runs kept, %llu dropped)%s%s\n",
                        kProps, kPropMaterials, kPropFrames - kWarmFrames, static_cast<unsigned long long>(oneByOne.draws), static_cast<unsigned long long>(grouped.draws),
                        static_cast<unsigned long long>(grouped.instancedDraws), static_cast<unsigned long long>(grouped.instances),
                        static_cast<unsigned long long>(grouped.held), static_cast<unsigned long long>(groupedOnWorkers.draws),
                        static_cast<unsigned long long>(groupedOnWorkers.instancedDraws), static_cast<unsigned long long>(groupedOnWorkers.instances),
                        static_cast<unsigned long long>(workerRuns.runs), static_cast<unsigned long long>(workerRuns.dropped),
                        workerRuns.dropped && workerRuns.lastHazard ? ", last hazard: " : "", workerRuns.dropped && workerRuns.lastHazard ? workerRuns.lastHazard : "");
            check(oneByOne.draws == propDraws && oneByOne.held == 0, "instancing off: one draw per prop, none held", std::to_string(oneByOne.draws));
            check(grouped.held == propDraws && grouped.instances == propDraws, "instancing on: every prop held and drawn as an instance",
                  std::to_string(grouped.held) + " held, " + std::to_string(grouped.instances) + " instances");
            check(grouped.draws * 10 <= oneByOne.draws, "grouped draws are a tenth of the props' or fewer", std::to_string(grouped.draws));
            // each worker groups its own slice of the props: up to a draw per group per worker
            check(workerRuns.runs > 0 && workerRuns.dropped == 0 && groupedOnWorkers.held == propDraws && groupedOnWorkers.draws * 5 <= oneByOne.draws,
                  "the workers recorded the props' runs and drew them grouped", std::to_string(groupedOnWorkers.draws) + " draws");
            check(tally.frames - tallyBefore.frames == 1 && tally.held - tallyBefore.held == static_cast<uint64_t>(kProps) * kPropFrames &&
                      tally.drawn - tallyBefore.drawn >= groupedOnWorkers.draws && tally.alone == tallyBefore.alone,
                  "the tally has every held draw, none of them alone", std::to_string(tally.held - tallyBefore.held) + " held in " +
                      std::to_string(tally.batches - tallyBefore.batches) + " batches, " + std::to_string(tally.drawn - tallyBefore.drawn) + " draws, " +
                      std::to_string(tally.kinds - tallyBefore.kinds) + " kinds");
            {
                using sa12::AloneBecause, sa12::BatchEnd;
                sa12::GroupTally counted, slice;
                counted.every = 1;
                counted.EndFrame();
                // {mesh, pipeline, textures, colours, draws}
                for (const sa12::GroupTally::Call& call : {sa12::GroupTally::Call{1, 1, 1, 1, 1}, {2, 1, 1, 1, 1}, {2, 2, 1, 1, 1}, {3, 1, 1, 1, 1}, {4, 1, 1, 1, 1}, {4, 1, 1, 1, 5},
                                                           {5, 1, 1, 1, 1}, {6, 1, 1, 1, 3}, {7, 1, 1, 1, 1}})
                    counted.Add(call);
                counted.EndBatch(BatchEnd::BlendedDraw);
                slice.Add({3, 1, 2, 1, 2});
                slice.Add({5, 1, 1, 2, 2});
                slice.Add({7, 1, 1, 1, 2});
                slice.EndBatch(BatchEnd::SliceBound);
                slice.Add({6, 1, 1, 1, 1});
                slice.EndBatch(BatchEnd::SliceBound);
                slice.MoveInto(counted);
                counted.EndFrame();
                std::array<uint64_t, size_t(AloneBecause::Count)> expected{};
                expected[size_t(AloneBecause::OnlyOfItsMesh)] = 1;
                expected[size_t(AloneBecause::OtherPipeline)] = 2;
                expected[size_t(AloneBecause::OtherTextures)] = 1;
                expected[size_t(AloneBecause::OtherColorBuffer)] = 1;
                expected[size_t(AloneBecause::OtherConstants)] = 1;
                expected[size_t(AloneBecause::AfterBlendedDraw)] = 2;
                check(counted.totals.alone == expected && counted.totals.batches == 3 && counted.totals.held == 22 && counted.totals.drawn == 13 && counted.totals.kinds == 10,
                      "a draw alone is counted under what kept it from its kind",
                      std::to_string(counted.totals.held) + " held, " + std::to_string(counted.totals.drawn) + " draws, " + std::to_string(counted.totals.kinds) + " kinds");
            }
            size_t groupedDiffer = 0, workersDiffer = 0, propPixels = 0;
            for (size_t i = 0; i < oneByOne.pixels.size(); ++i) {
                groupedDiffer += oneByOne.pixels[i] != grouped.pixels[i];
                workersDiffer += oneByOne.pixels[i] != groupedOnWorkers.pixels[i];
            }
            for (size_t i = 0; i < oneByOne.pixels.size(); i += 4)
                propPixels += oneByOne.pixels[i] != 255 || oneByOne.pixels[i + 1] != 0 || oneByOne.pixels[i + 2] != 255;
            check(groupedDiffer == 0, "the grouped props' pixels equal those drawn one by one", std::to_string(groupedDiffer) + " bytes differ");
            check(workersDiffer == 0, "the props grouped on the workers equal those drawn one by one", std::to_string(workersDiffer) + " bytes differ");
            check(ownColors.draws * 10 <= oneByOne.draws && ownColorsOnWorkers.draws * 5 <= oneByOne.draws,
                  "props with a colour mesh each are grouped like those sharing one", std::to_string(ownColors.draws) + " / " + std::to_string(ownColorsOnWorkers.draws) + " draws");
            check(ownColors.pixels == oneByOne.pixels && ownColorsOnWorkers.pixels == oneByOne.pixels, "their pixels equal those drawn one by one");
            check(propPixels > 10000, "the compared props are drawn", std::to_string(propPixels) + " pixels");
            const int propValidation = Sa12DebugErrors(first, sizeof first);
            check(propValidation == 0, "D3D12 validation layer: no errors from the grouped props", propValidation ? first : "");

            // 6f. occluded props (docs/hiz-occlusion.md): a wall drawn as the world (the identity model matrix), a door drawn after it
            // as a brush entity (its own model matrix: the world ends there, so the door occludes nothing), then static props behind
            // the wall, beside it (behind the door), above it, across its edge and in front of it. The camera stands still, moves a
            // unit a frame for a few frames, and stands still again. Once a capture of the wall's depth has come back, exactly the props
            // wholly behind the wall are culled while the camera stands; nothing while it moves; and the pixels equal those drawn with
            // the option off, on the render thread alone, on the workers and instanced.
            std::printf("occluded props\n");
            {
                struct OccluderProp {
                    float x, y, z, size;
                    bool behindWall;
                };
                std::vector<OccluderProp> occProps;
                // The wall spans x/z within 0.6 and y/z within 0.4 of the view axis (120 by 80 units, 100 in front of the camera).
                constexpr float kWallDistance = 100.0f, kWallWidth = 120.0f, kWallHeight = 80.0f, kPropDistance = 300.0f, kGridStep = 24.0f;
                for (int gy = -3; gy <= 3; ++gy)
                    for (int gx = -5; gx <= 5; ++gx)
                        occProps.push_back({gx * kGridStep, gy * kGridStep, -kPropDistance, 16.0f, true});
                occProps.push_back({150.0f, 0.0f, -600.0f, 20.0f, true});                      // far behind
                for (float row : {170.0f, -170.0f, 205.0f, -205.0f})   // above and below: enough draws for the workers' runs
                    for (int gx = -8; gx <= 8; ++gx) occProps.push_back({gx * 30.0f, row, -kPropDistance, 16.0f, false});
                occProps.push_back({230.0f, 0.0f, -kPropDistance, 20.0f, false});              // beside
                occProps.push_back({-230.0f, 0.0f, -kPropDistance, 20.0f, false});
                occProps.push_back({180.0f, 0.0f, -kPropDistance, 20.0f, false});              // across the wall's edge
                occProps.push_back({0.0f, 0.0f, -60.0f, 10.0f, false});                        // in front of the wall
                size_t behindCount = 0;
                for (const OccluderProp& p : occProps) behindCount += p.behindWall;

                // Frames 0 .. kMoveFrame - 1 from the origin; then the eye moves kMoveStep units along x each frame for kMovingFrames
                // frames and stands there for the rest. The world sits kEyeZ in front of the origin so that the wall needs no model matrix.
                constexpr int kOccFrames = 14, kMoveFrame = 7, kMovingFrames = 3;
                constexpr float kMoveStep = 1.0f, kEyeZ = kWallDistance;
                const auto cameraX = [&](int frame) { return kMoveStep * static_cast<float>(std::clamp(frame - kMoveFrame + 1, 0, kMovingFrames)); };
                // The door: in front of the prop beside the wall (x 230 at 300), at half its distance.
                constexpr float kDoorX = 115.0f, kDoorDistance = 150.0f, kDoorSize = 24.0f;
                Material* wallMaterial = scene[0].material;
                struct OccRun {
                    std::vector<std::vector<uint8_t>> frames;
                    std::vector<std::vector<bool>> culled;      // per frame, per prop
                    std::vector<std::vector<occlusion::Verdict>> verdicts;
                    uint64_t tested = 0, culledTotal = 0, noCapture = 0, moved = 0, edge = 0, nearOccluder = 0, disagreements = 0;
                    uint64_t overForeignDepth = 0, capturesWhileMoving = 0;
                    ParallelDraws::Totals runs;
                };
                // What a script's sky hook does between the 2D skybox and the world: sets a matrix of its own and draws a rectangle in two
                // dimensions, or draws a model that writes depth as well.
                // Question: a prop of the 3D skybox, asked about before the main view is marked
                enum class SkyHook { None, Rectangle, Model, Question };
                constexpr int kHookPixels = 40;
                Material* flatMaterial = nullptr;       // as the interface's materials: no depth test
                for (const Scene& entry : scene)
                    if (entry.material->GetMaterialVarFlag(1 << 15 /* MATERIAL_VAR_IGNOREZ */)) {
                        flatMaterial = entry.material;
                        break;
                    }
                check(flatMaterial != nullptr, "a material without a depth test in the scene");
                if (!flatMaterial) flatMaterial = wallMaterial;
                uint64_t framesUsed = 0;
                const auto renderOccluded = [&](bool occlusionOn, g64ms::BufferExecutor* runs, bool instanced, SkyHook hook = SkyHook::None, bool interfaceAfter = false) {
                    OccRun out;
                    uint64_t sceneEnded = 0, foreignBefore = 0, foreignAfter = 0;
                    Sa12OccluderRefusals(&sceneEnded, &foreignBefore);
                    Sa12SetOccludedProps(occlusionOn);
                    Sa12SetInstancing(instanced);
                    context.setRenderTarget(0, 0);
                    context.setViewport({0, 0, backWidth, backHeight});
                    g64ms::RenderQueue queue({&executor, 2, true, runs});
                    g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
                    OccludedProps occluded;
                    occluded.attach(queue, queued);
                    const occlusion::Pyramid& mirror = occluded.pyramid();   // the capture each answer came from, for its verdict
                    std::vector<QueuedMesh*> meshes;
                    for (Material* material : propMaterials) {
                        const VertexFormat_t format = material->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
                        IMesh* mesh = queued.CreateStaticMesh(format, "drawtest", static_cast<g64ms::IMaterial*>(material));
                        fillQuadMesh(*mesh, format, -0.5f, -0.5f, 1.0f, 1.0f);
                        meshes.push_back(static_cast<QueuedMesh*>(mesh));
                    }
                    const VertexFormat_t wallFormat = wallMaterial->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
                    IMesh* wall = queued.CreateStaticMesh(wallFormat, "drawtest", static_cast<g64ms::IMaterial*>(wallMaterial));
                    const std::vector<uint16_t> wallIndices = fillWallMesh(*wall, wallFormat, -0.5f * kWallWidth, -0.5f * kWallHeight, kWallWidth, kWallHeight, 1, 1);
                    const auto drawRectangle = [&](float left) {   // as cam.Start2D and surface.DrawRect
                        for (MaterialMatrixMode_t mode : {MATERIAL_PROJECTION, MATERIAL_VIEW, MATERIAL_MODEL}) {
                            queued.MatrixMode(mode);
                            queued.PushMatrix();
                            queued.LoadIdentity();
                            if (mode == MATERIAL_PROJECTION) queued.Ortho(0, 0, backWidth, backHeight, -1, 1);
                        }
                        queued.Bind(static_cast<g64ms::IMaterial*>(flatMaterial), nullptr);
                        drawQuadInMesh(*queued.GetDynamicMesh(true, nullptr, nullptr, nullptr), flatMaterial->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED, left,
                                       0.0f, kHookPixels, kHookPixels);
                        for (MaterialMatrixMode_t mode : {MATERIAL_PROJECTION, MATERIAL_VIEW, MATERIAL_MODEL}) {
                            queued.MatrixMode(mode);
                            queued.PopMatrix();
                        }
                    };
                    // the meshes' upload in a frame of its own
                    for (size_t m = 0; m < meshes.size(); ++m) {
                        queued.Bind(static_cast<g64ms::IMaterial*>(propMaterials[m]), nullptr);
                        static_cast<IMesh*>(meshes[m])->Draw();
                    }
                    queued.endFrame();
                    // frame numbers of its own: a capture of the run before must not pass for one of this run
                    for (; framesUsed > 0 && queue.frameNumber() < framesUsed + occlusion::Pyramid::MaxAgeFrames + 1;) queued.endFrame();
                    framesUsed = queue.frameNumber() + kOccFrames;
                    queued.finish();
                    if (runs) out.runs = parallel->totals();
                    const float boxMin[3] = {-0.5f, -0.5f, -0.5f}, boxMax[3] = {0.5f, 0.5f, 0.5f};
                    for (int frame = 0; frame < kOccFrames; ++frame) {
                        const uint64_t gameFrame = queue.frameNumber();
                        queued.Viewport(0, 0, backWidth, backHeight);
                        queued.ClearColor4ub(255, 0, 255, 255);
                        queued.ClearBuffers(true, true, false);
                        queued.MatrixMode(MATERIAL_PROJECTION);
                        queued.LoadIdentity();
                        queued.PerspectiveX(90.0, static_cast<double>(backWidth) / backHeight, 4.0, 4000.0);
                        queued.MatrixMode(MATERIAL_VIEW);
                        queued.LoadIdentity();
                        queued.Translate(-cameraX(frame), 0.0f, -kEyeZ);
                        queued.DisableAllLocalLights();
                        queued.SetNumBoneWeights(0);
                        // the world: the wall, drawn with the identity model matrix at z 0 (kWallDistance in front of the eye)
                        queued.MatrixMode(MATERIAL_MODEL);
                        queued.LoadIdentity();
                        if (hook == SkyHook::Question) {
                            const float far_[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -1000.0f}};
                            occluded.hidden(queued, gameFrame, boxMin, boxMax, far_, true);
                        } else if (hook != SkyHook::None) {
                            // above the wall, in front of nothing else
                            queued.Translate(0.0f, 60.0f, 0.0f);
                            queued.Scale(4.0f, 4.0f, 4.0f);
                            if (hook == SkyHook::Model) {
                                queued.Bind(static_cast<g64ms::IMaterial*>(propMaterials[0]), nullptr);
                                static_cast<IMesh*>(meshes[0])->Draw();
                            }
                            queued.LoadIdentity();
                            drawRectangle(0.0f);
                            queued.MatrixMode(MATERIAL_MODEL);
                        }
                        queued.Bind(static_cast<g64ms::IMaterial*>(wallMaterial), nullptr);
                        drawIndexed(queued, wall, wallIndices);
                        // a brush entity: the door, with a model matrix of its own (where the world ends)
                        queued.Translate(kDoorX, 0.0f, kEyeZ - kDoorDistance);
                        queued.Scale(kDoorSize, kDoorSize, 1.0f);
                        drawQuadInMesh(*queued.GetDynamicMesh(true, nullptr, nullptr, nullptr), wallFormat, -0.5f, -0.5f, 1.0f, 1.0f);
                        out.culled.emplace_back(occProps.size(), false);
                        out.verdicts.emplace_back(occProps.size(), occlusion::Verdict::NoCapture);
                        for (size_t i = 0; i < occProps.size(); ++i) {
                            const OccluderProp& p = occProps[i];
                            // as the studio services do: the capture is marked before a model's slot, the prop asked about before it is drawn
                            occluded.markCapture(queue.recording(), queued, gameFrame);
                            const float modelToWorld[3][4] = {{p.size, 0, 0, p.x}, {0, p.size, 0, p.y}, {0, 0, p.size, p.z + kEyeZ}};
                            const bool hidden = occluded.hidden(queued, gameFrame, boxMin, boxMax, modelToWorld, true);
                            float eye[3];
                            occlusion::EyeOf(queued.transforms().Top(sa12::Transforms::View).F(), eye);
                            const occlusion::Verdict verdict =
                                occlusionOn && queued.recordsSceneView() ? mirror.Test(boxMin, boxMax, modelToWorld, eye, gameFrame) : occlusion::Verdict::NoCapture;
                            out.culled.back()[i] = hidden;
                            out.verdicts.back()[i] = verdict;
                            out.disagreements += hidden != (verdict == occlusion::Verdict::Hidden);
                            switch (verdict) {
                            case occlusion::Verdict::Visible: out.tested++; break;
                            case occlusion::Verdict::Hidden: out.tested++; break;
                            case occlusion::Verdict::NoCapture: out.noCapture++; break;
                            case occlusion::Verdict::CameraMoved: out.moved++; break;
                            case occlusion::Verdict::Edge: out.edge++; break;
                            case occlusion::Verdict::NearOccluder: out.nearOccluder++; break;
                            }
                            out.culledTotal += hidden;
                            if (hidden) continue;
                            const size_t m = i % propMaterials.size();
                            queued.Bind(static_cast<g64ms::IMaterial*>(propMaterials[m]), nullptr);
                            Vector4D cube[6];
                            for (int side = 0; side < 6; ++side) cube[side].Init(0.3f + 0.1f * static_cast<float>(side), 0.5f, 0.4f + 0.05f * static_cast<float>(i % 7), 1.0f);
                            queued.SetAmbientLightCube(cube);
                            queued.MatrixMode(MATERIAL_MODEL);
                            queued.LoadIdentity();
                            queued.Translate(p.x, p.y, p.z + kEyeZ);
                            queued.Scale(p.size, p.size, p.size);
                            markGroup(queue, true);
                            static_cast<IMesh*>(meshes[m])->Draw();
                            markGroup(queue, false);
                        }
                        if (interfaceAfter) drawRectangle(static_cast<float>(backWidth - kHookPixels));
                        uint64_t capturesBeforeFrame = 0, capturesAfterFrame = 0, samples = 0;
                        Sa12OccluderStats(&capturesBeforeFrame, &samples);
                        queued.endFrame();
                        queued.finish();
                        Sa12OccluderStats(&capturesAfterFrame, &samples);
                        if (frame >= kMoveFrame && frame < kMoveFrame + kMovingFrames) out.capturesWhileMoving += capturesAfterFrame - capturesBeforeFrame;
                        out.frames.emplace_back(static_cast<size_t>(backWidth) * backHeight * 4);
                        context.readPixels(0, 0, backWidth, backHeight, out.frames.back().data());
                        // read before the present, which starts the frame that hands the finished captures to the game thread
                        device->Present();
                    }
                    if (runs) {
                        const ParallelDraws::Totals now = parallel->totals();
                        out.runs = {now.workerDraws - out.runs.workerDraws, now.renderThreadDraws - out.runs.renderThreadDraws, now.runs - out.runs.runs,
                                    now.dropped - out.runs.dropped, now.lastHazard};
                    }
                    for (QueuedMesh* mesh : meshes) queued.DestroyStaticMesh(mesh);
                    queued.DestroyStaticMesh(wall);
                    queued.finish();
                    occluded.detach(queued);
                    Sa12OccluderRefusals(&sceneEnded, &foreignAfter);
                    out.overForeignDepth = foreignAfter - foreignBefore;
                    return out;
                };
                // the scene's depth buffer made readable for the captures (at a present, once it is made), for every run alike
                Sa12SetOccludedProps(true);
                bool depthReadable = false;
                for (int wait = 0; wait < 200 && !depthReadable; ++wait) {
                    device->Present();
                    uint64_t passes = 0, tonemaps = 0;
                    bool hdr = false;
                    Sa12SceneEffectStats(&passes, &tonemaps, &depthReadable, &hdr);
                    if (!depthReadable) Sleep(5);
                }
                check(depthReadable, "the scene's depth buffer is made readable for the captures");
                uint64_t capturesBefore = 0, fromSamples = 0;
                Sa12OccluderStats(&capturesBefore, &fromSamples);
                renderOccluded(true, nullptr, false);   // the capture pass and the props' pipelines made before the runs compared
                const OccRun reference = renderOccluded(false, nullptr, false);
                const OccRun hookReference = renderOccluded(false, nullptr, false, SkyHook::Rectangle);
                struct OccCase {
                    const char* name;
                    OccRun run;
                    const OccRun* plain = nullptr;      // the same picture with the option off; null: `reference`
                };
                OccCase cases[] = {{"render thread", renderOccluded(true, nullptr, false)},
                                   {"3 workers", renderOccluded(true, parallel.get(), false)},
                                   {"instanced", renderOccluded(true, nullptr, true)},
                                   {"3 workers, instanced", renderOccluded(true, parallel.get(), true)},
                                   {"sky hook", renderOccluded(true, nullptr, false, SkyHook::Rectangle), &hookReference},
                                   {"sky hook, 3 workers", renderOccluded(true, parallel.get(), false, SkyHook::Rectangle), &hookReference},
                                   {"asked before the mark", renderOccluded(true, nullptr, false, SkyHook::Question)}};
                for (g64ms::BufferExecutor* runs : {static_cast<g64ms::BufferExecutor*>(nullptr), static_cast<g64ms::BufferExecutor*>(parallel.get())}) {
                    const OccRun model = renderOccluded(true, runs, false, SkyHook::Model);
                    check(model.culledTotal == 0 && model.overForeignDepth > 0, runs ? "a model in a sky hook hides nothing (3 workers)" : "a model in a sky hook hides nothing",
                          std::to_string(model.culledTotal) + " culled, " + std::to_string(model.overForeignDepth) + " captures refused");
                }
                // The passes over the scene run after the world: with anti-aliasing on, the picture beside the hook's own pixels is that of
                // a frame without the hook, and a rectangle drawn after the world stays as it is without the pass.
                Sa12SetImageQuality(true, false, false, false, false, false, false);
                renderOccluded(false, nullptr, false);      // until the method has its pipelines
                const OccRun smooth = renderOccluded(true, nullptr, false, SkyHook::None, true);
                const OccRun smoothHook = renderOccluded(true, nullptr, false, SkyHook::Rectangle, true);
                const OccRun smoothHookWorkers = renderOccluded(true, parallel.get(), false, SkyHook::Rectangle, true);
                Sa12SetImageQuality(false, false, false, false, false, false, false);
                const OccRun plainHook = renderOccluded(true, nullptr, false, SkyHook::Rectangle, true);
                const auto pixelsThatDiffer = [&](const OccRun& a, const OccRun& b, int top, int bottom) {
                    size_t pixels = 0;
                    const auto &p = a.frames[kMoveFrame - 1], &q = b.frames[kMoveFrame - 1];
                    for (int y = top; y < bottom; ++y)
                        for (int x = 0; x < backWidth; ++x) pixels += std::memcmp(p.data() + (static_cast<size_t>(y) * backWidth + x) * 4, q.data() + (static_cast<size_t>(y) * backWidth + x) * 4, 3) != 0;
                    return pixels;
                };
                constexpr int kMargin = 100;        // of rows: the rectangles in the corners and what is smoothed around them
                const size_t smoothedPixels = pixelsThatDiffer(smoothHook, plainHook, kMargin, backHeight - kMargin);
                check(smoothedPixels > 100, "anti-aliasing smooths the world after a sky hook's rectangle", std::to_string(smoothedPixels) + " pixels");
                const size_t hookDiffers = pixelsThatDiffer(smooth, smoothHook, kMargin, backHeight - kMargin);
                check(hookDiffers == 0, "and smooths it as without the hook", std::to_string(hookDiffers) + " pixels differ");
                const size_t workersDifferSmooth = pixelsThatDiffer(smoothHook, smoothHookWorkers, 0, backHeight);
                check(workersDifferSmooth == 0, "on the workers too", std::to_string(workersDifferSmooth) + " pixels differ");
                size_t interfaceRows = 0;
                for (int y = 0; y < backHeight; y == kHookPixels - 1 ? y = backHeight - kHookPixels : ++y) {   // in one of the two right corners
                    const size_t start = (static_cast<size_t>(y + 1) * backWidth - kHookPixels) * 4;
                    interfaceRows += std::memcmp(smoothHook.frames[kMoveFrame - 1].data() + start, plainHook.frames[kMoveFrame - 1].data() + start, kHookPixels * 4) != 0;
                }
                check(interfaceRows == 0, "the interface drawn after the world is not smoothed", std::to_string(interfaceRows) + " rows differ");
                Sa12SetOccludedProps(false);
                Sa12SetInstancing(false);
                uint64_t capturesAfter = 0;
                Sa12OccluderStats(&capturesAfter, &fromSamples);
                std::printf("  %zu props (%zu behind the wall), %d frames, the camera moving %.0f unit a frame in frames %d to %d; %llu captures recorded (%llu multisampled)\n",
                            occProps.size(), behindCount, kOccFrames, kMoveStep, kMoveFrame, kMoveFrame + kMovingFrames - 1,
                            static_cast<unsigned long long>(capturesAfter - capturesBefore),
                            static_cast<unsigned long long>(fromSamples));
                size_t referenceCulled = 0;
                for (const auto& frame : reference.culled)
                    for (bool c : frame) referenceCulled += c;
                check(referenceCulled == 0, "option off: no prop culled", std::to_string(referenceCulled));
                size_t wallPixels = 0;
                for (size_t i = 0; i < reference.frames[0].size(); i += 4)
                    wallPixels += reference.frames[0][i] != 255 || reference.frames[0][i + 1] != 0 || reference.frames[0][i + 2] != 255;
                check(wallPixels > 10000, "the wall and the props are drawn", std::to_string(wallPixels) + " pixels");
                for (const OccCase& c : cases) {
                    const OccRun& run = c.run;
                    int ready = -1;
                    for (int f = 0; f < kOccFrames && ready < 0; ++f)
                        for (occlusion::Verdict v : run.verdicts[static_cast<size_t>(f)])
                            if (v != occlusion::Verdict::NoCapture) { ready = f; break; }
                    std::printf("  %s: capture first used in frame %d; %llu tested, %llu culled; skipped %llu no capture, %llu camera moved, %llu edge, "
                                "%llu near occluder; %llu runs kept, %llu dropped%s%s\n",
                                c.name, ready, static_cast<unsigned long long>(run.tested), static_cast<unsigned long long>(run.culledTotal),
                                static_cast<unsigned long long>(run.noCapture), static_cast<unsigned long long>(run.moved), static_cast<unsigned long long>(run.edge),
                                static_cast<unsigned long long>(run.nearOccluder), static_cast<unsigned long long>(run.runs.runs),
                                static_cast<unsigned long long>(run.runs.dropped), run.runs.dropped && run.runs.lastHazard ? ", last hazard: " : "",
                                run.runs.dropped && run.runs.lastHazard ? run.runs.lastHazard : "");
                    const std::string label = std::string(" (") + c.name + ")";
                    check(ready >= 0 && ready <= 4, ("a capture is used within 4 frames" + label).c_str(), std::to_string(ready));
                    std::string wrong;
                    for (int f = (std::max)(ready, 0); f < kMoveFrame; ++f)
                        for (size_t i = 0; i < occProps.size(); ++i)
                            if (run.culled[static_cast<size_t>(f)][i] != occProps[i].behindWall)
                                wrong += "frame " + std::to_string(f) + " prop " + std::to_string(i) + (occProps[i].behindWall ? " drawn; " : " culled; ");
                    check(ready >= 0 && wrong.empty(), ("once a capture is used, the props culled are exactly those behind the wall" + label).c_str(),
                          wrong.substr(0, 300));
                    size_t movedCulled = 0, movedVerdicts = 0;
                    for (int f = kMoveFrame; f < kMoveFrame + kMovingFrames; ++f)
                        for (size_t i = 0; i < occProps.size(); ++i) {
                            movedCulled += run.culled[static_cast<size_t>(f)][i];
                            movedVerdicts += run.verdicts[static_cast<size_t>(f)][i] == occlusion::Verdict::CameraMoved;
                        }
                    check(movedCulled == 0 && movedVerdicts == occProps.size() * kMovingFrames, ("a moving camera culls nothing" + label).c_str(),
                          std::to_string(movedCulled) + " culled, " + std::to_string(movedVerdicts) + " skipped as moved");
                    std::string resumed;
                    for (size_t i = 0; i < occProps.size(); ++i)
                        if (run.culled[kOccFrames - 1][i] != occProps[i].behindWall)
                            resumed += "prop " + std::to_string(i) + (occProps[i].behindWall ? " drawn; " : " culled; ");
                    check(resumed.empty(), ("once the camera stands again, exactly the props behind the wall are culled" + label).c_str(), resumed.substr(0, 300));
                    check(run.capturesWhileMoving == 0, ("no depth is captured while the camera moves" + label).c_str(), std::to_string(run.capturesWhileMoving));
                    check(run.disagreements == 0, ("the material system's answers agree with the pyramid's verdicts" + label).c_str(),
                          std::to_string(run.disagreements));
                    std::string differ;
                    for (int f = 0; f < kOccFrames; ++f) {
                        size_t bytes = 0;
                        const auto& a = (c.plain ? *c.plain : reference).frames[static_cast<size_t>(f)];
                        const auto& b = run.frames[static_cast<size_t>(f)];
                        for (size_t i = 0; i < a.size(); ++i) bytes += a[i] != b[i];
                        if (bytes) differ += "frame " + std::to_string(f) + ": " + std::to_string(bytes) + " bytes; ";
                    }
                    check(differ.empty(), ("the pixels with culling equal those without" + label).c_str(), differ.empty() ? "0 bytes differ" : differ);
                    if (std::strstr(c.name, "workers"))
                        check(run.runs.runs > 0 && run.runs.dropped == 0, ("the workers kept their runs, none dropped" + label).c_str(),
                              std::to_string(run.runs.runs) + " kept" + (run.runs.dropped && run.runs.lastHazard ? std::string(", ") + run.runs.lastHazard : std::string()));
                }
                const int occValidation = Sa12DebugErrors(first, sizeof first);
                check(occValidation == 0, "D3D12 validation layer: no errors from the occluder captures", occValidation ? first : "");
            }

            // 6g. software occlusion (docs/software-occlusion.md): a wall of the world drawn as the engine draws it (indices of the view over a
            // static mesh, the identity model matrix), a faded pane of the same shader beside it, and a door with a matrix of its own.
            // The camera moves and turns every frame. Only props wholly behind the wall are culled, in the frames that move too, and
            // the pixels equal those drawn with the option off.
            std::printf("software occlusion\n");
            {
                Material* wallMaterial = nullptr;
                for (const Scene& entry : scene)
                    if (SoftwareOcclusion::solid(*entry.material)) {
                        wallMaterial = entry.material;
                        break;
                    }
                check(wallMaterial != nullptr, "a solid world material in the scene");
                g64ms::RenderTargetRequest sharedDepth;
                sharedDepth.width = backWidth;
                sharedDepth.height = backHeight;
                sharedDepth.sizeMode = RT_SIZE_LITERAL;
                sharedDepth.format = IMAGE_FORMAT_BGRA8888;
                sharedDepth.depthMode = MATERIAL_RT_DEPTH_SHARED;
                g64ms::ITexture* sharingTarget = stack->createRenderTarget("_rt_drawtest_shared_depth", "RenderTargets", sharedDepth);
                check(sharingTarget != nullptr, "a render target that shares the back buffer's depth");
                constexpr float kWallZ = -100.0f, kWallWidth = 120.0f, kWallHeight = 80.0f, kPropZ = -300.0f, kPropSize = 16.0f;
                constexpr float kPaneX = 80.0f, kPaneWidth = 40.0f, kDoorX = -100.0f, kDoorSize = 30.0f;
                constexpr int kFrames = 12, kKnownFrame = 1;    // the wall's triangles are learnt from frame 0
                const auto cameraX = [](int frame) { return -8.0f + 2.5f * static_cast<float>(frame); };
                const auto cameraTurn = [](int frame) { return 1.5f * static_cast<float>(frame % 5) - 3.0f; };     // degrees
                struct Place {
                    float x, y, z;
                };
                std::vector<Place> places;
                for (float y = -200.0f; y <= 200.0f; y += 25.0f)
                    for (float x = -330.0f; x <= 330.0f; x += 30.0f) places.push_back({x, y, kPropZ});
                places.push_back({0.0f, 0.0f, -60.0f});     // in front of the wall
                struct Run {
                    std::vector<std::vector<uint8_t>> frames;
                    std::vector<std::vector<bool>> culled;
                    size_t elsewhereCulled = 0;
                    size_t early = 0, earlyHidden = 0, lateFrames = 0;     // questions before the grid was there, and frames that said so
                    std::vector<double> earlyMicroseconds;                 // by view
                };
                // `late`: every worker is busy when the world ends, so the props are first asked about without a grid, as by a prop pass.
                const auto renderRun = [&](bool software, bool captures, g64ms::BufferExecutor* runs, bool late = false) {
                    Run out;
                    Sa12SetSoftwareOcclusion(software);
                    Sa12SetOccludedProps(captures);
                    context.setRenderTarget(0, 0);
                    context.setViewport({0, 0, backWidth, backHeight});
                    g64ms::RenderQueue queue({&executor, 2, true, runs});
                    g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
                    OccludedProps occluded;
                    occluded.attach(queue, queued);
                    const VertexFormat_t wallFormat = wallMaterial->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
                    IMesh* wall = queued.CreateStaticMesh(wallFormat, "drawtest", static_cast<g64ms::IMaterial*>(wallMaterial));
                    const std::vector<uint16_t> wallIndices = fillWallMesh(*wall, wallFormat, -0.5f * kWallWidth, -0.5f * kWallHeight, kWallWidth, kWallHeight, 6, 4);
                    IMesh* pane = queued.CreateStaticMesh(wallFormat, "drawtest", static_cast<g64ms::IMaterial*>(wallMaterial));
                    const std::vector<uint16_t> paneIndices = fillWallMesh(*pane, wallFormat, kPaneX, -0.5f * kWallHeight, kPaneWidth, kWallHeight, 2, 2);
                    Material* propMaterial = propMaterials[0];
                    const VertexFormat_t propFormat = propMaterial->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
                    IMesh* prop = queued.CreateStaticMesh(propFormat, "drawtest", static_cast<g64ms::IMaterial*>(propMaterial));
                    fillQuadMesh(*prop, propFormat, -0.5f, -0.5f, 1.0f, 1.0f);
                    const auto beginView = [&](int frame) {
                        queued.ClearColor4ub(255, 0, 255, 255);
                        queued.ClearBuffers(true, true, false);
                        queued.MatrixMode(MATERIAL_PROJECTION);
                        queued.LoadIdentity();
                        queued.PerspectiveX(90.0, static_cast<double>(backWidth) / backHeight, 4.0, 4000.0);
                        queued.MatrixMode(MATERIAL_VIEW);
                        queued.LoadIdentity();
                        queued.Rotate(cameraTurn(frame), 0.0f, 1.0f, 0.0f);
                        queued.Translate(-cameraX(frame), 0.0f, 0.0f);
                        queued.MatrixMode(MATERIAL_MODEL);
                        queued.LoadIdentity();
                    };
                    const float boxMin[3] = {-0.5f, -0.5f, -0.5f}, boxMax[3] = {0.5f, 0.5f, 0.5f};
                    for (int frame = 0; frame < kFrames; ++frame) {
                        const uint64_t gameFrame = queue.frameNumber();
                        queued.Viewport(0, 0, backWidth, backHeight);
                        beginView(frame);
                        queued.DisableAllLocalLights();
                        queued.SetNumBoneWeights(0);
                        // the world at z kWallZ needs vertices there: its view is moved instead, so that the model matrix stays the identity
                        queued.MatrixMode(MATERIAL_VIEW);
                        queued.Translate(0.0f, 0.0f, kWallZ);
                        queued.MatrixMode(MATERIAL_MODEL);
                        queued.Bind(static_cast<g64ms::IMaterial*>(wallMaterial), nullptr);
                        drawIndexed(queued, wall, wallIndices);
                        wallMaterial->AlphaModulate(0.5f);
                        queued.Bind(static_cast<g64ms::IMaterial*>(wallMaterial), nullptr);
                        drawIndexed(queued, pane, paneIndices);
                        wallMaterial->AlphaModulate(1.0f);
                        struct BusyWorkers {
                            std::atomic<int> running{0};
                            std::atomic<bool> released{false};
                            G64Counter jobs{};
                            static void hold(void* self) {
                                auto& busy = *static_cast<BusyWorkers*>(self);
                                busy.running.fetch_add(1);
                                while (!busy.released.load()) _mm_pause();
                            }
                        } busy;
                        const G64Core* core = G64CoreGet();
                        if (late) {
                            for (int i = 0; i < core->Workers(); ++i) core->Submit(&BusyWorkers::hold, &busy, G64_FRAME, &busy.jobs);
                            while (busy.running.load() < core->Workers()) _mm_pause();
                        }
                        // the door ends the world
                        queued.Bind(static_cast<g64ms::IMaterial*>(wallMaterial), nullptr);
                        queued.Translate(kDoorX, 0.0f, 0.0f);
                        queued.Scale(kDoorSize, kDoorSize, 1.0f);
                        drawQuadInMesh(*queued.GetDynamicMesh(true, nullptr, nullptr, nullptr), wallFormat, -0.5f, -0.5f, 1.0f, 1.0f);
                        if (late) {
                            const auto start = std::chrono::steady_clock::now();
                            for (const Place& p : places) {
                                const float modelToWorld[3][4] = {{kPropSize, 0, 0, p.x}, {0, kPropSize, 0, p.y}, {0, 0, kPropSize, p.z - kWallZ}};
                                out.earlyHidden += occluded.hidden(queued, gameFrame, boxMin, boxMax, modelToWorld, true);
                            }
                            out.earlyMicroseconds.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
                            out.early += places.size();
                            const bool before = occluded.software().answersLate();
                            busy.released = true;
                            core->Wait(&busy.jobs, G64_FRAME);
                            occluded.software().finishGrid();
                            out.lateFrames += !before && occluded.software().answersLate();
                        }
                        occluded.software().finishGrid();   // however busy the machine is
                        out.culled.emplace_back(places.size(), false);
                        for (size_t i = 0; i < places.size(); ++i) {
                            const Place& p = places[i];
                            occluded.markCapture(queue.recording(), queued, gameFrame);
                            const float modelToWorld[3][4] = {{kPropSize, 0, 0, p.x}, {0, kPropSize, 0, p.y}, {0, 0, kPropSize, p.z - kWallZ}};
                            const bool hidden = occluded.hidden(queued, gameFrame, boxMin, boxMax, modelToWorld, true);
                            out.culled.back()[i] = hidden;
                            if (hidden) continue;
                            queued.Bind(static_cast<g64ms::IMaterial*>(propMaterial), nullptr);
                            Vector4D cube[6];
                            for (int side = 0; side < 6; ++side) cube[side].Init(0.3f + 0.1f * static_cast<float>(side), 0.5f, 0.4f + 0.05f * static_cast<float>(i % 7), 1.0f);
                            queued.SetAmbientLightCube(cube);
                            queued.MatrixMode(MATERIAL_MODEL);
                            queued.LoadIdentity();
                            queued.Translate(p.x, p.y, p.z - kWallZ);
                            queued.Scale(kPropSize, kPropSize, kPropSize);
                            prop->Draw();
                        }
                        // the same questions in views the grid is not of: another camera after a clear, the depth range of the view model, stencil on
                        const auto askHidden = [&] {
                            const float behind[3][4] = {{kPropSize, 0, 0, 0}, {0, kPropSize, 0, 0}, {0, 0, kPropSize, kPropZ - kWallZ}};
                            return occluded.hidden(queued, gameFrame, boxMin, boxMax, behind, false);
                        };
                        if (software && !captures && frame > kKnownFrame) {
                            check(frame != kKnownFrame + 1 || askHidden(), "the prop in the middle is hidden in the grid's view");
                            queued.DepthRange(0.0f, 0.1f);
                            out.elsewhereCulled += askHidden();
                            queued.DepthRange(0.0f, 1.0f);
                            queued.SetStencilEnable(true);
                            out.elsewhereCulled += askHidden();
                            queued.SetStencilEnable(false);
                            queued.MatrixMode(MATERIAL_VIEW);
                            queued.PushMatrix();
                            queued.Rotate(20.0f, 0.0f, 1.0f, 0.0f);
                            out.elsewhereCulled += askHidden();
                            queued.PopMatrix();
                            queued.MatrixMode(MATERIAL_MODEL);
                            // a script's target that shares the depth buffer: its clear takes the world's depth away
                            if (frame == kFrames - 1 && sharingTarget) {
                                queued.PushRenderTargetAndViewport(sharingTarget);
                                queued.ClearBuffers(true, true, false);
                                queued.PopRenderTargetAndViewport();
                                out.elsewhereCulled += askHidden();
                            }
                        }
                        queued.endFrame();
                        queued.finish();
                        out.frames.emplace_back(static_cast<size_t>(backWidth) * backHeight * 4);
                        context.readPixels(0, 0, backWidth, backHeight, out.frames.back().data());
                        device->Present();
                    }
                    for (IMesh* mesh : {wall, pane, prop}) queued.DestroyStaticMesh(mesh);
                    queued.finish();
                    occluded.detach(queued);
                    return out;
                };
                // Whether the prop lies behind the wall from the frame's camera, `margin` units (at the wall) inside its outline or outside it.
                const auto behindWall = [&](int frame, const Place& p, float margin) {
                    const float eye = cameraX(frame), nearZ = p.z + 0.5f * kPropSize, farZ = p.z - 0.5f * kPropSize;
                    if (nearZ > kWallZ) return false;
                    for (const float z : {nearZ, farZ})
                        for (const float side : {-0.5f, 0.5f}) {
                            const float scale = kWallZ / z;
                            if (std::fabs(eye + (p.x + side * kPropSize - eye) * scale) > 0.5f * kWallWidth - margin) return false;
                            if (std::fabs((p.y + side * kPropSize) * scale) > 0.5f * kWallHeight - margin) return false;
                        }
                    return true;
                };
                renderRun(false, false, nullptr);       // pipelines and textures made before the runs compared
                const Run reference = renderRun(false, false, nullptr);
                size_t drawnPixels = 0;
                for (size_t i = 0; i < reference.frames[0].size(); i += 4)
                    drawnPixels += reference.frames[0][i] != 255 || reference.frames[0][i + 1] != 0 || reference.frames[0][i + 2] != 255;
                check(drawnPixels > 10000, "the wall, the pane, the door and the props are drawn", std::to_string(drawnPixels) + " pixels");
                struct Case {
                    const char* name;
                    Run run;
                };
                Case cases[] = {{"render thread", renderRun(true, false, nullptr)},
                                {"3 workers", renderRun(true, false, parallel.get())},
                                {"with the captures", renderRun(true, true, nullptr)},
                                {"grid late", renderRun(true, false, nullptr, true)}};
                Run& lateRun = cases[3].run;
                std::sort(lateRun.earlyMicroseconds.begin(), lateRun.earlyMicroseconds.end());
                std::printf("  grid late: %zu questions a view before it was there, %.1f us in the median view\n", places.size(),
                            lateRun.earlyMicroseconds[lateRun.earlyMicroseconds.size() / 2]);
                check(lateRun.early > 0 && lateRun.earlyHidden == 0, "without its grid a view hides nothing", std::to_string(lateRun.earlyHidden));
                check(lateRun.lateFrames == static_cast<size_t>(kFrames), "once it is there the view says that it answers late", std::to_string(lateRun.lateFrames));
                Sa12SetSoftwareOcclusion(false);
                Sa12SetOccludedProps(false);
                if (sharingTarget) stack->services().release(sharingTarget);
                for (const Case& c : cases) {
                    const std::string label = std::string(" (") + c.name + ")";
                    size_t culled = 0, wrong = 0, missed = 0, expected = 0, bytes = 0;
                    constexpr float kCellAtWall = 4.0f;      // units: the grid may miss a prop this close to the wall's outline
                    for (int f = 0; f < kFrames; ++f) {
                        for (size_t i = 0; i < places.size(); ++i) {
                            const bool hidden = c.run.culled[static_cast<size_t>(f)][i], sure = f >= kKnownFrame && behindWall(f, places[i], kCellAtWall);
                            culled += hidden;
                            wrong += hidden && !behindWall(f, places[i], 0.0f);
                            expected += sure;
                            missed += sure && !hidden;
                        }
                        for (size_t i = 0; i < reference.frames[static_cast<size_t>(f)].size(); ++i)
                            bytes += reference.frames[static_cast<size_t>(f)][i] != c.run.frames[static_cast<size_t>(f)][i];
                    }
                    std::printf("  %s: %zu props culled in %d frames of a moving camera\n", c.name, culled, kFrames);
                    check(expected > 100 && missed == 0, ("every prop well behind the wall is culled while the camera moves" + label).c_str(),
                          std::to_string(missed) + " of " + std::to_string(expected) + " missed");
                    check(wrong == 0, ("no prop beside the wall, behind the pane or the door is culled" + label).c_str(), std::to_string(wrong));
                    check(c.run.elsewhereCulled == 0, ("nothing is culled in another view, in the view model's depth range, under a stencil or once the depth is cleared" + label).c_str(),
                          std::to_string(c.run.elsewhereCulled));
                    check(bytes == 0, ("the pixels with culling equal those without" + label).c_str(), std::to_string(bytes) + " bytes differ");
                }
                const int softwareValidation = Sa12DebugErrors(first, sizeof first);
                check(softwareValidation == 0, "D3D12 validation layer: no errors from the software occlusion's frames", softwareValidation ? first : "");
            }

            // 6h. far impostors (docs/impostors.md): a field of boxes of 6 to 27 pixels, drawn as models and as pictures along the same
            // camera path (standing, turning, moving sideways), a wall across it drawn after them.
            std::printf("far impostors\n");
            {
                using farimpostortest::Test;
                Test test({executor, context, stack->services(), queries, toneMapping, *device, propMaterials, *scene[0].material, backWidth, backHeight, statsDraws});
                const std::vector<farimpostortest::Frame> models = test.run(Test::Draw::Models, nullptr);
                const std::vector<farimpostortest::Frame> walls = test.run(Test::Draw::WallOnly, nullptr);
                constexpr int kMsaa4x = 2;      // sa12::AaMethod::Msaa4x
                struct ImpostorCase {
                    const char* name;
                    g64ms::BufferExecutor* workers;
                    bool instanced;
                    int aaMethod;
                };
                const ImpostorCase cases[] = {{"render thread", nullptr, false, 0}, {"3 workers, instanced", parallel.get(), true, 0}, {"4x multisampling", nullptr, false, kMsaa4x}};
                for (const ImpostorCase& c : cases) {
                    Sa12SetAaMethod(c.aaMethod);
                    Sa12SetInstancing(c.instanced);
                    device->Present();
                    const ParallelDraws::Totals before = parallel->totals();
                    const std::vector<farimpostortest::Frame> sampled = c.aaMethod ? test.run(Test::Draw::Models, nullptr) : std::vector<farimpostortest::Frame>();
                    const std::vector<farimpostortest::Frame> sampledWalls = c.aaMethod ? test.run(Test::Draw::WallOnly, nullptr) : std::vector<farimpostortest::Frame>();
                    const std::vector<farimpostortest::Frame>&reference = c.aaMethod ? sampled : models, &wall = c.aaMethod ? sampledWalls : walls;
                    const std::vector<farimpostortest::Frame> pictures = test.run(Test::Draw::Pictures, c.workers);
                    const std::string label = std::string(" (") + c.name + ")";
                    const size_t stand = Test::kStandFrames - 1, turn = stand + Test::kTurnFrames, move = turn + Test::kMoveFrames;
                    std::printf("  %s: %d props; standing %llu draw calls with models, %llu with pictures (%d pictures)\n", c.name, Test::kProps,
                                static_cast<unsigned long long>(reference[stand].drawCalls), static_cast<unsigned long long>(pictures[stand].drawCalls), pictures[stand].pictures);
                    // The models' textures have no mips below 32 texels, so a far model has a grain that its picture averages out.
                    constexpr double kLargestDifference = 10.0, kLargestDrift = 2.5;
                    for (size_t f : {stand, turn, turn + 1, move}) {
                        const farimpostortest::Picture p = Test::compare(wall[f], reference[f], pictures[f]);
                        const std::string at = "frame " + std::to_string(f) + label;
                        std::printf("    frame %zu: %d pictures, %llu draw calls, mean difference %.2f of 255, colour drift %.2f, coverage %.3f over %zu pixels\n", f,
                                    pictures[f].pictures, static_cast<unsigned long long>(pictures[f].drawCalls), p.meanDifference, p.colourDrift, p.coverage, p.propPixels);
                        check(p.propPixels > 10000 && p.meanDifference <= kLargestDifference && p.colourDrift <= kLargestDrift && std::fabs(p.coverage - 1.0) <= 0.04,
                              ("the pictures look like the models, " + at).c_str());
                    }
                    check(pictures[stand].pictures == Test::kProps, ("every prop is drawn as a picture" + label).c_str(), std::to_string(pictures[stand].pictures));
                    check(pictures[stand].drawCalls <= 3 && reference[stand].drawCalls > Test::kProps, ("the field takes one draw call instead of one a prop" + label).c_str(),
                          std::to_string(pictures[stand].drawCalls));
                    if (c.workers) {
                        const ParallelDraws::Totals now = parallel->totals();
                        check(now.runs > before.runs && now.dropped == before.dropped, ("pictures were taken from runs on the workers" + label).c_str(),
                              std::to_string(now.runs - before.runs) + " runs");
                    }
                }
                Sa12SetAaMethod(0);
                Sa12SetInstancing(false);
                device->Present();
                uint64_t taken = 0, failed = 0, drawn = 0, batches = 0;
                Sa12FarImpostorStats(&taken, &failed, &drawn, &batches);
                std::printf("  %llu pictures taken, %llu failed, %llu drawn in %llu batches\n", static_cast<unsigned long long>(taken), static_cast<unsigned long long>(failed),
                            static_cast<unsigned long long>(drawn), static_cast<unsigned long long>(batches));
                check(failed * 20 <= taken, "no picture failed but those asked for before their pipelines were made", std::to_string(failed));
                const int impostorValidation = Sa12DebugErrors(first, sizeof first);
                check(impostorValidation == 0, "D3D12 validation layer: no errors from the impostors", impostorValidation ? first : "");
            }

            // 6i. the same field with the scene drawn small (docs/render-scale.md): recorded on workers, with props as instances and with
            // far props as pictures.
            std::printf("render scale with parallel runs\n");
            {
                using farimpostortest::Test;
                Test test({executor, context, stack->services(), queries, toneMapping, *device, propMaterials, *scene[0].material, backWidth, backHeight, statsDraws});
                uint64_t scenesBefore = 0, scenes = 0, depthPasses = 0;
                uint32_t scaledWidth = 0, scaledHeight = 0;
                Sa12RenderScaleStats(&scenesBefore, &depthPasses, &scaledWidth, &scaledHeight);
                Sa12SetRenderScale(67);
                for (int i = 0; i < 3; ++i) device->Present();
                test.run(Test::Draw::Models, nullptr);      // the small scene's pipelines are made
                const std::vector<farimpostortest::Frame> models = test.run(Test::Draw::Models, nullptr);
                const std::vector<farimpostortest::Frame> walls = test.run(Test::Draw::WallOnly, nullptr);
                Sa12RenderScaleStats(&scenes, &depthPasses, &scaledWidth, &scaledHeight);
                check(scenes >= scenesBefore + models.size(), "the scenes are drawn small", std::to_string(scenes - scenesBefore) + " scenes");
                for (const bool instanced : {false, true}) {
                    Sa12SetInstancing(instanced);
                    device->Present();
                    test.run(Test::Draw::Models, parallel.get());
                    const ParallelDraws::Totals before = parallel->totals();
                    const std::vector<farimpostortest::Frame> onWorkers = test.run(Test::Draw::Models, parallel.get());
                    const ParallelDraws::Totals now = parallel->totals();
                    size_t bytes = 0;
                    for (size_t f = 0; f < models.size(); ++f)
                        for (size_t i = 0; i < models[f].pixels.size(); ++i) bytes += models[f].pixels[i] != onWorkers[f].pixels[i];
                    const std::string label = instanced ? " (instanced)" : "";
                    check(now.runs > before.runs, ("the small scene is recorded on the workers" + label).c_str(), std::to_string(now.runs - before.runs) + " runs");
                    check(bytes == 0, ("the small scene's pixels from the workers equal the render thread's" + label).c_str(), std::to_string(bytes) + " bytes differ");
                }
                const std::vector<farimpostortest::Frame> pictures = test.run(Test::Draw::Pictures, parallel.get());
                for (const size_t f : {size_t(Test::kStandFrames - 1), size_t(Test::kStandFrames + Test::kTurnFrames - 1), models.size() - 1}) {
                    const farimpostortest::Picture p = Test::compare(walls[f], models[f], pictures[f]);
                    std::printf("    frame %zu: %d pictures, mean difference %.2f of 255, colour drift %.2f, coverage %.3f\n", f, pictures[f].pictures, p.meanDifference, p.colourDrift, p.coverage);
                    check(p.meanDifference <= 10.0 && p.colourDrift <= 2.5 && std::fabs(p.coverage - 1.0) <= 0.04, "the pictures look like the models in a small scene");
                }
                Sa12SetInstancing(false);
                Sa12SetRenderScale(100);
                device->Present();
                const int scaleValidation = Sa12DebugErrors(first, sizeof first);
                check(scaleValidation == 0, "D3D12 validation layer: no errors from the small scenes", scaleValidation ? first : "");
            }

            // 6j. the skybox's coverage (docs/skybox-coverage.md): the 3D skybox is not shaded behind the main view's world, and every byte of
            // the picture stays as it was, from a camera that moves and turns every frame.
            std::printf("sky coverage\n");
            {
                using skycoveragetest::Stats;
                using skycoveragetest::Test;
                Material *solid = nullptr, *fence = dict.find("metal/metalfence001a", "World textures", false), *depthOnly = dict.find("engine/writez", "Other textures", false),
                         *counted = dict.find("engine/occlusionproxy", "Other textures", false);
                for (const Scene& entry : scene)
                    if (!solid && SoftwareOcclusion::solid(*entry.material)) solid = entry.material;
                const bool made = solid && fence && !fence->IsErrorMaterial() && depthOnly && !depthOnly->IsErrorMaterial() && counted && !counted->IsErrorMaterial();
                check(made, "a solid, an alpha-tested, a depth-only and a counting material");
                if (made) {
                    context.bind(*fence);
                    context.bind(*depthOnly);
                    context.bind(*counted);
                    stack->settle(60000);
                    Test test({executor, context, stack->services(), queries, toneMapping, *device, *solid, *fence, *depthOnly, *counted, propMaterials, backWidth, backHeight});
                    constexpr int kSmaa = 4, kMsaa4x = 2;     // sa12::AaMethod
                    struct CoverageCase {
                        const char* name;
                        g64ms::BufferExecutor* workers;
                        bool instanced;
                        int aaMethod, renderScale;
                        Test::Twist twist;
                        bool masks;     // the main view's world is taken as cover
                    };
                    const CoverageCase cases[] = {{"render thread", nullptr, false, 0, 100, Test::Twist::None, true},
                                                  {"3 workers", parallel.get(), false, 0, 100, Test::Twist::None, true},
                                                  {"3 workers, instanced", parallel.get(), true, 0, 100, Test::Twist::None, true},
                                                  {"SMAA", nullptr, false, kSmaa, 100, Test::Twist::None, true},
                                                  {"4x multisampling", nullptr, false, kMsaa4x, 100, Test::Twist::None, true},
                                                  {"render scale 67", nullptr, false, 0, 67, Test::Twist::None, true},
                                                  {"the map's sky first", nullptr, false, 0, 100, Test::Twist::SkyFaces, true},
                                                  {"the map's sky first, 3 workers", parallel.get(), false, 0, 100, Test::Twist::SkyFaces, true},
                                                  {"the map's sky first, 4x multisampling", nullptr, false, kMsaa4x, 100, Test::Twist::SkyFaces, true},
                                                  {"the map's sky first, render scale 67", nullptr, false, 0, 67, Test::Twist::SkyFaces, true},
                                                  {"pixels counted in the skybox", nullptr, false, 0, 100, Test::Twist::CountedInSky, true},
                                                  {"pixels counted, render scale 67", nullptr, false, 0, 67, Test::Twist::CountedInSky, true},
                                                  {"pixels counted, 3 workers, 4x multisampling", parallel.get(), false, kMsaa4x, 100, Test::Twist::CountedInSky, true},
                                                  {"stencil in the skybox", nullptr, false, 0, 100, Test::Twist::StencilInSky, false},
                                                  {"skybox alone", nullptr, false, 0, 100, Test::Twist::SkyOnly, false},
                                                  {"depth not cleared between", nullptr, false, 0, 100, Test::Twist::NoClear, false}};
                    for (const CoverageCase& c : cases) {
                        Sa12SetAaMethod(c.aaMethod);
                        Sa12SetInstancing(c.instanced);
                        Sa12SetRenderScale(c.renderScale);
                        for (int i = 0; i < 3; ++i) device->Present();
                        test.run(true, c.workers, c.twist);       // pipelines
                        sa12::GpuPassTotals start{}, middle{}, end{};
                        Sa12SampleGpuPasses(0, 1);
                        Sa12GpuPassTotals(&start);
                        const auto off = test.run(false, c.workers, c.twist);
                        const std::vector<int> countsOff = test.counts();
                        for (int i = 0; i < 3; ++i) device->Present();
                        Sa12GpuPassTotals(&middle);
                        const Stats before = Stats::now();
                        const auto on = test.run(true, c.workers, c.twist);
                        const Stats after = Stats::now();
                        if (c.twist == Test::Twist::CountedInSky)
                            check(test.counts() == countsOff && std::count_if(countsOff.begin(), countsOff.end(), [](int n) { return n > 0; }) > 3,
                                  (std::string("the pixels counted in the skybox are the same (") + c.name + ")").c_str(),
                                  std::to_string(std::accumulate(countsOff.begin(), countsOff.end(), int64_t(0))) + " over the frames");
                        for (int i = 0; i < 3; ++i) device->Present();
                        Sa12GpuPassTotals(&end);
                        size_t bytes = 0, framesDiffer = 0;
                        for (size_t f = 0; f < off.size(); ++f) {
                            size_t here = 0;
                            for (size_t i = 0; i < off[f].size(); ++i) here += off[f][i] != on[f][i];
                            bytes += here;
                            framesDiffer += here != 0;
                        }
                        const std::string label = std::string(" (") + c.name + ")";
                        const auto shaded = [](const sa12::GpuPassTotals& now, const sa12::GpuPassTotals& then) {
                            return now.shaded[static_cast<size_t>(sa12::GpuPass::Sky)] - then.shaded[static_cast<size_t>(sa12::GpuPass::Sky)];
                        };
                        const uint64_t shadedOff = shaded(middle, start), shadedOn = shaded(end, middle);
                        std::printf("  %s: %llu skies, %llu masked, %llu covering draws, %llu taken out; skybox pixels shaded %llu -> %llu; ended because: %s\n", c.name,
                                    static_cast<unsigned long long>(after.skies - before.skies), static_cast<unsigned long long>(after.masked - before.masked),
                                    static_cast<unsigned long long>(after.covering - before.covering), static_cast<unsigned long long>(after.takenOut - before.takenOut),
                                    static_cast<unsigned long long>(shadedOff), static_cast<unsigned long long>(shadedOn), after.lastEnd.c_str());
                        check(bytes == 0, ("every byte of the picture is the same" + label).c_str(), std::to_string(bytes) + " bytes in " + std::to_string(framesDiffer) + " frames differ");
                        check(after.skies - before.skies == Test::kFrames, ("each frame's skybox is seen" + label).c_str(), std::to_string(after.skies - before.skies));
                        check((after.masked - before.masked) == (c.masks ? Test::kMaskedFrames : 0), (std::string(c.masks ? "each skybox but the first is masked" : "no skybox is masked") + label).c_str(),
                              std::to_string(after.masked - before.masked));
                        if (c.masks) {
                            check(after.takenOut > before.takenOut, ("the depth-only panel is taken out of the cover" + label).c_str());
                            check(shadedOn < shadedOff / 2, ("less than half of the skybox's pixels are shaded" + label).c_str());
                        }
                    }
                    Sa12SampleGpuPasses(8, 64);
                    Sa12SetAaMethod(0);
                    Sa12SetInstancing(false);
                    Sa12SetRenderScale(100);
                    device->Present();
                    const int skyValidation = Sa12DebugErrors(first, sizeof first);
                    check(skyValidation == 0, "D3D12 validation layer: no errors with the skybox's coverage", skyValidation ? first : "");
                    check(Sa12SkyCoverageMadeLate() == 0, "no mask makes its pipeline at its first use, with 1 and 4 samples", std::to_string(Sa12SkyCoverageMadeLate()) + " made then");
                }
            }

            // 6k. vertices a dynamic mesh refers to instead of holding a copy (docs/skybox-coverage.md, "Displacement shadows").
            std::printf("kept vertices\n");
            {
                using keptverticestest::Test;
                // Drawn with the shadow decals' vertex; their own material shows nothing without a shadow texture.
                Material* const plain = dict.find("vgui/white", "VGUI textures", false);
                check(plain && !plain->IsErrorMaterial(), "a plain material");
                if (plain && !plain->IsErrorMaterial()) {
                    context.bind(*plain);
                    stack->settle(60000);
                    const Test test({executor, context, stack->services(), queries, toneMapping, *plain, backWidth, backHeight});
                    const bool usable = test.usable();
                    check(usable, "the vertices are the 32 bytes the shadow step writes");
                    const std::pair<const char*, Test::Twist> cases[] = {{"whole batches", Test::Twist::None}, {"two locks a batch", Test::Twist::TwoLocks}, {"a range of the indices", Test::Twist::Range},
                                                                         {"vertices rewritten after", Test::Twist::Rewritten}, {"drawn twice", Test::Twist::DrawnTwice}, {"a lock given up", Test::Twist::GivenUp}};
                    for (const auto& [name, twist] : cases) {
                        if (!usable) break;
                        int none = 0, taken = 0;
                        test.run(false, twist, none);    // pipelines
                        const auto written = test.run(false, twist, none), kept = test.run(true, twist, taken);
                        size_t drawn = 0;
                        for (size_t i = 0; i + 4 <= written[0].size(); i += 4) drawn += std::memcmp(&written[0][i], &written[0][0], 4) != 0;
                        check(written == kept && taken > 0 && none == 0, (std::string("the picture is the same with vertices kept: ") + name).c_str(), std::to_string(taken) + " blocks kept");
                        check(drawn > 1000, (std::string("the batches are seen: ") + name).c_str(), std::to_string(drawn) + " pixels");
                    }
                    if (usable) {
                        int none = 0, taken = 0;
                        bool released = false;
                        test.runBehind(false, none, released);
                        const auto written = test.runBehind(false, none, released), kept = test.runBehind(true, taken, released);
                        check(written == kept && taken > 0 && none == 0, "the picture is the same when the decals are rebuilt and freed while the render thread is behind", std::to_string(taken) + " blocks kept");
                        check(released, "and every user of a block has given it back");
                        const auto writtenCost = test.cost(false), keptCost = test.cost(true);
                        std::printf("    200 decals, 66000 vertices, cold caches: game thread %.3f ms written, %.3f kept; render thread %.3f ms written, %.3f kept\n",
                                    writtenCost.game, keptCost.game, writtenCost.render, keptCost.render);
                    }
                    const int keptValidation = Sa12DebugErrors(first, sizeof first);
                    check(keptValidation == 0, "D3D12 validation layer: no errors with vertices kept", keptValidation ? first : "");
                }
            }

            // An animated texture: the first draw makes the handles of all its frames ahead, then its larger mips come (the texture detail
            // goes up), and only then is another frame drawn, by the workers: with the contents it has now, not with its handle's.
            std::printf("handles made ahead of an animated texture\n");
            {
                Material* animated = dict.find("g64test/animated", "Other textures", false);
                animated->Precache();
                stack->settle(60000);
                bool found = false;
                g64ms::IMaterialVar* const frameVar = animated->FindVar("$frame", &found, false);
                const auto frameOf = [&](int animationFrame, g64ms::BufferExecutor* workers) {
                    constexpr int kQuads = 160;     // over each other: enough for a run
                    frameVar->SetIntValue(animationFrame);
                    g64ms::RenderQueue queue({&executor, 2, false, workers});
                    g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
                    queued.ClearColor4ub(255, 0, 255, 255);
                    queued.ClearBuffers(true, true, false);
                    for (int i = 0; i < kQuads; ++i) {
                        queued.Bind(static_cast<g64ms::IMaterial*>(animated), nullptr);
                        drawQuadInMesh(*queued.GetDynamicMesh(true, nullptr, nullptr, nullptr), animated->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED, 0, 0, kSize, kSize);
                    }
                    queued.endFrame();
                    queued.finish();
                    std::vector<uint8_t> pixels(static_cast<size_t>(kSize) * kSize * 4);
                    context.readPixels(0, 0, kSize, kSize, pixels.data());
                    return pixels;
                };
                const auto setDetail = [&](int picmip) {
                    stack->setPicmip(picmip);
                    const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    while (!stack->replacementsReady() && std::chrono::steady_clock::now() < giveUp) {
                        stack->beginFrame();
                        Sleep(1);
                    }
                    const bool ready = stack->replacementsReady();
                    stack->applyReplacements();
                    return ready;
                };
                const bool coarse = setDetail(2);
                const uint64_t importsBefore = stack->imports();
                frameOf(0, parallel.get());
                const uint64_t made = stack->imports() - importsBefore;
                check(found && made > 2 && made == static_cast<uint64_t>(animated->GetNumAnimationFrames()), "the first draw makes the handle of every animation frame",
                      std::to_string(made) + " made");
                const uint64_t runsBefore = parallel->totals().runs;
                frameOf(0, parallel.get());
                check(parallel->totals().runs > runsBefore, "and its draws are a parallel run");
                const bool fine = setDetail(0);
                const std::vector<uint8_t> later = frameOf(1, parallel.get()), laterAlone = frameOf(1, nullptr);
                check(coarse && fine && later == laterAlone, "a later frame whose larger mips came before its first draw is drawn with them");
            }

            parallel.reset();
            context.setRenderTarget(colorTarget, depthTarget);

            // IsAlphaTested and IsTranslucent of the game's materials, against stock's rule (materialsystem 0x492F1, 0xFED0, 0x100D0) worked
            // out from the shader's states: the first pass is translucent, else alpha tested; the material's flag or alpha adds to it.
            std::printf("alpha-tested and translucent materials\n");
            {
                std::vector<std::string> paths;
                for (const char* directory : {"materials/models", "materials/effects", "materials/sprites", "materials/nature", "materials/metal", "materials/glass",
                                              "materials/decals", "materials/overlays", "materials/particle", "materials/props", "materials/concrete", "materials/detail"})
                    files.collect(directory, paths.size() + 150, paths);
                int asked = 0, wrong = 0, tested = 0, byState = 0, otherPass = 0;
                std::string firstWrong;
                // the shaders whose state alone tests alpha
                for (const char* shader : {"treeleaf", "screenspace_general", "portal"}) paths.push_back(std::string("materials/g64test/shader_") + shader + ".vmt");
                for (const std::string& path : paths) {
                    Material* material = dict.find(path.substr(10, path.size() - 14), "Other textures", false);
                    if (!material || material->IsErrorMaterial()) continue;
                    material->Precache();
                    const ShaderRenderState* state = material->renderState();
                    if (!state || !material->shader()) continue;
                    ++asked;
                    const SnapshotGroup& plain = state->groups[0];
                    const bool passes = plain.passCount > 0, flagged = material->GetMaterialVarFlag(g64ms::MATERIAL_VAR_ALPHATEST);
                    const bool blends = passes && api->IsTranslucent(plain.snapshots[0]);
                    const bool alphaTested = passes && (flagged || (!blends && api->IsAlphaTested(plain.snapshots[0])));
                    const bool translucent = passes && (blends || material->GetAlphaModulation() < 1.0f || material->shader()->IsTranslucent(material->drawParams()));
                    if (material->IsAlphaTested() != alphaTested || material->IsTranslucent() != translucent) {
                        if (!wrong++) firstWrong = path;
                    }
                    tested += alphaTested;
                    if (alphaTested && !flagged && ++byState) std::printf("  alpha tested without the flag: %s (%s)\n", path.c_str(), material->GetShaderName());
                    for (int pass = 1; pass < plain.passCount && !blends; ++pass)
                        if (api->IsTranslucent(plain.snapshots[static_cast<size_t>(pass)]) && !otherPass++) std::printf("  only a later pass blends: %s (%s)\n", path.c_str(), material->GetShaderName());
                }
                std::printf("  %d materials: %d alpha tested, %d of them only by the shader's state; %d with only a later pass that blends\n", asked, tested, byState, otherPass);
                check(asked > 500 && tested > 10 && byState == 3 && wrong == 0, "IsAlphaTested and IsTranslucent answer by stock's rule", firstWrong);
            }

            // What software occlusion takes for solid must hide what is behind it, whatever its material says: each parameter of the
            // shaders it knows is set on its own, to a number and to a texture with holes, and a solid material must cover its quad.
            // WorldVertexTransition is asked under both of its names, its own and that of the shader it becomes.
            std::printf("solid materials\n");
            {
                const char* const kHoles = "metal/metalfence001a";      // a texture whose alpha is 0 in places
                int solidShaders = 0, tried = 0, solid = 0, seenThrough = 0;
                std::string firstSeenThrough;
                const auto drawOver = [&](Material& material, uint8_t red, uint8_t green) {
                    std::vector<uint8_t> pixels(static_cast<size_t>(kSize) * kSize * 4);
                    context.setRenderTarget(0, 0);
                    context.setViewport({0, 0, kSize, kSize});
                    context.setPixelSpaceMatrices(kSize, kSize);
                    lightmaps.setCurrentPage(rampPage);
                    context.clear(red, green, 0, 255, true, kSize, kSize);
                    context.drawQuad(material, 0, 0, kSize, kSize);
                    context.readPixels(0, 0, kSize, kSize, pixels.data());
                    for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 0;    // the target's alpha is not seen
                    return pixels;
                };
                for (size_t i = 0; i < shaders.catalog().size(); ++i) {
                    const std::string shader = shaders.catalog().shaderAt(i)->GetName();
                    const ShaderDef* def = shaders.catalog().find(shader);
                    std::vector<std::pair<std::string, std::string>> settings = {{"$none", "0"}};
                    for (const ShaderParamDef& param : def->params) {
                        if (param.name == "$basetexture" || param.name.compare(0, 6, "$flags") == 0) continue;
                        if (param.type == ShaderParamType::Texture) settings.push_back({param.name, kHoles});
                        else for (const char* value : {"1", "0.5"}) settings.push_back({param.name, value});
                    }
                    for (const char* flag : {"$alphatest", "$translucent", "$additive", "$vertexalpha", "$vertexcolor", "$nocull", "$decal", "$ignorez", "$znearer", "$wireframe",
                                             "$no_draw", "$selfillum", "$basealphaenvmapmask", "$allowalphatocoverage", "$opaquetexture", "$model", "$nofog", "$multipass"})
                        settings.push_back({flag, "1"});
                    bool any = false;
                    for (size_t s = 0; s < settings.size() && (s == 0 || any); ++s) {
                        const std::string name = "g64test/solid" + std::to_string(i) + "_" + std::to_string(s);
                        referenceFiles.given["materials/" + name + ".vmt"] =
                            "\"" + shader + "\"\n{\n\t\"$basetexture\" \"" + kHoles + "\"\n\t\"" + settings[s].first + "\" \"" + settings[s].second + "\"\n}\n";
                        Material* material = dict.find(name, "Other textures", false);
                        if (!material || material->IsErrorMaterial()) continue;
                        material->Precache();
                        ++tried;
                        if (!SoftwareOcclusion::solid(*material)) continue;
                        any = true;
                        ++solid;
                        stack->settle(60000);
                        if (drawOver(*material, 255, 0) == drawOver(*material, 0, 255)) continue;
                        ++seenThrough;
                        const std::string setting = shader + " with " + settings[s].first + " " + settings[s].second;
                        std::printf("  not solid: %s\n", setting.c_str());
                        if (firstSeenThrough.empty()) firstSeenThrough = setting;
                    }
                    if (any) std::printf("  solid: %s\n", shader.c_str());
                    solidShaders += any;
                }
                std::printf("  %d materials, %d solid, of %d shaders\n", tried, solid, solidShaders);
                check(solidShaders == 3 && solid > 200 && seenThrough == 0, "a material taken for solid hides what is behind it", firstSeenThrough.empty() ? "" : std::to_string(seenThrough) + " do not; first " + firstSeenThrough);

                // The answer a material keeps equals the one found anew after whatever is done to the material: its variables, the tint a
                // draw leaves without a report, before and after its block is published, its shader, its state, a reload.
                std::mt19937 random(41);
                const auto below = [&](int limit) { return static_cast<int>(random() % static_cast<unsigned>(limit)); };
                referenceFiles.given["materials/g64test/kept.vmt"] = "\"LightmappedGeneric\"\n{\n\t\"$basetexture\" \"" + std::string(kHoles) + "\"\n}\n";
                Material* kept = dict.find("g64test/kept", "Other textures", false);
                check(kept && !kept->IsErrorMaterial() && SoftwareOcclusion::solid(*kept), "a solid material to change");
                const auto set = [&](const char* name, int value) {
                    bool found = false;
                    if (g64ms::IMaterialVar* var = kept->FindVar(name, &found, false); found) var->SetIntValue(value);
                };
                const auto change = [&] {
                    const float alpha = below(3) == 0 ? 0.5f : 1.0f, color[3] = {1.0f, static_cast<float>(below(2)), 1.0f};
                    const bool rarely = below(20) == 0;     // what makes the shader state anew
                    switch (below(16)) {
                        case 0: kept->AlphaModulate(alpha); break;
                        case 1: kept->ColorModulate(color[0], color[1], color[2]); break;
                        case 2: case 3: case 4: if (kept->drawReady()) kept->modulateUnreported(below(2) ? color : nullptr, alpha); break;
                        case 5: case 6: context.bind(*kept); break;
                        case 7: kept->reportTint(); break;
                        case 8: kept->SetMaterialVarFlag(1u << below(30), below(3) == 0); break;
                        case 9: set("$flags", 0); break;
                        case 10: set(below(2) ? "$basetexturenoenvmap" : "$basetexture2noenvmap", below(3) == 0); break;
                        case 11: set("$alpha", below(3) != 0); break;
                        case 12: if (rarely) kept->RecomputeStateSnapshots(); break;
                        case 13: if (rarely) kept->SetShader(below(3) ? "LightmappedGeneric" : below(2) ? "UnlitGeneric" : "WorldVertexTransition"); break;
                        case 14: if (rarely) below(2) ? kept->Refresh() : kept->RefreshPreservingMaterialVars(); break;
                        default: if (rarely) kept->Uncache(below(2) == 0); break;
                    }
                };
                constexpr int kSteps = 60000;
                int covers = 0, held = 0, differ = 0;
                for (int step = 0; step < kSteps; ++step) {
                    change();
                    held += kept->heldSolid().has_value();
                    const bool answer = SoftwareOcclusion::solid(*kept);
                    covers += answer;
                    differ += answer != SoftwareOcclusion::findSolid(*kept) || answer != SoftwareOcclusion::solid(*kept);
                }
                check(covers > kSteps / 20 && covers < kSteps && held > kSteps / 10 && differ == 0, "the answer a material keeps is the one found anew",
                      std::to_string(differ) + " differ");
                kept->Refresh();
                constexpr int kAsked = 200000;
                int counted = 0;
                const auto nanoseconds = [&](bool (*ask)(Material&)) {
                    const auto start = std::chrono::steady_clock::now();
                    for (int i = 0; i < kAsked; ++i) counted += ask(*kept);
                    return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / kAsked;
                };
                const double anew = nanoseconds(SoftwareOcclusion::findSolid), again = nanoseconds(SoftwareOcclusion::solid);
                std::printf("  kept answers: %d of %d steps solid, %d from the last answer; found anew %.1f ns, kept %.1f ns (%d)\n", covers, kSteps, held, anew, again, counted);
            }
        }
        lightmaps.setCurrentPage(LightmapPages::kInvalidPage);
        context.setViewport({0, 0, kSize, kSize});
        context.setPixelSpaceMatrices(kSize, kSize);
    }

    // 7. the shader's per-material cache is released with the material's render state
    {
        const uint64_t releasedBefore = shaders.contextsReleased();
        const auto spriteOrientations = [&scene] {
            std::vector<int> orientations;
            for (const Scene& entry : scene) {
                if (entry.material->shaderName() != "Sprite_DX9") continue;
                bool found = false;
                if (g64ms::IMaterialVar* var = entry.material->FindVar("$spriteorientation", &found, false); found) orientations.push_back(var->GetIntValueInternal());
            }
            return orientations;
        };
        const std::vector<int> orientationsBefore = spriteOrientations();
        for (Scene& entry : scene) entry.material->RefreshPreservingMaterialVars();   // uncaches, then precaches again
        check(!orientationsBefore.empty() && spriteOrientations() == orientationsBefore, "a refresh that keeps the vars keeps the sprites' orientations",
              std::to_string(orientationsBefore.size()) + " sprites");
        check(shaders.contextsReleased() > releasedBefore, "uncaching materials releases the shaders' per-material caches (CBasePerMaterialContextData)",
              std::to_string(shaders.contextsReleased() - releasedBefore) + " released");
        context.bind(*scene[0].material);
        check(scene[0].material->shaderReady(), "a material precaches again after its caches were released");
    }

    stack->releaseUnusedHandles();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "all passed", g_failures);
    return g_failures ? 1 : 0;
}
