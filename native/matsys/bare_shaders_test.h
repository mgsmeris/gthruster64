// A material of every shader the game's shader DLLs register, with next to nothing in it, as CreateMaterial("x", "Shader", {}) or an empty
// .vmt makes it, asked and drawn on each path. A part of drawtest: `drawtest --bare` runs it in processes of its own, so that a
// shader that crashes is named, with the stack, and the ones after it are still tried.
#pragma once
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "test_crash.h"
#include "gmod/imatrendercontext.h"
#include "immediate_context.h"
#include "material.h"
#include "material_dict.h"
#include "parallel_draws.h"
#include "queued_context.h"
#include "queued_mesh.h"
#include "render_queue.h"
#include "shader_system.h"
#include "vmt.h"

extern "C" void Sa12GroupDraws(bool on);
extern "C" void Sa12SetInstancing(bool on);
extern "C" int Sa12DebugErrors(char* first, size_t n);

namespace bareshaderstest {

using namespace g64ms;

// What the material says beside its shader.
struct Variant {
    const char* name;
    const char* body;
};
inline constexpr Variant kVariants[] = {
    {"empty", ""},
    {"base texture", "\t\"$basetexture\" \"nature/sandfloor009a\"\n"},
    {"model", "\t\"$basetexture\" \"nature/sandfloor009a\"\n\t\"$model\" \"1\"\n"},
    {"translucent", "\t\"$basetexture\" \"nature/sandfloor009a\"\n\t\"$translucent\" \"1\"\n\t\"$vertexcolor\" \"1\"\n"},
    {"missing textures", "\t\"$basetexture\" \"g64test/no_such\"\n\t\"$bumpmap\" \"g64test/no_such_bump\"\n\t\"$envmap\" \"env_cubemap\"\n\t\"$normalmap\" \"g64test/no_such_bump\"\n"},
};

// Shared between the parent and the child: where the child is.
struct Progress {
    int shader = 0;
    int failures = 0;
    bool finished = false;
    char where[200] = {};
};

inline Progress* g_progress = nullptr;

// The .vmt files of the materials, materials/g64bare/<shader index>_<variant>.vmt.
class Vmts final : public VmtFileSource {
public:
    explicit Vmts(const LoadedShaderCatalog& catalog, VmtFileSource& rest) : catalog_(catalog), rest_(rest) {}
    bool read(std::string_view path, std::vector<char>& bytes) override {
        constexpr std::string_view kPrefix = "materials/g64bare/";
        if (path.substr(0, kPrefix.size()) != kPrefix) return rest_.read(path, bytes);
        int shader = 0, variant = 0;
        if (sscanf_s(std::string(path.substr(kPrefix.size())).c_str(), "%d_%d", &shader, &variant) != 2) return false;
        const std::string text = "\"" + std::string(catalog_.shaderAt(static_cast<size_t>(shader))->GetName()) + "\"\n{\n" + kVariants[variant].body + "}\n";
        bytes.assign(text.begin(), text.end());
        return true;
    }

private:
    const LoadedShaderCatalog& catalog_;
    VmtFileSource& rest_;
};

struct Parts {
    MaterialDict& dict;
    ShaderSystem& shaders;
    RenderContext& executor;
    ImmediateContext& context;
    TextureServices& textures;
    OcclusionQueries& queries;
    ToneMapping& toneMapping;
    IShaderDevice& device;
    BufferExecutor& parallel;
    std::function<void()> settle;   // waits for the textures asked for
    int width, height;
};

class Test {
public:
    explicit Test(const Parts& parts) : parts_(parts) {}

    void runFrom(int first) {
        const LoadedShaderCatalog& catalog = parts_.shaders.catalog();
        for (int shader = first; shader < static_cast<int>(catalog.size()); ++shader) {
            for (int variant = 0; variant < static_cast<int>(std::size(kVariants)); ++variant) run(shader, variant);
            parts_.device.Present();
        }
    }

private:
    static constexpr int kDraws = 96, kSize = 256;
    static inline const VertexFormat_t kFormat = VERTEX_POSITION | VERTEX_COLOR | VERTEX_TEXCOORD_SIZE(0, 2);

    void at(const char* step) {
        g_progress->shader = shader_;
        _snprintf_s(g_progress->where, _TRUNCATE, "%s, %s: %s", parts_.shaders.catalog().shaderAt(static_cast<size_t>(shader_))->GetName(), kVariants[variant_].name, step);
    }

    void run(int shader, int variant) {
        shader_ = shader;
        variant_ = variant;
        at("loaded");
        Material* material = parts_.dict.find("g64bare/" + std::to_string(shader) + "_" + std::to_string(variant), "Other textures", false);
        if (!material || material->IsErrorMaterial()) {
            std::printf("  FAIL  %s: no material\n", g_progress->where);
            ++g_progress->failures;
            return;
        }
        material->Precache();
        parts_.settle();
        at("asked");
        material->IsTranslucent();
        material->IsAlphaTested();
        material->IsVertexLit();
        material->NeedsPowerOfTwoFrameBufferTexture(true);
        material->NeedsFullFrameBufferTexture(true);
        material->GetMappingWidth();
        material->GetMappingHeight();
        material->GetNumPasses();
        at("drawn at once");
        for (const bool ownFormat : {true, false}) quad(parts_.executor, *material, ownFormat);
        for (BufferExecutor* const workers : {static_cast<BufferExecutor*>(nullptr), &parts_.parallel}) {
            const std::string on = workers ? " by the workers" : " by the render thread";
            at(("drawn" + on).c_str());
            queued(workers, [&](QueuedRenderContext& context, RenderQueue&) {
                for (int i = 0; i < kDraws; ++i) quad(context, *material, i % 2 == 0);
            });
            at(("depth only" + on).c_str());
            queued(workers, [&](QueuedRenderContext& context, RenderQueue&) {
                context.OverrideDepthEnable(true, true);
                context.OverrideColorWriteEnable(true, false);
                for (int i = 0; i < kDraws; ++i) quad(context, *material, i % 2 == 0);
                context.OverrideColorWriteEnable(false, false);
                context.OverrideDepthEnable(false, true);
            });
            at(("instanced" + on).c_str());
            Sa12SetInstancing(true);
            props(workers, *material);
            Sa12SetInstancing(false);
        }
        char first[300] = "";
        if (Sa12DebugErrors(first, sizeof first)) {
            at("validation");
            std::printf("  FAIL  %s: %s\n", g_progress->where, first);
            ++g_progress->failures;
        }
    }

    // `ownFormat`: the mesh the game gets for the bound material; else one of a fixed format, as Lua's mesh library makes.
    void quad(g64ms::IMatRenderContext& context, Material& material, bool ownFormat) {
        context.Bind(static_cast<g64ms::IMaterial*>(&material), nullptr);
        const VertexFormat_t format = ownFormat ? material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED : kFormat;
        IMesh* mesh = ownFormat ? context.GetDynamicMesh(true, nullptr, nullptr, nullptr) : context.GetDynamicMeshEx(kFormat, true, nullptr, nullptr, nullptr);
        if (mesh) drawQuadInMesh(*mesh, format, 0, 0, kSize, kSize);
    }

    template <class Draw>
    void queued(BufferExecutor* workers, const Draw& draw) {
        RenderQueue queue({&parts_.executor, 2, false, workers});
        QueuedRenderContext context({queue, parts_.executor, parts_.textures, parts_.queries, parts_.toneMapping, parts_.width, parts_.height});
        context.ClearBuffers(true, true, false);
        draw(context, queue);
        context.endFrame();
        context.finish();
    }

    void props(BufferExecutor* workers, Material& material) {
        struct Mark { bool on; };
        const auto mark = [](RenderQueue& queue, bool on) {
            auto* command = queue.recording().append<Mark>([](void*, const void* payload) { Sa12GroupDraws(static_cast<const Mark*>(payload)->on); });
            command->on = on;
            queue.recording().markLast(CommandKind::State);
        };
        RenderQueue queue({&parts_.executor, 2, false, workers});
        QueuedRenderContext context({queue, parts_.executor, parts_.textures, parts_.queries, parts_.toneMapping, parts_.width, parts_.height});
        const VertexFormat_t own = material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED, format = own ? own : kFormat;
        IMesh* mesh = context.CreateStaticMesh(format, "drawtest", static_cast<g64ms::IMaterial*>(&material));
        fillQuadMesh(*mesh, format, 0, 0, 16, 16);
        for (int frame = 0; frame < 2; ++frame) {
            context.ClearBuffers(true, true, false);
            for (int i = 0; i < kDraws; ++i) {
                context.Bind(static_cast<g64ms::IMaterial*>(&material), nullptr);
                context.MatrixMode(MATERIAL_MODEL);
                context.LoadIdentity();
                context.Translate(static_cast<float>(i % 16) * 16.0f, static_cast<float>(i / 16) * 16.0f, 0.0f);
                mark(queue, true);
                mesh->Draw();
                mark(queue, false);
            }
            context.LoadIdentity();
            context.endFrame();
        }
        context.DestroyStaticMesh(mesh);
        context.finish();
    }

    Parts parts_;
    int shader_ = 0, variant_ = 0;
};

// The parent: children from the first shader on, each started again after the shader the one before it ended at.
inline int runAll() {
    const std::string name = "g64bareshaders" + std::to_string(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Progress), name.c_str());
    auto* progress = mapping ? static_cast<Progress*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Progress))) : nullptr;
    if (!progress) return 1;
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    int crashed = 0;
    for (int next = 0; !progress->finished;) {
        progress->shader = next;
        std::string command = std::string("\"") + exe + "\" --bare-from " + std::to_string(next) + " " + name;
        STARTUPINFOA start{sizeof start};
        PROCESS_INFORMATION child{};
        if (!CreateProcessA(exe, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &start, &child)) return 1;
        // A shader takes well under a second; one that stops moving hangs.
        DWORD code = STILL_ACTIVE;
        for (int seen = -1, idle = 0; WaitForSingleObject(child.hProcess, 1000) == WAIT_TIMEOUT; idle = progress->shader == seen ? idle + 1 : 0, seen = progress->shader)
            if (idle > 90) {
                std::printf("  no progress for 90 s\n");
                TerminateProcess(child.hProcess, 4);
            }
        GetExitCodeProcess(child.hProcess, &code);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        if (progress->finished) break;
        std::printf("  FAIL  the process ended (%08lX): %s\n", code, progress->where);
        ++crashed;
        next = progress->shader + 1;
        progress->where[0] = 0;
    }
    const int failures = crashed + progress->failures;
    std::printf("bare shaders: %s (%d shaders tried, %d ended the process, %d other failures)\n", failures ? "FAILED" : "all passed", progress->shader + 1, crashed, progress->failures);
    return failures ? 1 : 0;
}

}   // namespace bareshaderstest
