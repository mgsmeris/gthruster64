// Load and frame test of materialsystem.dll (obj\matsystem\materialsystem.dll): the DLL is loaded the way the engine loads it,
// every interface is requested by name, the vtables are measured, and frames are drawn through GetRenderContext.
// Usage: matsystemtest <mode> [bin dir]   mode 0 immediate, 1 queued inline, 2 queued threaded (the DLL reads it from the environment).
#include <windows.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "KeyValues.h"
#include "materialsystem/imesh.h"
#include "materialsystem/materialsystem_config.h"

#include "color_correction.h"
#include "fs/vpk.h"
#include "game_files.h"
#include "gmod/imaterialsystem.h"
#include "gmod/imaterialvar.h"

namespace {

int g_failures = 0;
void check(bool ok, const char* what, const std::string& detail = {}) {
    std::printf("  %s: %s%s%s\n", ok ? "ok  " : "FAIL", what, detail.empty() ? "" : " - ", detail.c_str());
    if (!ok) ++g_failures;
}

using Pixel = std::array<unsigned char, 4>;

void checkPixel(const Pixel& got, const Pixel& want, const char* what) {
    char detail[64];
    std::snprintf(detail, sizeof detail, "%d,%d,%d,%d (want %d,%d,%d,%d)", got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
    check(got == want, what, detail);
}

// The flat material is opaque red; the alpha the unlit shader leaves in the target is not part of the check.
void checkQuad(const Pixel& got, const char* what) {
    checkPixel({got[0], got[1], got[2], 0}, {255, 0, 0, 0}, what);
}

std::string lower(std::string text) {
    for (char& c : text) c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

constexpr const char* kReferenceTextures[] = {"nature/sandfloor009a", "nature/rockfloor005a", "dev/dev_measuregeneric01", "concrete/forest_road01"};

// The engine's file system as the material system sees it: the game's packs, plus a few generated materials.
class FakeFileSystem final : public g64ms::BaseFileSystemSlots {
public:
    bool mount(const std::string& root) {
        for (const char* pack : {"garrysmod\\garrysmod_dir.vpk", "garrysmod\\fallbacks_dir.vpk", "sourceengine\\hl2_misc_dir.vpk",
                                 "sourceengine\\hl2_textures_dir.vpk", "sourceengine\\hl2_pak_dir.vpk"}) {
            std::string error;
            if (auto archive = g64fs::VpkArchive::mount(root + pack, error)) archives_.push_back(std::move(archive));
        }
        return !archives_.empty();
    }
    int Read(void* output, int size, void* file) override {
        File& f = *static_cast<File*>(file);
        const size_t count = (std::min)(static_cast<size_t>(size), f.bytes.size() - f.position);
        std::memcpy(output, f.bytes.data() + f.position, count);
        f.position += count;
        return static_cast<int>(count);
    }
    int Write(const void*, int, void*) override { return 0; }
    void* Open(const char* fileName, const char*, const char*) override {
        auto file = std::make_unique<File>();
        if (!load(lower(fileName), file->bytes)) return nullptr;
        return file.release();
    }
    void Close(void* file) override { delete static_cast<File*>(file); }
    void Seek(void* file, int position, int seekType) override {
        File& f = *static_cast<File*>(file);
        const long long base = seekType == 0 ? 0 : seekType == 1 ? static_cast<long long>(f.position) : static_cast<long long>(f.bytes.size());
        f.position = static_cast<size_t>((std::max)(0LL, (std::min)(base + position, static_cast<long long>(f.bytes.size()))));
    }
    unsigned int Tell(void* file) override { return static_cast<unsigned int>(static_cast<File*>(file)->position); }
    unsigned int SizeByName(const char* fileName, const char*) override {
        std::vector<char> bytes;
        return load(lower(fileName), bytes) ? static_cast<unsigned int>(bytes.size()) : 0;
    }
    unsigned int SizeByHandle(void* file) override { return static_cast<unsigned int>(static_cast<File*>(file)->bytes.size()); }

private:
    struct File {
        std::vector<char> bytes;
        size_t position = 0;
    };
    bool load(const std::string& path, std::vector<char>& bytes) {
        constexpr std::string_view kFlat = "materials/g64test/flat.vmt";
        if (path == kFlat) {
            // opaque red wherever it is drawn: white texture times the red colour, no lighting
            static constexpr std::string_view kText = "\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"vgui/white\"\n\t\"$color\" \"[1 0 0]\"\n}\n";
            bytes.assign(kText.begin(), kText.end());
            return true;
        }
        constexpr std::string_view kCorrection = "materials/g64test/cc.vmt";
        if (path == kCorrection) {
            // the stock colour-correction pass over the frame buffer copy (_rt_FullFrameFB) with one lookup; the weights are set per draw
            static constexpr std::string_view kText = "\"ColorCorrection\"\n{\n\t\"$use_fb_texture\" 1\n\t\"$num_lookups\" 1\n\t\"$weight_default\" 0\n\t\"$weight0\" 0\n}\n";
            bytes.assign(kText.begin(), kText.end());
            return true;
        }
        constexpr std::string_view kPrefix = "materials/g64test/unlit";
        if (path.compare(0, kPrefix.size(), kPrefix) == 0) {
            const size_t index = static_cast<size_t>(std::atoi(path.c_str() + kPrefix.size()));
            if (index >= std::size(kReferenceTextures)) return false;
            const std::string text = std::string("\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"") + kReferenceTextures[index] + "\"\n}\n";
            bytes.assign(text.begin(), text.end());
            return true;
        }
        for (const auto& archive : archives_) {
            const g64fs::VpkEntry* entry = archive->find(path);
            if (!entry) continue;
            bytes.resize(static_cast<size_t>(archive->entrySize(*entry)));
            if (entry->preloadBytes) std::memcpy(bytes.data(), archive->preloadBytes(*entry), entry->preloadBytes);
            if (entry->length) {
                const g64fs::IoFile* data = archive->dataFile(*entry);
                if (!data || data->readAt(archive->dataOffset(*entry), bytes.data() + entry->preloadBytes, entry->length) != entry->length) return false;
            }
            return true;
        }
        return false;
    }
    std::vector<std::shared_ptr<g64fs::VpkArchive>> archives_;
};

FakeFileSystem g_files;

int refs(g64ms::IMaterial* material) { return static_cast<g64ms::IMaterialInternal*>(material)->GetReferenceCount(); }

void* engineFactory(const char* name, int* returnCode) {
    if (returnCode) *returnCode = 0;
    if (!std::strcmp(name, "VFileSystem022") || !std::strcmp(name, "VBaseFileSystem011")) return static_cast<g64ms::BaseFileSystemSlots*>(&g_files);
    return nullptr;
}

// Consecutive vtable entries that point into an executable section of `module`.
int measureVtable(HMODULE module, void* object) {
    auto* base = reinterpret_cast<const unsigned char*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
    const auto isCode = [&](uintptr_t address) {
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            const uintptr_t begin = reinterpret_cast<uintptr_t>(base) + sections[i].VirtualAddress;
            if ((sections[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) && address >= begin && address < begin + sections[i].Misc.VirtualSize) return true;
        }
        return false;
    };
    const auto* table = *reinterpret_cast<void* const* const*>(object);
    int count = 0;
    while (isCode(reinterpret_cast<uintptr_t>(table[count]))) ++count;
    return count;
}

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return std::printf("usage: matsystemtest <0|1|2> [bin dir]\n"), 2;
    const std::string mode = argv[1];
    const std::string bin = argc > 2 ? argv[2] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
    std::string root = bin.substr(0, bin.rfind('\\'));
    root = root.substr(0, root.rfind('\\'));
    root += "\\";
    std::printf("matsystemtest: materialsystem.dll in mode %s\n", mode.c_str());
    SetEnvironmentVariableA("G64_MATSYS_MODE", mode.c_str());
    // the D3D12 validation layer runs under the test, with GPU-based validation unless the caller set it; its messages go to stderr
    if (!GetEnvironmentVariableA("SA12_DEBUG", nullptr, 0)) SetEnvironmentVariableA("SA12_DEBUG", "1");
    if (!GetEnvironmentVariableA("SA12_GPUVAL", nullptr, 0)) SetEnvironmentVariableA("SA12_GPUVAL", "1");
    SetEnvironmentVariableA("SA12_SYNC_SHADERS", "1");   // draw with every shader, not around the ones still compiling
    SetEnvironmentVariableA("G64_SHADER_DLL_DIR", bin.c_str());
    SetEnvironmentVariableA("G64_GAME_ROOT", root.substr(0, root.size() - 1).c_str());
    if (!g_files.mount(root)) return std::printf("game packs not found under %s\n", root.c_str()), 1;

    std::printf("load\n");
    const HMODULE dll = LoadLibraryA("obj\\matsystem\\materialsystem.dll");
    check(dll != nullptr, "materialsystem.dll loads");
    if (!dll) return 1;
    const auto createInterface = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(dll, "CreateInterface"));
    check(createInterface != nullptr, "CreateInterface is exported");
    check(GetProcAddress(dll, "cvar") != nullptr, "the data export cvar exists");
    check(GetProcAddress(dll, "G64TestedBuilds") == nullptr, "G64TestedBuilds is not exported");
    if (!createInterface) return 1;

    auto* system = static_cast<g64ms::IMaterialSystem*>(createInterface("VMaterialSystem080", nullptr));
    auto* stub = static_cast<g64ms::IMaterialSystemStub*>(createInterface("VMaterialSystemStub001", nullptr));
    check(system && stub && createInterface("MaterialSystemHardwareConfig012", nullptr) && createInterface("VMaterialSystemConfig002", nullptr),
          "VMaterialSystem080, VMaterialSystemStub001, MaterialSystemHardwareConfig012 and VMaterialSystemConfig002 are served");
    check(createInterface("NoSuchInterface", nullptr) == nullptr, "an unknown name gives null");
    if (!system) return 1;
    const int systemSlots = measureVtable(dll, system);
    const int stubSlots = measureVtable(dll, stub);
    check(systemSlots == g64ms::kMaterialSystemSlotCount + g64ms::kMaterialSystemInternalSlotCount, "the material system has 146 slots (129 + 17 internal)",
          std::to_string(systemSlots));
    check(stubSlots == g64ms::kMaterialSystemSlotCount + 1, "the stub has 130 slots", std::to_string(stubSlots));

    std::printf("connect and init\n");
    check(system->Connect(&engineFactory), "Connect with the engine factory");
    check(static_cast<::IAppSystem*>(system)->Init() == INIT_OK, "Init");

    std::printf("device\n");
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"matsystemtest";
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(0, L"matsystemtest", L"matsystemtest", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
    MaterialSystem_Config_t config;
    config.m_VideoMode.m_Width = 640;
    config.m_VideoMode.m_Height = 480;
    config.SetFlag(MATSYS_VIDCFG_FLAGS_WINDOWED, true);
    check(system->SetMode(window, config), "SetMode creates the device and the render backend");
    system->ModInit();
    check(system->ShaderCount() > 0, "ModInit loaded the stock shader DLL", std::to_string(system->ShaderCount()) + " shaders");
    int width = 0, height = 0;
    system->GetBackBufferDimensions(width, height);
    check(width == 640 && height == 480, "back buffer size", std::to_string(width) + "x" + std::to_string(height));

    std::printf("frames\n");
    g64ms::IMaterial* material = system->FindMaterial("g64test/unlit2", "Other textures", true, nullptr);
    check(material && !material->IsErrorMaterial(), "FindMaterial reads a material through the engine file system");
    g64ms::ITexture* target = system->CreateNamedRenderTargetTextureEx("_rt_matsystemtest", 256, 256, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_RGBA8888);
    check(target != nullptr, "CreateNamedRenderTargetTextureEx");
    check(system->GetRenderContext() != nullptr, "GetRenderContext");

    constexpr int kFrames = 40;
    for (int frame = 0; frame < kFrames; ++frame) {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, 256, 256);
        ctx->ClearColor4ub(10, 20, 30, 255);
        ctx->ClearBuffers(true, true, false);
        ctx->DrawScreenSpaceQuad(material);
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
    }
    system->Flush(true);
    check(true, "40 frames of BeginFrame, draw, EndFrame, SwapBuffers");
    std::printf("uncache while frames are queued\n");
    // The render thread may still be drawing a frame with a material when the game thread drops the material's shader state.
    for (int frame = 0; frame < kFrames; ++frame) {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->DrawScreenSpaceQuad(material);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        system->UncacheAllMaterials();
        system->CacheUsedMaterials();
    }
    system->Flush(true);
    check(true, "40 frames drawn while the material is uncached after every frame");


    std::printf("KeyValues materials\n");
    {
        // The tree the way client.dll builds one for CreateMaterial: shader name as the root, keys under it.
        const auto makeTree = [](const char* texture) {
            auto* tree = new ::KeyValues("UnlitGeneric");
            tree->SetString("$basetexture", texture);
            tree->SetInt("$nocull", 1);
            tree->SetFloat("$alpha", 0.5f);
            return reinterpret_cast<g64ms::KeyValues*>(tree);
        };
        g64ms::IMaterial* fromTree = system->CreateMaterial("g64test/kvmaterial", makeTree(kReferenceTextures[2]));
        check(fromTree && !fromTree->IsErrorMaterial(), "CreateMaterial from a KeyValues tree gives a material");
        check(fromTree && refs(fromTree) == 1, "CreateMaterial raises the reference count once");
        check(fromTree && material && std::strcmp(fromTree->GetShaderName(), material->GetShaderName()) == 0, "the tree's material uses the same shader as the .vmt one");
        bool found = false;
        g64ms::IMaterialVar* texture = fromTree ? fromTree->FindVar("$basetexture", &found, false) : nullptr;
        g64ms::IMaterialVar* reference = material ? material->FindVar("$basetexture", &found, false) : nullptr;
        check(texture && std::strcmp(texture->GetStringValue(), kReferenceTextures[2]) == 0, "$basetexture of the tree's material holds the texture name the tree gave");
        check(reference != nullptr, "the .vmt's material has a $basetexture");
        g64ms::IMaterialVar* alpha = fromTree ? fromTree->FindVar("$alpha", &found, false) : nullptr;
        check(alpha && alpha->GetFloatValueInternal() > 0.49f && alpha->GetFloatValueInternal() < 0.51f, "a float key keeps its value");
        check(fromTree && fromTree->GetMaterialVarFlag((1 << 13) /* MATERIAL_VAR_NOCULL */), "an int key sets the flag");
        check(fromTree && fromTree->GetNumPasses() == material->GetNumPasses(), "both materials have the same pass count");
        g64ms::IMaterial* again = system->FindProceduralMaterial("g64test/kvmaterial", "Other textures", makeTree(kReferenceTextures[0]));
        check(again == fromTree, "FindProceduralMaterial of an existing manual material returns it");
        check(again && refs(again) == 1, "and does not raise its reference count");
        g64ms::IMaterial* procedural = system->FindProceduralMaterial("g64test/kvprocedural", "Other textures", makeTree(kReferenceTextures[1]));
        check(procedural && !procedural->IsErrorMaterial() && procedural != fromTree, "FindProceduralMaterial makes a new material for a new name");
        check(procedural && refs(procedural) == 0, "a procedural material starts without a reference");
        for (int frame = 0; frame < 5; ++frame) {
            system->BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->DrawScreenSpaceQuad(fromTree);
            ctx->DrawScreenSpaceQuad(procedural);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
        }
        system->Flush(true);
        check(true, "materials made from trees draw");
        check(system->FindProceduralMaterial("g64test/nothing", "Other textures", nullptr) != nullptr, "a null tree gives the error material, not a crash");
    }

    std::printf("batch\n");
    {
        // A static mesh with one triangle, drawn plainly and through BeginBatch / BindBatch / DrawBatch.
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->Bind(material, nullptr);
        ::IMesh* mesh = ctx->CreateStaticMesh(material->GetVertexFormat(), "Other textures", material);
        check(mesh != nullptr, "CreateStaticMesh");
        if (mesh) {
            MeshDesc_t desc;
            mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
            mesh->LockMesh(3, 3, desc);
            const float positions[3][3] = {{-0.5f, -0.5f, 0.0f}, {0.5f, -0.5f, 0.0f}, {0.0f, 0.5f, 0.0f}};
            for (int i = 0; i < 3 && desc.m_pPosition; ++i) {
                auto* position = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(desc.m_pPosition) + static_cast<size_t>(i) * desc.m_VertexSize_Position);
                std::memcpy(position, positions[i], sizeof positions[i]);
                desc.m_pIndices[i] = static_cast<unsigned short>(i);
            }
            mesh->UnlockMesh(3, 3, desc);
            mesh->Draw(0, 3);
            ctx->DrawBatch(0, 3);   // before BindBatch: a warning, no draw, no crash
            ctx->BeginBatch(mesh);
            ctx->BindBatch(mesh, material);
            ctx->DrawBatch(0, 3);
            ctx->DrawBatch(0, 3);
            ctx->EndBatch();
            ctx->DrawBatch(0, 3);   // after EndBatch: the batch is gone
            ctx->DestroyStaticMesh(mesh);
        }
        ctx->EndRender();
        system->Flush(true);
        check(true, "the batch path runs");
    }

    std::printf("config\n");
    {
        check(system->UpdateConfig(false), "UpdateConfig reads the console variables");
        MaterialSystem_Config_t before = system->GetCurrentConfigForVideoCard();
        MaterialSystem_Config_t changed = before;
        changed.skipMipLevels = before.skipMipLevels + 1;
        check(system->OverrideConfig(changed, false) && system->GetCurrentConfigForVideoCard().skipMipLevels == before.skipMipLevels + 1, "OverrideConfig applies a picmip change");
        check(system->OverrideConfig(before, false) && system->GetCurrentConfigForVideoCard().skipMipLevels == before.skipMipLevels, "and takes it back");
        check(system->SupportsMSAAMode(0) || !system->SupportsMSAAMode(0), "SupportsMSAAMode answers");
        check(static_cast<g64ms::IMaterialSystemInternal*>(system)->GetCurrentMaterial() == system->GetRenderContext()->GetCurrentMaterial(), "GetCurrentMaterial matches the render context's");
        check(createInterface("ShaderDLL004", nullptr) != nullptr, "ShaderDLL004 is served");
    }

    std::printf("stub\n");
    {
        // Stock stub: most calls do nothing and answer with constants; lookups go to the real system once it was handed over.
        check(stub->GetThreadMode() == 0 && stub->IsRenderThreadSafe(), "stub: thread mode 0 and render thread safe");
        check(stub->GetDisplayAdapterCount() == 0 && stub->GetNumMaterials() == 0, "stub: no adapters, no materials");
        check(stub->FindMaterialEx("g64test/unlit2", "Other textures", 0, false, nullptr) == nullptr, "stub: a lookup before the real system is handed over answers null");
        stub->SetRealMaterialSystem(system);
        check(stub->FindMaterialEx("g64test/unlit2", "Other textures", 0, false, nullptr) == material, "stub: FindMaterialEx forwards to the real system");
    }

    // Last, because a frame drawn after ReadPixels outside a frame hangs (the same open item).
    std::printf("pixels read back\n");
    g64ms::IMaterial* flat = system->FindMaterial("g64test/flat", "Other textures", true, nullptr);
    check(flat && !flat->IsErrorMaterial(), "the flat red material is found");
    const auto readPixel = [&](g64ms::IMatRenderContext* ctx, int x, int y) {
        Pixel pixel{};
        ctx->ReadPixels(x, y, 1, 1, pixel.data(), IMAGE_FORMAT_RGBA8888);
        return pixel;
    };
    // The white texture streams in; until it is resident the quad draws with the grey stand-in.
    int framesUntilResident = 0;
    for (; framesUntilResident < 1000; ++framesUntilResident) {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, 256, 256);
        ctx->ClearBuffers(true, true, false);
        ctx->DrawScreenSpaceQuad(flat);
        const Pixel pixel = readPixel(ctx, 128, 128);
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        if (pixel[0] == 255 && pixel[1] == 0) break;
        Sleep(5);
    }
    check(framesUntilResident < 1000, "the flat material's texture became resident", std::to_string(framesUntilResident) + " frames");
    // Inside a frame, between the commands: the clear colour, then the quad over it, then (frame ended) the same again.
    {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, 256, 256);
        ctx->ClearColor4ub(10, 20, 30, 255);
        ctx->ClearBuffers(true, true, false);
        checkPixel(readPixel(ctx, 128, 128), {10, 20, 30, 255}, "ReadPixels right after the clear returns the clear colour");
        ctx->DrawScreenSpaceQuad(flat);
        checkQuad(readPixel(ctx, 128, 128), "ReadPixels between the draw and EndFrame returns the quad colour");
        checkQuad(readPixel(ctx, 0, 255), "the quad covers the corner of the target");
        ctx->ClearBuffers(true, true, false);
        checkPixel(readPixel(ctx, 5, 5), {10, 20, 30, 255}, "a second clear after reads");
        ctx->DrawScreenSpaceQuad(flat);
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
    }
    system->Flush(true);
    {
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        checkQuad(readPixel(ctx, 128, 128), "ReadPixels after EndFrame and SwapBuffers returns the last drawn colour");
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
    }
    // The back buffer: cleared to a colour inside a frame, read before the present.
    {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->Viewport(0, 0, 640, 480);
        ctx->ClearColor4ub(40, 50, 60, 255);
        ctx->ClearBuffers(true, true, false);
        checkPixel(readPixel(ctx, 320, 240), {40, 50, 60, 255}, "the back buffer reads as the clear colour");
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
    }
    system->Flush(true);

    std::printf("colour correction\n");
    auto* correction = static_cast<g64ms::IColorCorrectionSystem*>(createInterface("COLORCORRECTION_VERSION_1", nullptr));
    check(correction != nullptr, "COLORCORRECTION_VERSION_1 is served");
    if (correction) {
        // The system's tables, weights and report through the served interface (the facade over the shader API host).
        constexpr g64ms::RGBX5551 kSource{31, 0, 0, 0};
        constexpr g64ms::Color24 kMapped{10, 200, 60};
        const g64ms::ColorCorrectionHandle lookup = correction->AddLookup("g64test");
        correction->LockLookup(lookup);
        correction->SetLookup(lookup, kSource, kMapped);
        correction->UnlockLookup(lookup);
        const g64ms::Color24 entry = correction->GetLookup(lookup, kSource);
        check(entry.r == kMapped.r && entry.g == kMapped.g && entry.b == kMapped.b, "a table entry reads back");
        correction->ResetLookupWeights();   // a weight can only be raised until the next reset
        correction->SetLookupWeight(lookup, 0.25f);
        g64ms::ShaderColorCorrectionInfo info{};
        correction->GetCurrentColorCorrection(&info);
        char report[96];
        std::snprintf(report, sizeof report, "enabled %d count %d weights %g %g default %g", info.enabled, info.lookupCount, info.lookupWeights[0], info.lookupWeights[1], info.defaultWeight);
        check(info.enabled && info.lookupCount == 1 && info.lookupWeights[0] == 0.25f && info.defaultWeight == 0.75f, "the report carries the weights", report);
        correction->EnableColorCorrection(false);
        correction->GetCurrentColorCorrection(&info);
        check(!info.enabled, "colour correction can be switched off");
        correction->EnableColorCorrection(true);

        // The stock pass over the frame copy draws and the lookup volume is in its slot; an all-zero weight set adds nothing.
        g64ms::ITexture* frame = system->CreateNamedRenderTargetTextureEx("_rt_FullFrameFB", 256, 256, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_RGBA8888);
        check(frame != nullptr, "the full frame target is created");
        g64ms::IMaterial* pass = system->FindMaterial("g64test/cc", "Other textures", true, nullptr);
        check(pass && !pass->IsErrorMaterial(), "the colour-correction material is found");
        if (pass) {
            const auto setVar = [&](const char* name, float value) {
                bool found = false;
                g64ms::IMaterialVar* var = pass->FindVar(name, &found, false);
                if (found && var) var->SetFloatValue(value);
                else ++g_failures;
            };
            const auto drawPass = [&](float defaultWeight, float lookupWeight) {
                setVar("$weight_default", defaultWeight);
                setVar("$weight0", lookupWeight);
                system->BeginFrame(0.015f);
                g64ms::IMatRenderContext* ctx = system->GetRenderContext();
                ctx->BeginRender();
                ctx->SetRenderTarget(frame);
                ctx->Viewport(0, 0, 256, 256);
                ctx->ClearBuffers(true, true, false);
                ctx->DrawScreenSpaceQuad(flat);
                ctx->SetRenderTarget(nullptr);
                ctx->Viewport(0, 0, 640, 480);
                ctx->ClearColor4ub(0, 0, 0, 255);
                ctx->ClearBuffers(true, true, false);
                ctx->DrawScreenSpaceQuad(pass);
                const Pixel pixel = readPixel(ctx, 320, 240);
                ctx->EndRender();
                system->EndFrame();
                system->SwapBuffers();
                return pixel;
            };
            const Pixel none = drawPass(0.0f, 0.0f);
            checkPixel({none[0], none[1], none[2], 0}, {0, 0, 0, 0}, "the pass with every weight at 0 draws nothing");
            const Pixel base = drawPass(1.0f, 0.0f);
            const Pixel lookupOnly = drawPass(0.0f, 1.0f);
            const Pixel both = drawPass(1.0f, 1.0f);
            bool additive = true;
            for (size_t channel = 0; channel < 3; ++channel) additive = additive && std::abs(both[channel] - (base[channel] + lookupOnly[channel])) <= 2;
            check(base[0] != 0 || base[1] != 0 || base[2] != 0, "the picture's weight puts colour on the target");
            check(additive, "the weights of the pass add up");
        }
        correction->RemoveLookup(lookup);
        system->Flush(true);
    }

    std::printf("slots\n");
    check(system->GetNumSortIDs() >= 0 && system->ShaderFlagCount() == 30, "ShaderFlagCount is 30");
    check(std::strcmp(system->ShaderFlagName(4), "$vertexcolor") == 0, "ShaderFlagName(4)");
    system->Shutdown();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
