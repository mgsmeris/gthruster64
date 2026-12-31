// Part of moduletest: everything Lua's IMaterial:GetKeyValues() shows of many of the game's materials, written to a file by a run over
// the game's material system and compared with that file by a run over ours: each variable's name, place, type and value, the shader,
// and what the console said while they loaded. And which variable FindVarFast finds with tokens that go from one material to the next.
#pragma once
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "KeyValues.h"
#include "fs/vpk.h"
#include "gmod/imaterialsystem.h"
#include "../render/textures/gmod_interfaces.h"

namespace parity {

class MaterialDump {
public:
    using Record = std::vector<std::string>;          // one line per fact, "name<tab>type and value"
    using Records = std::map<std::string, Record>;    // by material

    // Every material whose file has more to it than keys and values (sections, conditions, proxies, a patch, a fallback, the map's
    // cubemap), up to `perKind` of each kind, `plain` of all others evenly, and some by name, among them one that does not exist.
    static std::vector<std::string> chosen(const std::vector<std::string>& packs, size_t plain, size_t perKind) {
        std::map<std::string, std::string> files;
        for (const std::string& pack : packs) {
            std::string error;
            if (auto archive = g64fs::VpkArchive::mount(pack, error)) collect(*archive, "materials", files);
        }
        constexpr std::string_view kKinds[] = {"include", "?$", "?%", "<dx", ">=dx", "_dx9", "hdr_dx9", "ldr", "gpu<", "gpu>", "srgb", "$fallbackmaterial",
                                               "env_cubemap", "$ignorez", "proxies", "$fogcolor", "$treesway", "eyes", "refract", "worldvertextransition", "black"};
        std::vector<std::string> list = {"g64test/no_such_material", "nature/water_13", "nature/water_canals03", "models/props_c17/furniturefridge001a",
                                         "effects/flashlight001", "sprites/light_glow02_add", "gm_construct/water_13"};
        size_t counts[std::size(kKinds)] = {}, index = 0;
        const size_t step = (std::max<size_t>)(1, plain ? files.size() / plain : files.size() + 1);
        for (const auto& [name, text] : files) {
            bool take = plain && index++ % step == 0;
            for (size_t k = 0; k < std::size(kKinds); ++k)
                if (counts[k] < perKind && text.find(kKinds[k]) != std::string::npos) { ++counts[k]; take = true; }
            if (take && std::find(list.begin(), list.begin() + 7, name) == list.begin() + 7) list.push_back(name);
        }
        return list;
    }

    static Records read(g64ms::IMaterialSystem& system, const std::vector<std::string>& names, const std::function<void()>& pump = [] {}) {
        Records records;
        std::array<unsigned int, kAsked.size()> tokens = {};
        std::vector<g64ms::IMaterial*> materials;
        for (const std::string& name : names) {
            pump();
            // As the client's Material(): it asks for the height, which loads the textures. Every other one as a model's (context 1).
            g64ms::IMaterial* material = system.FindMaterialEx(name.c_str(), "Lua Materials", static_cast<int>(name.size() % 2), true, nullptr);
            const int height = material->GetMappingHeight();
            material->IncrementReferenceCount();
            Record& record = records[name];
            record.push_back(std::string("(name)\t") + material->GetName());
            record.push_back("(size)\t" + std::to_string(material->GetMappingWidth()) + "x" + std::to_string(height) + ", " + std::to_string(material->GetNumAnimationFrames()) + " frames");
            record.push_back(std::string("(error)\t") + (material->IsErrorMaterial() ? "yes" : "no"));
            g64ms::IMaterialVar** vars = material->GetShaderParams();
            const int count = material->ShaderParamCount();
            record.push_back(std::string("(shader)\t") + material->GetShaderName());
            for (int v = 0; v < count; ++v) record.push_back(std::string(vars[v]->GetName()) + "\t" + valueOf(*vars[v]));
            for (size_t asked = 0; asked < kAsked.size(); ++asked) {
                const g64ms::IMaterialVar* found = material->FindVarFast(kAsked[asked], &tokens[asked]);
                record.push_back(std::string("(FindVarFast ") + kAsked[asked] + ")\t" + (found ? "variable " + std::to_string(std::find(vars, vars + count, found) - vars) : "none"));
            }
            materials.push_back(material);
            recompute(*material, record);
            if (name != kKept) replace(*material, record);
        }
        timeFindVarFast(materials);
        return records;
    }

    static bool write(const std::string& path, const Records& records) {
        std::ofstream file(path, std::ios::binary);
        for (const auto& [name, record] : records) {
            file << "=" << name << "\n";
            for (const std::string& line : record) file << line << "\n";
        }
        return static_cast<bool>(file.flush());
    }

    static Records load(const std::string& path) {
        Records records;
        std::ifstream file(path, std::ios::binary);
        Record* record = nullptr;
        for (std::string line; std::getline(file, line);) {
            if (line.starts_with('=')) record = &records[line.substr(1)];
            else if (record) record->push_back(line);
        }
        return records;
    }

    // The materials that differ; prints how often each variable does, with the first examples.
    static size_t compare(const Records& stock, const Records& ours) {
        std::map<std::string, std::vector<std::string>> byVariable;
        size_t differing = 0;
        for (const auto& [name, expected] : stock) {
            const auto found = ours.find(name);
            const Record none;
            const Record& got = found == ours.end() ? none : found->second;
            if (got == expected) continue;
            ++differing;
            const auto facts = [](const Record& record) {
                std::multimap<std::string, std::string> map;
                for (const std::string& line : record) map.emplace(line.substr(0, line.find('\t')), line.substr(line.find('\t') + 1));
                return map;
            };
            const auto a = facts(expected), b = facts(got);
            bool listed = false;
            for (const auto* side : {&a, &b})
                for (const auto& [key, value] : *side) {
                    const auto *other = side == &a ? &b : &a;
                    const auto match = other->find(key);
                    if (match != other->end() && (match->second == value || side == &b)) continue;
                    listed = true;
                    byVariable[key].push_back(name + ": stock " + (side == &a ? value : "nothing") + ", ours " + (side == &b ? value : match == other->end() ? "nothing" : match->second));
                }
            if (!listed) byVariable["(order)"].push_back(name);
        }
        for (const auto& [key, cases] : byVariable) {
            std::printf("    %s differs %zu times\n", key.c_str(), cases.size());
            for (size_t i = 0; i < cases.size() && i < 4; ++i) std::printf("      %s\n", cases[i].c_str());
        }
        return differing;
    }

    static constexpr const char* kKept = "models/props_c17/furniturefridge001a";   // read once more at the end of the run

private:
    // Common variables, one with other letters, one that most shaders have not and one that none has.
    static constexpr std::array<const char*, 7> kAsked = {"$color", "$alpha", "$basetexture", "$BaseTexture", "$detail", "$translucent_material", "$g64test_none"};

    static void timeFindVarFast(const std::vector<g64ms::IMaterial*>& materials) {
        constexpr int kRounds = 200;
        for (const char* name : {"$basetexture", "$g64test_none"}) {
            unsigned int token = 0;
            double least = 1e12;
            for (int round = 0; round < kRounds; ++round) {
                const auto start = std::chrono::steady_clock::now();
                for (g64ms::IMaterial* material : materials) material->FindVarFast(name, &token);
                least = (std::min)(least, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / static_cast<double>(materials.size()));
            }
            std::printf("  FindVarFast %s: %.1f ns\n", name, least);
        }
    }

    // New keys over a material that has a file: a patch file's own changes come on top of them.
    static void replace(g64ms::IMaterial& material, Record& record) {
        if (material.IsErrorMaterial()) return;
        auto* keys = new ::KeyValues("UnlitGeneric");
        keys->SetString("$basetexture", "vgui/white");
        keys->SetString("$envmaptint", "[1 2 3]");
        material.SetShaderAndParams(reinterpret_cast<g64ms::KeyValues*>(keys));
        keys->deleteThis();
        g64ms::IMaterialVar** vars = material.GetShaderParams();
        record.push_back(std::string("(shader, replaced)\t") + material.GetShaderName());
        for (int v = 0; v < material.ShaderParamCount(); ++v) record.push_back(std::string(vars[v]->GetName()) + ", replaced\t" + valueOf(*vars[v]));
    }

    // IMaterial:Recompute() after $flags changed, and with them back.
    static void recompute(g64ms::IMaterial& material, Record& record) {
        constexpr int kTranslucent = 0x200000, kAlphaTest = 0x100, kAdditive = 0x80;
        g64ms::IMaterialVar** vars = material.GetShaderParams();
        if (material.IsErrorMaterial() || !vars || !material.ShaderParamCount()) return;
        const int own = vars[0]->GetIntValueInternal();
        const auto note = [&](const char* when) {
            char text[256];
            std::snprintf(text, sizeof text, "(%s)\ttranslucent %d, alpha tested %d, vertex format %llx, shader %s with %d", when, material.IsTranslucent(), material.IsAlphaTested(),
                          static_cast<unsigned long long>(material.GetVertexFormat()), material.GetShaderName(), material.ShaderParamCount());
            record.push_back(text);
        };
        note("as loaded");
        const std::pair<const char*, int> kTurns[] = {{"translucent", own | kTranslucent}, {"alpha tested", (own & ~kTranslucent) | kAlphaTest}, {"additive", own | kAdditive}, {"opaque", own & ~(kTranslucent | kAlphaTest | kAdditive)}, {"again", own}};
        for (const auto& [name, flags] : kTurns) {
            material.GetShaderParams()[0]->SetIntValue(flags);
            note((std::string(name) + ", set").c_str());
            material.RecomputeStateSnapshots();
            note((std::string(name) + ", recomputed").c_str());
        }
    }

    static void collect(const g64fs::VpkArchive& archive, const std::string& directory, std::map<std::string, std::string>& files) {
        std::vector<std::string> below;
        archive.forEachInDirectory(directory, [&](std::string_view name, bool isDirectory) {
            const std::string path = directory + "/" + std::string(name);
            if (isDirectory) { below.push_back(path); return; }
            if (!path.ends_with(".vmt")) return;
            constexpr size_t kPrefix = sizeof "materials/" - 1;
            const std::string material = path.substr(kPrefix, path.size() - kPrefix - 4);
            if (files.contains(material)) return;
            const g64fs::PackEntryId entry = archive.find(path);
            if (entry == g64fs::kNoPackEntry) return;
            std::string text(static_cast<size_t>(archive.entrySize(entry)), '\0');
            if (!g64fs::readEntry(archive, entry, reinterpret_cast<uint8_t*>(text.data()))) return;
            for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            files.emplace(material, std::move(text));
        });
        for (const std::string& child : below) collect(archive, child, files);
    }

    static std::string valueOf(g64ms::IMaterialVar& var) {
        char text[400] = "";
        const g64ms::MaterialVarType type = var.type();
        const float* n = var.GetVecValueInternal();
        switch (static_cast<int>(type)) {
        case 0: std::snprintf(text, sizeof text, "float %.9g int %d", var.GetFloatValueInternal(), var.GetIntValueInternal()); break;
        case 1: return std::string("string ") + var.GetStringValue() + " float " + std::to_string(var.GetFloatValueInternal()) + " int " + std::to_string(var.GetIntValueInternal());
        case 2: std::snprintf(text, sizeof text, "vector%d %.9g %.9g %.9g %.9g int %d", var.VectorSizeInternal(), n[0], n[1], n[2], n[3], var.GetIntValueInternal()); break;
        case 3: {
            auto* texture = reinterpret_cast<g64tex::gmod::ITexture*>(var.GetTextureValue());
            if (!texture) return "texture none";
            std::snprintf(text, sizeof text, "texture %s %dx%d%s", texture->GetName(), texture->GetActualWidth(), texture->GetActualHeight(), texture->IsError() ? " error" : "");
            break;
        }
        case 4: std::snprintf(text, sizeof text, "int 0x%x", static_cast<unsigned>(var.GetIntValueInternal())); break;
        case 6: return "undefined";
        case 7: return std::string("matrix ") + var.GetStringValue();
        case 8: {
            g64ms::IMaterial* material = var.GetMaterialValue();
            return std::string("material ") + (material ? material->GetName() : "none");
        }
        default: std::snprintf(text, sizeof text, "type %d", static_cast<int>(type));
        }
        for (char& c : text) if (c == '\n' || c == '\r') c = ' ';
        return text;
    }
};

}   // namespace parity
