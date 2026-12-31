// Offline test of material streaming (docs/materialsystem-rewrite.md section 16): the first frame of a scene of real materials, with
// every material used for the first time, recorded through the queued context on the render thread. Compared with the same frame
// over a dictionary that loads on the calling thread:
//   - no .vmt is read and no shader is initialised on the render thread while the frames are recorded. The game thread reads the file of a
//     material whose job has not yet, to learn whether it has proxies, and waits only for those that do: stock calls them at the first bind;
//   - a material that is not ready is bound as the hidden stand-in, and draws nothing, until its job ended;
//   - once everything is ready, the pixels equal those of the synchronous path;
//   - the frame times of both paths are reported.
// And of the materials of a model, looked up one after the other without waiting for each: they are what they are with the wait.
// And of materials prefetched by name: they are what they are without the prefetch, whoever asks for them first, with the same messages.
//   materialstreamtest [path to GMod's bin\win64]
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>
#include <utility>
#include <memory>
#include <string>
#include <vector>

#include "gamesdk/console_interface.h"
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
#include "occlusion_queries.h"
#include "tone_mapping.h"
#include "material_dict.h"
#include "shader_system.h"
#include "shader_util.h"
#include "synchronised_runtime.h"
#include "var_block.h"
#include "texture_stack.h"
#include "vpk.h"
#include "../core/g64core.h"

extern "C" const G64Core* G64CoreGet();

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
using Clock = std::chrono::steady_clock;

int g_failures = 0;

void check(bool ok, const char* what, const std::string& detail = "") {
    std::printf("  %s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : ": ", detail.c_str());
    if (!ok) ++g_failures;
}

double millisecondsSince(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// The game's files, read-only. Reads are serialised (the archives share their file handles) and the thread of each is recorded.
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
        {
            std::lock_guard lock(mutex_);
            readers_.insert(std::this_thread::get_id());
        }
        const std::string key = lower(std::string(path));
        std::lock_guard lock(readMutex_);
        for (const auto& archive : archives_) {
            const g64fs::PackEntryId entry = archive->find(key);
            if (entry == g64fs::kNoPackEntry) continue;
            bytes.resize(static_cast<size_t>(archive->entrySize(entry)));
            return g64fs::readEntry(*archive, entry, reinterpret_cast<uint8_t*>(bytes.data()));
        }
        return false;
    }
    bool exists(std::string_view path) override {
        const std::string key = lower(std::string(path));
        for (const auto& archive : archives_)
            if (archive->find(key) != g64fs::kNoPackEntry) return true;
        return false;
    }
    void collect(const std::string& directory, size_t limit, std::vector<std::string>& out) const {
        for (const auto& archive : archives_) collectIn(*archive, directory, limit, out);
    }
    bool readOn(std::thread::id thread) {
        std::lock_guard lock(mutex_);
        return readers_.count(thread) != 0;
    }
    void forgetReaders() {
        std::lock_guard lock(mutex_);
        readers_.clear();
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
    std::mutex readMutex_;
    std::mutex mutex_;
    std::set<std::thread::id> readers_;
};

// The runtime the dictionary calls, recording the threads that initialise materials.
class TracingRuntime final : public MaterialShaderRuntime {
public:
    explicit TracingRuntime(MaterialShaderRuntime& inner) : inner_(inner) {}
    void initialiseMaterial(Material& material) override {
        {
            std::lock_guard lock(mutex_);
            initialisers_.insert(std::this_thread::get_id());
            ++initialised_;
        }
        inner_.initialiseMaterial(material);
    }
    void recomputeState(Material& material) override { inner_.recomputeState(material); }
    void drawMesh(Material& material, int vertexCompression) override { inner_.drawMesh(material, vertexCompression); }
    bool initialisedOn(std::thread::id thread) {
        std::lock_guard lock(mutex_);
        return initialisers_.count(thread) != 0;
    }
    void forget() {
        std::lock_guard lock(mutex_);
        initialisers_.clear();
    }
    size_t initialised() {
        std::lock_guard lock(mutex_);
        return initialised_;
    }

private:
    MaterialShaderRuntime& inner_;
    std::mutex mutex_;
    std::set<std::thread::id> initialisers_;
    size_t initialised_ = 0;
};

g64ms::CreateInterfaceFn g_vstdlibFactory = nullptr;
void* cvarFactory(const char* name, int* returnCode) { return g_vstdlibFactory ? g_vstdlibFactory(name, returnCode) : nullptr; }

bool isSceneShader(const std::string& name) {
    for (const char* wanted : {"LightmappedGeneric", "UnlitGeneric", "VertexLitGeneric", "WorldVertexTransition", "UnlitTwoTexture", "Sprite",
                               "SpriteCard", "Modulate", "DecalModulate", "Cable", "LightmappedReflective"})
        if (lower(name) == lower(wanted)) return true;
    return false;
}

constexpr int kCells = 16;
constexpr int kSize = 512;
constexpr int kCell = kSize / kCells;
constexpr size_t kStorm = kCells * kCells;
constexpr int kMaxFrames = 600;

// Material files in memory, with how often each was read.
class MemoryFiles final : public VmtFileSource {
public:
    explicit MemoryFiles(std::map<std::string, std::string> files) : files_(std::move(files)) {}
    bool read(std::string_view path, std::vector<char>& bytes) override {
        const std::string key = lower(std::string(path));
        const auto file = files_.find(key);
        if (file == files_.end()) return false;
        bytes.assign(file->second.begin(), file->second.end());
        std::lock_guard lock(mutex_);
        ++reads_[key];
        return true;
    }
    bool exists(std::string_view path) override { return files_.count(lower(std::string(path))) != 0; }
    // As an addon does; nothing may read meanwhile.
    void replace(const std::string& path, std::string text) { files_[path] = std::move(text); }
    int reads(const std::string& path) {
        std::lock_guard lock(mutex_);
        return reads_[path];
    }

private:
    std::map<std::string, std::string> files_;
    std::mutex mutex_;
    std::map<std::string, int> reads_;
};

// The warnings since the last call.
class Warnings {
public:
    Warnings() { SetWarnSink([](const char* message) { std::lock_guard lock(mutex()); text() += message; }); }
    ~Warnings() { SetWarnSink(nullptr); }
    std::string take() {
        std::lock_guard lock(mutex());
        return std::exchange(text(), {});
    }

private:
    static std::mutex& mutex() { static std::mutex m; return m; }
    static std::string& text() { static std::string t; return t; }
};

// Everything Lua and the shaders can read of a material: its shader and its variables with their types and values, the flags first.
std::string described(Material* material) {
    if (!material) return "none";
    material->Precache();
    std::string text = std::string(material->IsErrorMaterial() ? "error " : "") + material->shaderName();
    g64ms::IMaterialVar** vars = material->GetShaderParams();
    for (int i = 0; i < material->ShaderParamCount(); ++i)
        text += std::string("\n") + vars[i]->GetName() + " " + std::to_string(static_cast<int>(vars[i]->type())) + " " + vars[i]->GetStringValue();
    return text;
}

// A material of each way a file can hold the flag that is left out when a model asks first, and of the mistakes that are reported.
const std::map<std::string, std::string>& madeMaterials() {
    static const std::map<std::string, std::string> files = {
        {"materials/made/plain.vmt", "\"UnlitGeneric\"\n{\n\"$color\" \"[.5 .25 1]\"\n\"$translucent\" 1\n\"$mine\" \"text\"\n}\n"},
        {"materials/made/ignorez.vmt", "\"UnlitGeneric\"\n{\n\"$alpha\" \".5\"\n\"$ignorez\" 1\n}\n"},
        {"materials/made/ignorezcase.vmt", "\"UnlitGeneric\"\n{\n\"$alpha\" \".5\"\n\"$IgnoreZ\" 1\n}\n"},
        {"materials/made/conditional.vmt", "\"UnlitGeneric\"\n{\n\"$alpha\" \".5\"\n\"!srgb?$ignorez\" 1\n\"srgb?$ignorez\" 1\n}\n"},
        {"materials/made/patchinserts.vmt", "patch\n{\ninclude \"materials/made/plain.vmt\"\ninsert\n{\n\"$ignorez\" 1\n}\n}\n"},
        {"materials/made/patchincludes.vmt", "patch\n{\ninclude \"materials/made/ignorez.vmt\"\nreplace\n{\n\"$alpha\" \".75\"\n}\n}\n"},
        {"materials/made/patchplain.vmt", "patch\n{\ninclude \"materials/made/plain.vmt\"\ninsert\n{\n\"$alpha\" \".75\"\n}\n}\n"},
        {"materials/made/patchmissing.vmt", "patch\n{\ninclude \"materials/made/nothere.vmt\"\ninsert\n{\n\"$alpha\" \".75\"\n}\n}\n"},
        {"materials/made/section.vmt", "\"UnlitGeneric\"\n{\n\"$alpha\" \".5\"\n\">=DX90\"\n{\n\"$ignorez\" 1\n}\n}\n"},
        {"materials/made/shadersection.vmt", "\"UnlitGeneric\"\n{\n\"$alpha\" \".5\"\n\"UnlitGeneric_DX9\"\n{\n\"$ignorez\" 1\n\"$color\" \"[1 0 0]\"\n}\n}\n"},
        {"materials/made/twice.vmt", "\"UnlitGeneric\"\n{\n\"$translucent\" 1\n\"$translucent\" 0\n}\n"},
        {"materials/made/unclosed.vmt", "\"UnlitGeneric\"\n{\n\"$alpha\" \".5\"\n\"Proxies\"\n{\n"},
    };
    return files;
}
// The ones a prefetch puts in the dictionary; it leaves the others to the find that uses them.
const std::set<std::string> kPrefetchable = {"made/plain", "made/patchplain", "made/twice"};

std::string nameOfFile(const std::string& path) { return path.substr(10, path.size() - 14); }

void testPrefetchedMaterials(ShaderSystem& shaders) {
    std::printf("prefetched materials\n");
    Warnings warnings;
    enum class Prefetch { None, Before, After };
    struct Seen {
        std::string first, again, messages;
        bool operator==(const Seen&) const = default;
    };
    const auto look = [&](const std::string& name, bool modelFirst, Prefetch prefetch, bool& added, int& reads) {
        MemoryFiles files(madeMaterials());
        MaterialDict dict(files, shaders.catalog());
        dict.enableStreaming(G64CoreGet());
        dict.setShaderRuntime(&shaders);
        (void)warnings.take();
        const uint64_t loadsBefore = dict.stats().loads;
        if (prefetch == Prefetch::Before) dict.prefetch(name, "Other textures", G64_LOAD);
        added = dict.stats().loads != loadsBefore;
        Seen seen;
        Material* first = dict.find(name, "Other textures", true, G64_LOAD, modelFirst);
        if (prefetch == Prefetch::After) dict.prefetch(name, "Other textures", G64_LOAD);
        seen.first = described(first);
        Material* again = dict.find(name, "Other textures", true, G64_LOAD, !modelFirst);
        seen.again = described(again) + (again == first ? "" : " another");
        seen.messages = warnings.take();
        reads = files.reads("materials/" + name + ".vmt");
        return seen;
    };
    int differences = 0, wronglyAdded = 0, readTwice = 0, modelMatters = 0, withMessages = 0;
    for (const auto& [path, text] : madeMaterials()) {
        const std::string name = nameOfFile(path);
        Seen plain[2];
        for (const bool modelFirst : {false, true}) {
            bool added = false;
            int reads = 0;
            plain[modelFirst] = look(name, modelFirst, Prefetch::None, added, reads);
            withMessages += !plain[modelFirst].messages.empty();
            for (const Prefetch prefetch : {Prefetch::Before, Prefetch::After}) {
                const Seen seen = look(name, modelFirst, prefetch, added, reads);
                if (!(seen == plain[modelFirst])) {
                    ++differences;
                    std::printf("    %s, %s first, prefetched %s:\n%s%s\n    without:\n%s%s\n", name.c_str(), modelFirst ? "a model" : "another", prefetch == Prefetch::Before ? "before" : "after",
                                seen.messages.c_str(), seen.first.c_str(), plain[modelFirst].messages.c_str(), plain[modelFirst].first.c_str());
                }
                if (prefetch == Prefetch::Before) {
                    wronglyAdded += added != (kPrefetchable.count(name) != 0);
                    readTwice += added && reads != 1;
                }
            }
        }
        modelMatters += plain[0].first != plain[1].first;
    }
    check(differences == 0, "a prefetch before or after the first find changes no variable, flag or message, whoever asks first", std::to_string(differences) + " differ");
    check(modelMatters >= 6 && withMessages >= 4, "who asks first matters for the materials with $ignorez, and mistakes are reported",
          std::to_string(modelMatters) + " materials, " + std::to_string(withMessages) + " with messages");
    check(wronglyAdded == 0, "a prefetch adds the materials that depend on their file alone", std::to_string(wronglyAdded) + " wrong");
    check(readTwice == 0, "the file of a prefetched material is read once", std::to_string(readTwice) + " read again");
}

// Lists as a model names them: a page before and after a part of it, twice the same, a missing one, files with mistakes.
void testModelMaterials(ShaderSystem& shaders) {
    std::printf("materials of a model\n");
    constexpr int kRounds = 40;   // the loads end in another order each time
    std::map<std::string, std::string> made = madeMaterials();
    const auto part = [](const char* page) { return std::string("\"Subrect\"\n{\n\"$Pos\" \"8 8\"\n\"$Size\" \"32 32\"\n\"$Material\" \"") + page + "\"\n}\n"; };
    made["materials/made/part.vmt"] = part("made/ignorez");
    made["materials/made/parttwo.vmt"] = part("made/patchinserts");
    made["materials/made/partpatch.vmt"] = "patch\n{\ninclude \"materials/made/part.vmt\"\ninsert\n{\n\"$mine\" 1\n}\n}\n";
    made["materials/made/partless.vmt"] = part("made/nothere");
    const std::vector<std::vector<std::string>> lists = {
        {"made/part", "made/ignorez", "made/plain"},
        {"made/ignorez", "made/part", "made/ignorezcase"},
        {"made/plain", "made/partpatch", "made/nothere", "made/ignorez", "made/ignorez"},
        {"made/parttwo", "made/part", "made/patchinserts", "made/ignorez", "made/section"},
        {"made/partless", "made/conditional", "made/shadersection", "made/patchincludes", "made/patchmissing"},
    };
    Warnings warnings;
    const auto look = [&](const std::vector<std::string>& list, bool ahead) {
        MemoryFiles files(made);
        MaterialDict dict(files, shaders.catalog());
        dict.enableStreaming(G64CoreGet());
        dict.setShaderRuntime(&shaders);
        (void)warnings.take();
        std::vector<Material*> found;
        for (const std::string& name : list) {
            found.push_back(dict.find(name, "Other textures", true, G64_LOAD, true));
            if (ahead) found.back()->loadAhead();
            else (void)found.back()->GetVertexFormat();
        }
        std::vector<std::string> seen;
        for (Material* material : found) seen.push_back(described(material));
        std::istringstream messages(warnings.take());   // of loads side by side: in any order
        std::vector<std::string> lines;
        for (std::string line; std::getline(messages, line);) lines.push_back(line);
        std::sort(lines.begin(), lines.end());
        seen.insert(seen.end(), lines.begin(), lines.end());
        return seen;
    };
    int differences = 0;
    for (const std::vector<std::string>& list : lists) {
        const std::vector<std::string> waited = look(list, false);
        for (int round = 0; round < kRounds; ++round) differences += look(list, true) != waited;
    }
    check(look({"made/part", "made/ignorez"}, false)[1] != look({"made/ignorez", "made/part"}, false)[0], "a page is another material when a model asks for it before its part");
    check(differences == 0, "loaded ahead the materials of a model have the same variables, flags and messages", std::to_string(differences) + " differ");
}

// An addon with another file of the name is mounted between the prefetch and the first find.
void testPrefetchBeforeMount(ShaderSystem& shaders) {
    const std::string path = "materials/made/plain.vmt", name = nameOfFile(path);
    const std::string mounted = "\"UnlitGeneric\"\n{\n\"$alpha\" \".25\"\n}\n";
    const auto fresh = [&](const std::string& text) {
        MemoryFiles files({{path, text}});
        MaterialDict dict(files, shaders.catalog());
        dict.setShaderRuntime(&shaders);
        return described(dict.find(name, "Other textures", true));
    };
    const std::string before = fresh(madeMaterials().at(path)), after = fresh(mounted);
    check(before != after, "the two files give different materials");
    for (const bool prefetchAgain : {false, true}) {
        MemoryFiles files(madeMaterials());
        MaterialDict dict(files, shaders.catalog());
        dict.enableStreaming(G64CoreGet());
        dict.setShaderRuntime(&shaders);
        dict.prefetch(name, "Other textures", G64_LOAD);
        dict.prefetch("made/twice", "Other textures", G64_LOAD);
        Material* found = dict.find("made/twice", "Other textures", true);
        const size_t count = dict.count();
        for (MaterialHandle handle = dict.first(); handle != kInvalidMaterial; handle = dict.next(handle)) dict.at(handle)->Precache();   // no job reads now
        files.replace(path, mounted);
        dict.clearMissing();
        if (prefetchAgain) dict.prefetch(name, "Other textures", G64_LOAD);
        check(described(dict.find(name, "Other textures", true)) == after,
              prefetchAgain ? "a prefetch after a mount reads the mounted file" : "the first find after a mount reads the mounted file");
        check(dict.find("made/twice", "Other textures", true) == found && dict.count() == count, "a material that was found before the mount stays");
        dict.clearMissing();
        check(described(dict.find(name, "Other textures", true)) == after && dict.count() == count, "and the new one stays at the next mount");
    }
}

// Stock reads the .vmt each time it makes a material's variables (0x112A4): a material that was uncached is what its file says at
// its next use, and one that kept its variables is not read again.
void testUncachedMaterialsReadAgain(ShaderSystem& shaders) {
    std::printf("uncached materials\n");
    const std::string path = "materials/made/plain.vmt", name = nameOfFile(path);
    const std::string edited = "\"UnlitGeneric\"\n{\n\"$alpha\" \".25\"\n}\n";
    const auto fresh = [&](const std::string& text) {
        MemoryFiles files({{path, text}});
        MaterialDict dict(files, shaders.catalog());
        dict.setShaderRuntime(&shaders);
        return described(dict.find(name, "Other textures", true));
    };
    const std::string before = fresh(madeMaterials().at(path)), after = fresh(edited);
    for (const bool streaming : {false, true}) {
        const std::string mode = streaming ? "loaded by the workers" : "loaded by the caller";
        MemoryFiles files(madeMaterials());
        MaterialDict dict(files, shaders.catalog());
        if (streaming) dict.enableStreaming(G64CoreGet());
        dict.setShaderRuntime(&shaders);
        Material* material = dict.find(name, "Other textures", true);
        check(described(material) == before, "a material is what its file says", mode);
        const int reads = files.reads(path);
        files.replace(path, edited);
        check(described(material) == before && files.reads(path) == reads, "a loaded material does not read its file again", mode);
        material->Uncache(true);
        check(described(material) == before && files.reads(path) == reads, "nor does one that was uncached with its variables kept", mode);
        material->Uncache(false);
        check(described(material) == after && files.reads(path) == reads + 1, "a material that was uncached reads its file again, once", mode);
        files.replace(path, madeMaterials().at(path));
        material->Refresh();
        check(described(material) == before, "Refresh reads the file as it is then", mode);
        bool found = false;
        material->Uncache(false);
        files.replace(path, edited);
        g64ms::IMaterialVar* alpha = material->FindVar("$alpha", &found, false);
        check(found && alpha && alpha->GetFloatValueInternal() == 0.25f, "a variable asked of an uncached material comes from the file as it is then", mode);
        check(described(material) == after, "and the material that is then loaded is the file's", mode);
    }
}

// Prefetches from two threads while the game thread finds, uncaches and destroys the same materials, and then closes the dictionary.
void testPrefetchRaces(ShaderSystem& shaders) {
    constexpr int kCopies = 12, kSteps = 40000;
    std::map<std::string, std::string> files;
    std::map<std::string, std::string> expected;   // by name, as asked for by a model and by another
    std::vector<std::string> names;
    for (const auto& [path, text] : madeMaterials()) {
        files[path] = text;
        for (int i = 0; i < kCopies; ++i) files["materials/made" + std::to_string(i) + path.substr(14)] = text;
    }
    for (const auto& [path, text] : files) names.push_back(nameOfFile(path));
    {
        MemoryFiles source(files);
        for (const bool onModel : {false, true}) {
            MaterialDict dict(source, shaders.catalog());
            dict.setShaderRuntime(&shaders);
            for (const std::string& name : names) expected[name + (onModel ? " model" : "")] = described(dict.find(name, "Other textures", false, G64_LOAD, onModel));
        }
    }
    MemoryFiles source(files);
    MaterialDict dict(source, shaders.catalog());
    dict.enableStreaming(G64CoreGet());
    dict.setShaderRuntime(&shaders);
    std::atomic<bool> stop{false};
    std::atomic<size_t> prefetches{0};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < 2; ++t)
        threads.emplace_back([&, t] {
            for (size_t i = t * 7; !stop; i += 5 + t) {
                dict.prefetch(names[i % names.size()], "Other textures", t ? G64_STREAM : G64_LOAD);
                ++prefetches;
            }
        });
    int different = 0;
    size_t destroyed = 0;
    uint32_t random = 7;
    for (int step = 0; step < kSteps; ++step) {
        random = random * 1664525 + 1013904223;
        const std::string& name = names[(random >> 8) % names.size()];
        const bool onModel = (random >> 24) % 2 != 0;
        Material* material = dict.find(name, "Other textures", false, G64_LOAD, onModel);
        if (step % 4 == 0) {
            // As UncacheUnusedMaterials does with a material nothing holds; it is read again after.
            material->cancelLoad();
            material->Uncache(false);
        }
        if (step % 4 < 2) {
            const std::string seen = described(material);
            different += seen != expected[name] && seen != expected[name + " model"];
        }
        if (step % 4 != 1) {
            dict.destroy(material);
            ++destroyed;
        }
    }
    check(different == 0, "materials prefetched while they are found, uncached and destroyed are what their files say",
          std::to_string(different) + " differ, " + std::to_string(prefetches.load()) + " prefetches, " + std::to_string(destroyed) + " destroyed");
    dict.cancelLoads();
    const uint64_t closedAt = dict.stats().loads;
    const size_t prefetchesThen = prefetches;
    while (prefetches < prefetchesThen + 2000) std::this_thread::yield();
    stop = true;
    for (std::thread& thread : threads) thread.join();
    check(dict.stats().loads == closedAt, "a prefetch adds nothing once the loads were cancelled for good");
}

// What one run of the scene produced.
struct Run {
    double firstFrameGameMs = 0;       // the game thread's time to find, bind and record the first frame
    double firstFrameDoneMs = 0;       // until the render thread executed it too
    double allReadyMs = 0;             // until every material was ready and drawn
    size_t standIns = 0;               // materials bound as the stand-in in the first frame
    size_t drawnFirstFrame = 0;
    size_t drawnFinal = 0;
    uint64_t sa12DrawsFirst = 0;
    uint64_t sa12DrawsFinal = 0;
    int framesToReady = 0;
    bool gameThreadWork = false;       // a read or an initialisation ran on the game thread
    size_t withProxies = 0;
    bool renderThreadWork = false;
    uint64_t ranByWaiter = 0;
    std::vector<uint8_t> pixels;
};

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string bin = argc > 1 ? argv[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
    std::string root = bin.substr(0, bin.rfind('\\'));
    root = root.substr(0, root.rfind('\\'));
    std::printf("materialstreamtest: material streaming over the queued render context (%s)\n", root.c_str());

    Sa12SetLog([](const char* line) { std::printf("    sa12: %s\n", line); }, nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"materialstreamtest";
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(0, L"materialstreamtest", L"materialstreamtest", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
    auto* manager = static_cast<IShaderDeviceMgr*>(Sa12CreateInterface(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr));
    static ShaderUtil* utilForFactory = nullptr;
    check(manager->Connect([](const char* name, int* returnCode) -> void* {
              if (returnCode) *returnCode = 0;
              return !std::strcmp(name, SHADER_UTIL_INTERFACE_VERSION) ? static_cast<void*>(utilForFactory) : nullptr;
          }) && manager->Init() == INIT_OK,
          "device manager connected and initialised");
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
    LightmapPages lightmaps(*api);
    ShaderUtil util(config, lightmaps);
    util.setShaderApi(api);
    utilForFactory = &util;

    std::vector<std::string> searchPaths = {root + "\\garrysmod"};
    for (const char* pack : {"garrysmod\\garrysmod_dir.vpk", "garrysmod\\fallbacks_dir.vpk", "sourceengine\\hl2_misc_dir.vpk",
                             "sourceengine\\hl2_textures_dir.vpk", "sourceengine\\hl2_pak_dir.vpk"})
        searchPaths.push_back(root + "\\" + pack);
    std::unique_ptr<TextureStack> stack = TextureStack::create(searchPaths);
    check(stack != nullptr, "texture library started");
    if (!stack) return 1;
    HMODULE vstdlib = LoadLibraryExA((bin + "\\vstdlib.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (vstdlib) g_vstdlibFactory = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(vstdlib, "CreateInterface"));
    // connected before a DLL registers its variables, as in the game
    auto* cvar = g_vstdlibFactory ? static_cast<g64sdk::ICvar*>(g_vstdlibFactory("VEngineCvar004", nullptr)) : nullptr;
    if (cvar) cvar->Connect(&cvarFactory);
    ShaderSystem shaders(*api, *shadow, &stack->services(), hardware, &config, vstdlib ? &cvarFactory : nullptr);
    std::string error;
    check(shaders.loadShaderDll(std::wstring(bin.begin(), bin.end()) + L"\\stdshader_dx9.dll", error), "stdshader_dx9.dll loaded", error);
    VpkFiles files;
    check(files.mount(root + "\\"), "game VPKs mounted");

    // The scene: materials of the shaders the draw test covers, picked with a dictionary of their own that also warms the textures and
    // the shader pipelines, so that the two runs below differ only in how the materials are loaded.
    std::vector<std::string> paths, names;
    for (const char* directory : {"materials/dev", "materials/brick", "materials/concrete", "materials/metal", "materials/models/props_c17",
                                  "materials/models/props_junk", "materials/sprites", "materials/effects", "materials/nature", "materials/glass",
                                  "materials/tile", "materials/wood", "materials/vgui", "materials/console", "materials/models/props_combine",
                                  "materials/models/props_lab", "materials/models/props_debris", "materials/models/props_wasteland",
                                  "materials/models/props_interiors", "materials/models/props_building_details", "materials/models/props_buildings",
                                  "materials/models/props_canal", "materials/models/props_foliage", "materials/models/props_trainstation"})
        files.collect(directory, paths.size() + 60, paths);
    constexpr int kPerShader = 40;
    ImmediateContext context(*api, *device);
    {
        MaterialDict probe(files, shaders.catalog());
        probe.setShaderRuntime(&shaders);
        std::map<std::string, int> perShader;
        context.setRenderTarget(api->CreateTexture(kSize, kSize, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "stream rt", "test"),
                                api->CreateDepthTexture(IMAGE_FORMAT_NV_DST24, kSize, kSize, "stream depth", true));
        context.setPixelSpaceMatrices(kSize, kSize);
        for (const std::string& path : paths) {
            if (names.size() >= kStorm) break;
            const std::string name = path.substr(10, path.size() - 14);
            Material* material = probe.find(name, "Other textures", false);
            if (!material || material->IsErrorMaterial() || !material->shader() || !isSceneShader(material->shaderName())) continue;
            if (perShader[material->shaderName()]++ >= kPerShader) continue;
            context.bind(*material);
            if (material->renderState() && material->renderState()->groups[0].passCount > 0 && material->renderState()->vertexFormat != 0)
                context.drawQuad(*material, 0, 0, 8, 8);
            names.push_back(name);
        }
        stack->settle(60000);
    }
    std::printf("  %zu materials of the scene\n", names.size());
    check(names.size() >= 60, "a storm of at least 60 real materials");

    // One run: a dictionary (streaming or not) over the same files, the scene drawn each frame through a queued context whose executor
    // is a render thread, until every material of the scene was drawn.
    const auto runScene = [&](bool streaming) {
        Run run;
        files.forgetReaders();
        TracingRuntime tracer(shaders);
        MaterialDict dict(files, shaders.catalog());
        if (streaming) dict.enableStreaming(G64CoreGet());
        dict.setShaderRuntime(&tracer);
        OcclusionQueries queries(*api);
        ToneMapping toneMapping(*hardware, nullptr);
        RenderContext executor({*api, *device, context, lightmaps, util, stack->services(), queries, &dict.hiddenMaterial()});
        int backWidth = 0, backHeight = 0;
        device->GetBackBufferDimensions(backWidth, backHeight);
        lightmaps.setCurrentPage(LightmapPages::kInvalidPage);
        context.setViewport({0, 0, kSize, kSize});
        context.setPixelSpaceMatrices(kSize, kSize);
        g64ms::RenderQueue queue({&executor, 2, true});
        g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
        const std::thread::id gameThread = std::this_thread::get_id();
        const auto drawFrame = [&](bool firstFrame) {
            size_t drawn = 0, ready = 0;
            queued.ClearColor4ub(255, 0, 255, 255);
            queued.ClearBuffers(true, true, false);
            for (size_t i = 0; i < names.size(); ++i) {
                Material* material = dict.find(names[i], "Other textures", false);
                if (!material) continue;
                queued.Bind(static_cast<g64ms::IMaterial*>(material), nullptr);
                const bool isReady = material->shaderReady();
                ready += isReady;
                if (firstFrame && !isReady) ++run.standIns;
                const ShaderRenderState* state = material->renderState();
                if (!isReady || !state || state->groups[0].passCount == 0 || state->vertexFormat == 0) continue;
                const float cell = static_cast<float>(kCell);
                drawQuadInMesh(*queued.GetDynamicMesh(true, nullptr, nullptr, nullptr), material->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED,
                               static_cast<float>(i % kCells) * cell + 1, static_cast<float>(i / kCells) * cell + 1, cell - 2, cell - 2);
                ++drawn;
            }
            queued.endFrame();
            return std::pair<size_t, size_t>(drawn, ready);
        };
        const auto readDraws = []() {
            uint64_t draws = 0, psos = 0, skipped = 0;
            const char* lastError = "";
            Sa12DrawStats(&draws, &psos, &skipped, &lastError);
            return draws;
        };
        files.forgetReaders();
        tracer.forget();   // what ran while the dictionary was set up (the hidden material's own initialisation) is not part of the frame
        const uint64_t drawsBefore = readDraws();
        const auto start = Clock::now();
        auto [drawn, ready] = drawFrame(true);
        run.firstFrameGameMs = millisecondsSince(start);
        run.drawnFirstFrame = drawn;
        queued.finish();
        run.firstFrameDoneMs = millisecondsSince(start);
        run.sa12DrawsFirst = readDraws() - drawsBefore;
        run.gameThreadWork = files.readOn(gameThread) || tracer.initialisedOn(gameThread);
        run.renderThreadWork = files.readOn(queue.executorThread()) || tracer.initialisedOn(queue.executorThread());
        int frame = 1;
        while (ready < names.size() && frame < kMaxFrames) {
            std::tie(drawn, ready) = drawFrame(false);
            ++frame;
            if (ready < names.size()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        run.framesToReady = frame;
        // the frame every material is ready for: its pixels are the ones compared
        queued.finish();
        const uint64_t drawsMid = readDraws();
        std::tie(drawn, ready) = drawFrame(false);
        queued.finish();
        run.allReadyMs = millisecondsSince(start);
        run.drawnFinal = drawn;
        run.sa12DrawsFinal = readDraws() - drawsMid;
        run.pixels.resize(static_cast<size_t>(kSize) * kSize * 4);
        queued.ReadPixels(0, 0, kSize, kSize, run.pixels.data(), IMAGE_FORMAT_RGBA8888);
        run.ranByWaiter = dict.loader().stats().ranByWaiter;
        for (const std::string& name : names)
            if (Material* material = dict.find(name, "Other textures", false)) run.withProxies += material->HasProxy();
        // Nobody makes a proxy here, so none can tell how often it runs: also of a material that is loaded and never bound.
        Material* unbound = nullptr;
        for (const std::string& path : paths) {
            const std::string name = path.substr(10, path.size() - 14);
            if (std::find(names.begin(), names.end(), name) != names.end()) continue;
            unbound = dict.find(name, "Other textures", false);
            if (unbound) unbound->Precache();
            if (unbound && unbound->HasProxy()) break;
        }
        check(unbound && unbound->HasProxy() && !unbound->countsProxies(), "the proxies of a material that was never bound are known",
              unbound ? unbound->GetName() : "no material");
        queued.finish();
        const LoaderStats loader = dict.loader().stats();
        std::printf("  %s: first frame %.1f ms on the game thread, %.1f ms until executed, %.1f ms until all %zu were ready (%d frames); %zu stand-ins in the first frame, %zu quads drawn first / %zu last; loader: %llu jobs, %llu by the scheduler, %llu taken over, %.1f ms of job time\n",
                    streaming ? "streaming  " : "synchronous", run.firstFrameGameMs, run.firstFrameDoneMs, run.allReadyMs, names.size(), run.framesToReady,
                    run.standIns, run.drawnFirstFrame, run.drawnFinal, static_cast<unsigned long long>(loader.scheduled),
                    static_cast<unsigned long long>(loader.ranByScheduler), static_cast<unsigned long long>(loader.ranByWaiter), loader.jobMilliseconds);
        return run;
    };

    std::printf("first-use storm\n");
    const Run synchronous = runScene(false);
    const Run streamed = runScene(true);
    std::printf("  first frame on the game thread: %.1f ms synchronous, %.1f ms streaming (%.1fx)\n", synchronous.firstFrameGameMs, streamed.firstFrameGameMs,
                synchronous.firstFrameGameMs / (std::max)(streamed.firstFrameGameMs, 0.001));

    check(synchronous.gameThreadWork, "the synchronous dictionary reads and initialises on the game thread (the instrument sees inline work)");
    check(!streamed.renderThreadWork, "streaming: no .vmt read and no shader initialisation on the render thread");
    check(streamed.ranByWaiter <= streamed.withProxies, "streaming: only materials with proxies are waited for",
          std::to_string(streamed.ranByWaiter) + " jobs taken over, " + std::to_string(streamed.withProxies) + " with proxies");
    check(streamed.standIns > 0, "streaming: materials not ready were bound as the stand-in in the first frame", std::to_string(streamed.standIns));
    check(streamed.drawnFirstFrame + streamed.standIns <= names.size() && streamed.sa12DrawsFirst <= streamed.drawnFirstFrame * 4 + 8,
          "streaming: the stand-in drew nothing (sa12 saw draws for ready materials only)");
    check(synchronous.drawnFinal == names.size() || synchronous.drawnFinal + 16 >= names.size(), "the synchronous run drew the scene");
    check(streamed.drawnFinal == synchronous.drawnFinal, "streaming: the same materials drew once everything was ready",
          std::to_string(streamed.drawnFinal) + " / " + std::to_string(synchronous.drawnFinal));
    check(streamed.sa12DrawsFinal == synchronous.sa12DrawsFinal, "streaming: sa12 made the same draw calls as the synchronous path", std::to_string(streamed.sa12DrawsFinal) + " / " + std::to_string(synchronous.sa12DrawsFinal));
    size_t differ = 0;
    for (size_t i = 0; i < streamed.pixels.size() && i < synchronous.pixels.size(); ++i) differ += streamed.pixels[i] != synchronous.pixels[i];
    check(differ == 0 && streamed.pixels.size() == synchronous.pixels.size(), "streaming: the final pixels equal the synchronous path's", std::to_string(differ) + " bytes differ");
    check(streamed.firstFrameGameMs < synchronous.firstFrameGameMs, "streaming: the first frame costs the game thread less");
    char first[300];
    const int validation = Sa12DebugErrors(first, sizeof first);
    check(validation == 0, "D3D12 validation layer: no errors", validation ? first : "");

    // Many threads asking for the same materials while their jobs run: whoever asks first for the result takes the job over, the rest wait.
    std::printf("contention\n");
    {
        TracingRuntime tracer(shaders);
        MaterialDict dict(files, shaders.catalog());
        dict.enableStreaming(G64CoreGet());
        dict.setShaderRuntime(&tracer);
        constexpr int kThreads = 6;
        std::atomic<size_t> readyCount{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t)
            threads.emplace_back([&, t] {
                for (size_t i = 0; i < names.size(); ++i) {
                    const size_t index = (i + static_cast<size_t>(t) * 17) % names.size();
                    Material* material = dict.find(names[index], "Other textures", false);
                    if (!material) continue;
                    if (t % 2) material->Precache();
                    else (void)material->GetVertexFormat();
                    readyCount += material->shaderReady();
                }
            });
        for (std::thread& thread : threads) thread.join();
        check(readyCount == names.size() * kThreads, "every thread found every material ready after waiting for it", std::to_string(readyCount.load()));
        check(tracer.initialised() <= names.size() + 8, "each material was initialised once however many threads asked", std::to_string(tracer.initialised()));
        const int errors = Sa12DebugErrors(first, sizeof first);
        check(errors == 0, "D3D12 validation layer: no errors", errors ? first : "");
    }

    // A material is refreshed while the render thread stands still: nothing waits for it, and what the recorded draws use lives as long
    // as they need it and no longer.
    std::printf("refreshes between draws\n");
    {
        MaterialDict dict(files, shaders.catalog());
        dict.setShaderRuntime(&shaders);
        OcclusionQueries queries(*api);
        ToneMapping toneMapping(*hardware, nullptr);
        RenderContext executor({*api, *device, context, lightmaps, util, stack->services(), queries, &dict.hiddenMaterial()});
        int backWidth = 0, backHeight = 0;
        device->GetBackBufferDimensions(backWidth, backHeight);
        context.setViewport({0, 0, kSize, kSize});
        context.setPixelSpaceMatrices(kSize, kSize);
        g64ms::RenderQueue queue({&executor, 2, true});
        g64ms::SynchronisedRuntime runtime(shaders, queue);
        dict.setShaderRuntime(&runtime);
        {
            g64ms::QueuedRenderContext queued({queue, executor, stack->services(), queries, toneMapping, backWidth, backHeight});
            runtime.onMaterialGone([](void* self, const Material& gone) { static_cast<g64ms::QueuedRenderContext*>(self)->forgetMaterial(gone); }, &queued);
            const auto draw = [&](Material& material) {
                queued.Bind(static_cast<g64ms::IMaterial*>(&material), nullptr);
                drawQuadInMesh(*queued.GetDynamicMesh(true, nullptr, nullptr, nullptr), material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED, 1, 1, 8, 8);
            };
            const auto sa12Draws = [] {
                uint64_t draws = 0, psos = 0, skipped = 0;
                const char* lastError = "";
                Sa12DrawStats(&draws, &psos, &skipped, &lastError);
                return draws;
            };
            std::vector<Material*> usable;
            for (size_t i = 0; i < names.size() && usable.size() < 3; ++i) {
                Material* material = dict.find(names[i], "Other textures", false);
                if (!material) continue;
                material->Precache();
                const ShaderRenderState* state = material->renderState();
                if (state && state->groups[0].passCount > 0 && state->vertexFormat != 0 && !material->HasProxy() && material->GetReferenceCount() == 0 && !material->subRectPage()) usable.push_back(material);
            }
            check(usable.size() == 3, "three plain materials of the scene to refresh");
            if (usable.size() == 3) {
                Material& material = *usable[0];
                draw(material);     // its textures are there for the draws that are counted
                queued.finish();
                uint64_t before = sa12Draws();
                draw(material);
                queued.finish();
                const uint64_t drawsOfOne = sa12Draws() - before;

                // Stands still until told, or for as long as a wait that should not be there takes to show.
                std::atomic<bool> go{false};
                const auto stop = [&] {
                    go = false;
                    queue.post([](void*, void* flag) {
                        const auto end = Clock::now() + std::chrono::seconds(5);
                        while (!*static_cast<std::atomic<bool>*>(flag) && Clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }, &go);
                };
                before = sa12Draws();
                stop();
                const uint64_t waitsBefore = queue.stats().gameWaits;
                std::vector<std::weak_ptr<ShaderRenderState>> states;
                for (int i = 0; i < 6; ++i) {
                    draw(material);
                    states.push_back(material.sharedRenderState());
                    if (i % 3 == 0) material.Refresh();
                    else if (i % 3 == 1) material.RefreshPreservingMaterialVars();
                    else material.RecomputeStateSnapshots();
                }
                const auto alive = [&] { return std::count_if(states.begin(), states.end(), [](const auto& state) { return !state.expired(); }); };
                check(queue.stats().gameWaits == waitsBefore, "refreshes between draws do not wait for the render thread",
                      std::to_string(queue.stats().gameWaits - waitsBefore) + " waits");
                check(alive() == 6, "each recorded draw keeps the state it was recorded with", std::to_string(alive()));
                check(material.GetReferenceCount() == 1, "the frame holds the material once", std::to_string(material.GetReferenceCount()));
                draw(material);
                go = true;
                queued.endFrame();
                queued.finish();
                check(sa12Draws() - before == 7 * drawsOfOne && drawsOfOne > 0, "and draws with it", std::to_string(sa12Draws() - before) + " draws, " + std::to_string(drawsOfOne) + " each");
                check(alive() == 0 && material.GetReferenceCount() == 0, "the states go with the frame", std::to_string(alive()) + " left");

                // A script that refreshes without end within a frame.
                constexpr int kMost = g64ms::SynchronisedRuntime::kMaxReplacedPerFrame;
                states.clear();
                std::ptrdiff_t most = 0;
                for (int i = 0; i < 2 * kMost + 100; ++i) {
                    draw(material);
                    states.push_back(material.sharedRenderState());
                    material.RefreshPreservingMaterialVars();
                    if (i % 64 == 63) most = (std::max)(most, alive());
                }
                check(most > 0 && most <= kMost + 1, "a frame holds a bounded number of replaced states", std::to_string(most) + " at most");
                draw(material);
                queued.endFrame();
                queued.finish();
                check(alive() == 0, "which all go with it", std::to_string(alive()) + " left");

                // The frame's reference is none of the game's: it keeps neither the variables of a refreshed material nor a deleted one.
                Material& kept = *usable[1];
                bool found = false;
                kept.KeepVarsWhileReferenced();
                g64ms::IMaterialVar* own = kept.FindVar("$alpha", &found, false);
                kept.IncrementReferenceCount();
                draw(kept);
                kept.Refresh();
                check(kept.FindVar("$alpha", &found, false) == own, "a material that keeps its variables has the same ones after a refresh while it is held");
                kept.DecrementReferenceCount();
                own->SetFloatValue(0.25f);
                draw(kept);
                kept.Refresh();
                check(kept.FindVar("$alpha", &found, false)->GetFloatValueInternal() != 0.25f, "and new ones once only a frame holds it");

                Material* gone = usable[2];
                draw(*gone);
                size_t count = dict.count();
                gone->DeleteIfUnreferenced();
                check(dict.count() == count, "a material that is still drawn is not deleted");
                gone->Uncache(false);
                gone->DeleteIfUnreferenced();
                check(dict.count() == count - 1, "an uncached one is, after its draws");
                check(queued.GetCurrentMaterial() == static_cast<g64ms::IMaterial*>(&dict.hiddenMaterial()), "and is not the bound one any more");
                before = sa12Draws();
                drawQuadInMesh(*queued.GetDynamicMesh(true, nullptr, nullptr, nullptr), material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED, 1, 1, 8, 8);
                queued.finish();
                check(sa12Draws() == before, "so a draw without a bind of its own draws nothing");
                draw(material);
                queued.finish();
            }
        }
        dict.setShaderRuntime(&shaders);
        const int errors = Sa12DebugErrors(first, sizeof first);
        check(errors == 0, "D3D12 validation layer: no errors", errors ? first : "");
    }

    // Lua reads the variables' names (GetKeyValues). Stock keeps them in lower case whatever the shader or the file writes, so they
    // cannot depend on which of the load jobs came first.
    std::printf("variable names\n");
    {
        using Names = std::vector<std::vector<std::string>>;
        const auto loadNames = [&](bool streaming, bool backwards) {
            MaterialDict dict(files, shaders.catalog());
            if (streaming) dict.enableStreaming(G64CoreGet());
            dict.setShaderRuntime(&shaders);
            std::vector<Material*> materials(names.size());
            for (size_t i = 0; i < names.size(); ++i) {
                const size_t index = backwards ? names.size() - 1 - i : i;
                materials[index] = dict.find(names[index], "Other textures", false);
                if (materials[index]) materials[index]->requestLoad(G64_LOAD);
            }
            Names all(names.size());
            for (size_t i = 0; i < names.size(); ++i) {
                if (!materials[i]) continue;
                materials[i]->Precache();
                g64ms::IMaterialVar** vars = materials[i]->GetShaderParams();
                for (int v = 0; v < materials[i]->ShaderParamCount(); ++v) all[i].push_back(vars[v]->GetName());
            }
            return all;
        };
        const Names inOrder = loadNames(false, false);
        size_t count = 0, otherCase = 0;
        for (const std::vector<std::string>& material : inOrder)
            for (const std::string& name : material) ++count, otherCase += name != lower(name);
        check(count > names.size() * 6 && otherCase == 0, "every name is in lower case", std::to_string(otherCase) + " of " + std::to_string(count) + " are not");
        check(loadNames(false, true) == inOrder, "the names are the same loaded backwards");
        bool same = true;
        for (int round = 0; round < 6; ++round) same &= loadNames(true, round % 2 != 0) == inOrder;
        check(same, "the names are the same loaded by the workers, forwards and backwards");
    }

    testModelMaterials(shaders);
    testPrefetchedMaterials(shaders);
    testPrefetchBeforeMount(shaders);
    testUncachedMaterialsReadAgain(shaders);
    testPrefetchRaces(shaders);

    stack->releaseUnusedHandles();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "all passed", g_failures);
    return g_failures ? 1 : 0;
}
