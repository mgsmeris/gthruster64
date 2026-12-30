// Offline tests for phase P2 of the material system rewrite: names, the .vmt parser and patch expansion,
// MaterialVar, Material and the dictionary. Checks run in one process and print a summary; the exit code is the
// number of failed checks. The corpus part reads the game's VPKs and loose materials (read only).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "diag.h"
#include "material_dict.h"
#include "material_loader.h"
#include "material_var.h"
#include "names.h"
#include "render_state.h"
#include "shader_services.h"
#include "var_block_test.h"
#include "vmt.h"
#include "vpk.h"

using namespace g64ms;

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what, int line) {
    ++g_checks;
    if (ok) return;
    ++g_failed;
    std::printf("FAIL line %d: %s\n", line, what);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

using Clock = std::chrono::steady_clock;
double nanosSince(Clock::time_point start) {
    return std::chrono::duration<double, std::nano>(Clock::now() - start).count();
}

const char* const kGameRoot = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";

// ------------------------------------------------------------------------------------------------ names

NormalizedName norm(std::string_view raw) {
    NormalizedName out;
    if (!NormalizeName(raw, out)) out.length = 0xFFFF;
    return out;
}

void testNames() {
    CHECK(norm("Models\\Props\\Crate.VMT").view() == "models/props/crate");
    CHECK(norm("!MyMat").manual && norm("!MyMat").view() == "mymat");
    CHECK(!norm("plain").manual);
    CHECK(norm("a.b/c").view() == "a.b/c");              // the separator comes before the dot
    CHECK(norm("models/x.y.z").view() == "models/x.y");
    CHECK(norm("noext").view() == "noext");
    CHECK(norm("").view() == "");
    NormalizedName out;
    CHECK(NormalizeName(std::string(0x103, 'a'), out));
    CHECK(!NormalizeName(std::string(0x104, 'a'), out));

    NameTable table;
    CHECK(table.find(norm("x")) == NameTable::kNotFound);
    CHECK(table.insert(norm("x"), 7));
    CHECK(!table.insert(norm("x"), 8));
    CHECK(table.find(norm("x")) == 7);
    CHECK(table.insert(norm("!x"), 9));                 // the manual flag is part of the key
    CHECK(table.find(norm("!x")) == 9 && table.find(norm("x")) == 7);
    CHECK(table.assign(norm("x"), 11) && table.find(norm("x")) == 11);
    CHECK(table.erase(norm("x")) && table.find(norm("x")) == NameTable::kNotFound);
    CHECK(!table.erase(norm("x")));
    CHECK(table.find(norm("!x")) == 9);

    NameTable big;
    constexpr int count = 50000;
    for (int i = 0; i < count; ++i) big.insert(norm("materials/some/dir/name" + std::to_string(i)), static_cast<uint32_t>(i));
    bool allFound = true;
    for (int i = 0; i < count; ++i)
        allFound &= big.find(norm("materials/some/dir/name" + std::to_string(i))) == static_cast<uint32_t>(i);
    CHECK(allFound && big.size() == count);
    for (int i = 0; i < count; i += 2) big.erase(norm("materials/some/dir/name" + std::to_string(i)));
    bool halves = true;
    for (int i = 0; i < count; ++i) {
        const uint32_t v = big.find(norm("materials/some/dir/name" + std::to_string(i)));
        halves &= (i % 2 == 0) ? v == NameTable::kNotFound : v == static_cast<uint32_t>(i);
    }
    CHECK(halves);
    size_t visited = 0;
    big.forEach([&](std::string_view, bool, uint32_t) { ++visited; });
    CHECK(visited == big.size());

    // Lookup benchmark: normalised names, 50% of the table, hits only.
    std::vector<NormalizedName> keys;
    for (int i = 1; i < count; i += 2) keys.push_back(norm("materials/some/dir/name" + std::to_string(i)));
    uint64_t sum = 0;
    const int rounds = 200;
    const auto start = Clock::now();
    for (int r = 0; r < rounds; ++r)
        for (const NormalizedName& key : keys) sum += big.find(key);
    const double ns = nanosSince(start) / (static_cast<double>(rounds) * keys.size());
    std::printf("names: table lookup %.1f ns (checksum %llu)\n", ns, static_cast<unsigned long long>(sum));
    CHECK(ns < 100.0);

    // The whole path a caller pays: raw name -> normalise -> lookup.
    std::vector<std::string> raws;
    for (int i = 1; i < 2000; i += 2) raws.push_back("Materials\\Some\\Dir\\Name" + std::to_string(i) + ".vmt");
    const auto start2 = Clock::now();
    for (int r = 0; r < 500; ++r)
        for (const std::string& raw : raws) {
            NormalizedName key;
            NormalizeName(raw, key);
            sum += big.find(key);
        }
    std::printf("names: normalise + lookup %.1f ns\n", nanosSince(start2) / (500.0 * raws.size()));
}

// ------------------------------------------------------------------------------------------------ parser

struct MemSource final : VmtFileSource {
    std::map<std::string, std::string> files;
    std::atomic<int> reads{0};   // a test reads from two threads
    bool read(std::string_view path, std::vector<char>& bytes) override {
        ++reads;
        const auto it = files.find(std::string(path));
        if (it == files.end()) return false;
        bytes.assign(it->second.begin(), it->second.end());
        return true;
    }
};

std::string text(const VmtDoc& doc, uint32_t parent, std::string_view key) {
    const uint32_t n = doc.find(parent, key);
    return n == VmtDoc::kNone ? std::string("<none>") : std::string(doc.node(n).text);
}

void testParser() {
    {
        VmtDoc doc;
        doc.parse("// comment\n\"LightmappedGeneric\"\n{\n\"$basetexture\" \"foo/bar\"\n$alpha 0.5\n\"$n\" 3\n"
                  "\"$big\" \"0x1122334455667788\"\n\"$bad\" \"1.5abc\"\n\"$e\" \"\"\n\"$neg\" -3\n\"$exp\" 1e3\n}\n");
        const uint32_t root = doc.root();
        CHECK(root != VmtDoc::kNone && doc.node(root).key == "LightmappedGeneric");
        CHECK(text(doc, root, "$BASETEXTURE") == "foo/bar");
        CHECK(doc.node(doc.find(root, "$alpha")).type == VmtType::Float);
        CHECK(doc.node(doc.find(root, "$n")).type == VmtType::Int && doc.node(doc.find(root, "$n")).intValue == 3);
        CHECK(doc.node(doc.find(root, "$big")).type == VmtType::UInt64);
        CHECK(doc.node(doc.find(root, "$bad")).type == VmtType::String);
        CHECK(doc.node(doc.find(root, "$e")).type == VmtType::String);
        CHECK(doc.node(doc.find(root, "$neg")).type == VmtType::Int && doc.node(doc.find(root, "$neg")).intValue == -3);
        CHECK(doc.node(doc.find(root, "$exp")).type == VmtType::Float);
        CHECK(doc.errorCount() == 0);
    }
    {
        VmtDoc doc;
        doc.parse("\"s\" { \"$a\" \"1\" [$X360]\n \"$b\" \"2\" [$WIN32]\n \"$c\" \"3\" [!$WIN32]\n \"$d\" \"4\" [$BOGUS] }");
        const uint32_t root = doc.root();
        CHECK(doc.find(root, "$a") == VmtDoc::kNone);
        CHECK(text(doc, root, "$b") == "2");
        CHECK(doc.find(root, "$c") == VmtDoc::kNone);
        CHECK(doc.find(root, "$d") == VmtDoc::kNone);
    }
    {
        VmtDoc doc;
        doc.parse("\"s\" { \"$a\" 1 \"$a\" 2 Proxies { Sine { resultVar \"$x\" } } }");
        const uint32_t root = doc.root();
        CHECK(text(doc, root, "$a") == "1");
        size_t keys = 0;
        for (uint32_t c = doc.firstChild(root); c != VmtDoc::kNone; c = doc.next(c)) ++keys;
        CHECK(keys == 3);                                   // duplicates are kept
        const uint32_t proxies = doc.find(root, "proxies");
        CHECK(proxies != VmtDoc::kNone && doc.node(proxies).type == VmtType::Section);
        CHECK(text(doc, doc.find(proxies, "sine"), "resultvar") == "$x");
    }
    {
        VmtDoc doc;                                         // truncated file: what was read stays, no crash
        doc.parse("\"s\" { \"$a\" 1 \"$b\" ");
        CHECK(doc.root() != VmtDoc::kNone && text(doc, doc.root(), "$a") == "1");
        VmtDoc empty;
        empty.parse("   \n // nothing\n");
        CHECK(empty.empty());
    }
    {
        MemSource files;
        files.files["materials/base.vmt"] = "\"LightmappedGeneric\" { \"$basetexture\" \"x\" \"$alpha\" 1 \"nested\" { \"$k\" 1 } }";
        files.files["materials/p.vmt"] =
            "\"patch\" { \"include\" \"materials/base.vmt\" \"insert\" { \"$color\" \"[1 0 0]\" \"nested\" { \"$j\" 2 } }"
            " \"replace\" { \"$alpha\" 0.25 \"$absent\" 1 } }";
        files.files["materials/pp.vmt"] =
            "\"patch\" { \"include\" \"materials/p.vmt\" \"replace\" { \"$alpha\" 0.5 } }";
        files.files["materials/loop.vmt"] = "\"patch\" { \"include\" \"materials/loop.vmt\" }";
        files.files["materials/bad.vmt"] = "\"patch\" { \"include\" \"../etc/passwd\" }";
        files.files["materials/broken.vmt"] = "\"patch\" { \"include\" \"materials/nothere.vmt\" \"insert\" { \"$a\" 1 } }";

        VmtLoadResult r;
        LoadVmt(files, "p", false, {}, r);
        CHECK(r.status == VmtLoadStatus::Ok && r.patchLevels == 1 && r.includes.size() == 1);
        const uint32_t root = r.vmt.root();
        CHECK(r.vmt.node(root).key == "LightmappedGeneric");
        CHECK(text(r.vmt, root, "$color") == "[1 0 0]");
        CHECK(r.vmt.node(r.vmt.find(root, "$alpha")).type == VmtType::Float);
        CHECK(std::fabs(r.vmt.node(r.vmt.find(root, "$alpha")).floatValue - 0.25f) < 1e-6f);
        CHECK(r.vmt.find(root, "$absent") == VmtDoc::kNone);       // replace never adds
        const uint32_t nested = r.vmt.find(root, "nested");
        CHECK(r.vmt.node(r.vmt.find(nested, "$k")).intValue == 1 && r.vmt.node(r.vmt.find(nested, "$j")).intValue == 2);

        VmtLoadResult two;                                         // inner levels override outer ones
        LoadVmt(files, "pp", false, {}, two);
        CHECK(two.patchLevels == 2 && std::fabs(two.vmt.node(two.vmt.find(two.vmt.root(), "$alpha")).floatValue - 0.25f) < 1e-6f);

        VmtLoadResult none;
        LoadVmt(files, "missing", false, {}, none);
        CHECK(none.status == VmtLoadStatus::FileNotFound);
        VmtLoadResult infinite;
        LoadVmt(files, "loop", false, {}, infinite);
        CHECK(infinite.hitPatchLimit && infinite.includes.size() == 10);
        VmtLoadResult invalid;
        LoadVmt(files, "bad", false, {}, invalid);
        CHECK(invalid.vmt.node(invalid.vmt.root()).key == "patch");
        VmtLoadResult failing;
        LoadVmt(files, "broken", false, {}, failing);
        CHECK(failing.status == VmtLoadStatus::IncludeFailed && failing.vmt.node(failing.vmt.root()).key == "patch");
    }
    CHECK(IsValidIncludePath("materials/a.vmt"));
    CHECK(!IsValidIncludePath("") && !IsValidIncludePath("/abs") && !IsValidIncludePath("a/../b") &&
          !IsValidIncludePath("c:x") && !IsValidIncludePath("a\\\\b") && !IsValidIncludePath("a|b") &&
          !IsValidIncludePath("a\"b") && !IsValidIncludePath("a<b") && !IsValidIncludePath("a?b"));
}

// ------------------------------------------------------------------------------------------------ vars

template <class Fn>
Fn slot(void* object, int index) { return reinterpret_cast<Fn>((*reinterpret_cast<void***>(object))[index]); }

void testVars() {
    MaterialVar var("$test", 5, nullptr);
    IMaterialVar* v = &var;
    CHECK(std::strcmp(slot<const char* (*)(void*)>(v, 1)(v), "$test") == 0);
    CHECK(slot<uint16_t (*)(void*)>(v, 2)(v) == 5);
    CHECK(!slot<bool (*)(void*)>(v, 17)(v));                                   // IsDefined: starts undefined
    slot<void (*)(void*, float)>(v, 3)(v, 2.75f);
    CHECK(v->type() == MATERIAL_VAR_TYPE_FLOAT && v->m_intVal == 2 && v->m_VecVal[3] == 2.75f);
    slot<void (*)(void*, int)>(v, 4)(v, 9);
    CHECK(v->type() == MATERIAL_VAR_TYPE_INT && v->m_intVal == 9 && v->m_VecVal[0] == 9.0f && v->m_VecVal[2] == 9.0f);
    slot<void (*)(void*, const char*)>(v, 5)(v, "12.5abc");
    CHECK(v->type() == MATERIAL_VAR_TYPE_STRING && v->m_intVal == 12 && v->m_VecVal[1] == 12.5f);
    CHECK(std::strcmp(slot<const char* (*)(void*)>(v, 6)(v), "12.5abc") == 0);
    slot<void (*)(void*, float, float, float, float)>(v, 9)(v, 1, 2, 3, 4);
    CHECK(v->type() == MATERIAL_VAR_TYPE_VECTOR && v->vectorComponents() == 4 && v->m_VecVal[3] == 4.0f);
    slot<void (*)(void*, float, float, float)>(v, 10)(v, 5, 6, 7);
    CHECK(v->vectorComponents() == 3 && v->m_VecVal[2] == 7.0f && v->m_VecVal[3] == 0.0f);
    slot<void (*)(void*, float, float)>(v, 11)(v, 8, 9);
    CHECK(v->vectorComponents() == 2 && v->m_VecVal[1] == 9.0f && v->m_VecVal[2] == 0.0f);
    const float three[3] = {1, 2, 3};
    slot<void (*)(void*, const float*, int)>(v, 12)(v, three, 3);
    CHECK(v->vectorComponents() == 3 && v->m_intVal == 1);
    CHECK(slot<int (*)(void*)>(v, 30)(v) == 3);
    CHECK(slot<const float* (*)(void*)>(v, 29)(v) == v->m_VecVal);
    CHECK(slot<float (*)(void*)>(v, 27)(v) == 1.0f && slot<int (*)(void*)>(v, 26)(v) == 1);
    float copy[4];
    slot<void (*)(void*, float*, int)>(v, 28)(v, copy, 3);
    CHECK(copy[2] == 3.0f);
    const float tint[3] = {0.5f, 0.0f, 0.96f};
    slot<void (*)(void*, const float*, int)>(v, 12)(v, tint, 3);
    slot<void (*)(void*, float*, int)>(v, 13)(v, copy, 3);
    CHECK(std::fabs(copy[0] - 0.21952f) < 1e-5f && copy[1] == 0.0f && copy[2] == 1.0f);   // from gamma to linear
    slot<void (*)(void*, const float*, int)>(v, 12)(v, three, 3);
    CHECK(std::strcmp(v->GetStringValue(), "[ 1.000000 2.000000 3.000000 ]") == 0);
    slot<void (*)(void*, float, int)>(v, 25)(v, 9.0f, 3);
    CHECK(v->vectorComponents() == 3 && v->m_VecVal[3] == 9.0f);   // the count stays (stock 0x281B0)
    slot<void (*)(void*)>(v, 18)(v);
    CHECK(!v->IsDefined() && std::strcmp(v->GetStringValue(), "<UNDEFINED>") == 0);

    v->SetFloatValue(1.5f);
    CHECK(std::strcmp(v->GetStringValue(), "1.500000") == 0);
    v->SetIntValue(-4);
    CHECK(std::strcmp(v->GetStringValue(), "-4") == 0);

    const auto autodetect = [&](const char* value) {
        slot<void (*)(void*, const char*)>(v, 23)(v, value);
        return v->type();
    };
    CHECK(autodetect("7") == MATERIAL_VAR_TYPE_INT && v->m_intVal == 7);
    CHECK(autodetect("1.5") == MATERIAL_VAR_TYPE_FLOAT && v->m_VecVal[0] == 1.5f);
    CHECK(autodetect("0x10") == MATERIAL_VAR_TYPE_INT && v->m_intVal == 16);
    CHECK(autodetect("") == MATERIAL_VAR_TYPE_INT && v->m_intVal == 0);
    CHECK(autodetect("hello") == MATERIAL_VAR_TYPE_STRING);
    CHECK(autodetect("[ 0.5 1 2 ]") == MATERIAL_VAR_TYPE_VECTOR && v->vectorComponents() == 3 && v->m_VecVal[0] == 0.5f);
    CHECK(autodetect("{ 255 0 51 }") == MATERIAL_VAR_TYPE_VECTOR && std::fabs(v->m_VecVal[0] - 1.0f) < 1e-5f &&
          std::fabs(v->m_VecVal[2] - 0.2f) < 1e-5f);
    CHECK(autodetect("[ 1 0 0 0  0 1 0 0  0 0 1 0  0 0 0 1 ]") == MATERIAL_VAR_TYPE_MATRIX && v->MatrixIsIdentity());
    CHECK(autodetect("center .5 .5 scale 2 2 rotate 0 translate 0 0") == MATERIAL_VAR_TYPE_MATRIX);
    const VMatrix& m = v->GetMatrixValue();
    CHECK(std::fabs(m.m[0][0] - 2.0f) < 1e-5f && std::fabs(m.m[0][3] + 0.5f) < 1e-5f && !v->MatrixIsIdentity());
    CHECK(autodetect("[ abc ]") == MATERIAL_VAR_TYPE_STRING);

    MaterialVar other("$o", 6, nullptr);
    v->SetFloatValue(3.0f);
    other.CopyFrom(v);
    CHECK(other.type() == MATERIAL_VAR_TYPE_FLOAT && other.m_VecVal[0] == 3.0f);
    v->SetStringValue("abc");
    other.CopyFrom(v);
    CHECK(other.type() == MATERIAL_VAR_TYPE_STRING && std::strcmp(other.m_pStringVal, "abc") == 0);

    VmtDoc doc;
    doc.parse("\"s\" { \"$i\" 4 \"$f\" 2.5 \"$s\" \"[ 1 2 ]\" \"$t\" \"foo/bar\" \"$m\" \"[ 1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1 ]\" "
              "\"$z\" \"\" \"$sec\" { \"a\" 1 } \"c?$q\" 6 }");
    const uint32_t root = doc.root();
    const auto make = [&](const char* key) { return MaterialVar::FromVmtNode(doc, doc.find(root, key), nullptr); };
    CHECK(make("$i")->type() == MATERIAL_VAR_TYPE_INT && make("$i")->m_intVal == 4);
    CHECK(make("$f")->type() == MATERIAL_VAR_TYPE_FLOAT);
    CHECK(make("$s")->type() == MATERIAL_VAR_TYPE_VECTOR && make("$s")->vectorComponents() == 2);
    CHECK(make("$t")->type() == MATERIAL_VAR_TYPE_STRING);
    CHECK(make("$m")->type() == MATERIAL_VAR_TYPE_MATRIX);
    CHECK(make("$z") == nullptr && make("$sec") == nullptr);
    CHECK(std::strcmp(make("c?$q")->GetName(), "$q") == 0);
}

// ------------------------------------------------------------------------------------------------ materials

MapShaderCatalog makeCatalog() {
    MapShaderCatalog catalog;
    for (const char* name : {"LightmappedGeneric", "UnlitGeneric", "VertexLitGeneric", "Wireframe"}) {
        ShaderDef def;
        def.name = name;
        constexpr ShaderParamType kInteger = ShaderParamType::Integer;
        def.params = {{"$flags", kInteger}, {"$flags_defined", kInteger}, {"$flags2", kInteger}, {"$flags_defined2", kInteger},
                      {"$color", ShaderParamType::Color}, {"$alpha", ShaderParamType::Float}, {"$basetexture"}, {"$detail"}};
        catalog.add(std::move(def));
    }
    return catalog;
}

void testMaterials() {
    MemSource files;
    files.files["materials/brick/wall.vmt"] =
        "\"LightmappedGeneric\" { \"$basetexture\" \"brick/wall\" \"$alpha\" 0.5 \"$ignorez\" 1 \"$nocull\" 0 "
        "\"gpu>=9?$detail\" \"d\" \"gpu>=1?$basetexture2\" \"b2\" \"$extra\" 4 }";
    files.files["materials/dup.vmt"] = "\"UnlitGeneric\" { \"$alpha\" 1 \"$alpha\" 2 \"$ignorez\" 1 \"$ignorez\" 0 }";
    files.files["materials/oddshader.vmt"] = "\"nosuchshader\" { \"$alpha\" 1 }";
    files.files["materials/aliased.vmt"] = "\"sdk_unlitgeneric\" { \"$alpha\" 1 }";
    files.files["materials/water.vmt"] = "\"UnlitGeneric\" { \"$alpha\" 1 \"srgb?$alpha\" 2 \"$detail\" \"d\" \"!srgb?$detail\" \"e\" \"hdr?$basetexture\" \"h\" \"$own\" 1 \"srgb?$own\" 2 \"%compilewater\" 1 }";
    MapShaderCatalog catalog = makeCatalog();
    MaterialConditions conditions;
    conditions.srgb = [] { return true; };
    MaterialDict dict(files, catalog, conditions);

    CHECK(dict.errorMaterial() && dict.errorMaterial()->IsErrorMaterial() && dict.count() == 1);
    Material* wall = dict.find("Brick\\Wall.VMT", "World textures", true);
    CHECK(wall && !wall->IsErrorMaterial() && std::strcmp(wall->GetName(), "brick/wall") == 0);
    CHECK(wall && std::strcmp(wall->GetTextureGroupName(), "World textures") == 0);
    CHECK(wall && std::strcmp(wall->GetShaderName(), "LightmappedGeneric") == 0);
    CHECK(dict.find("brick/wall", "x", true) == wall && dict.stats().loads == 1 && files.reads == 1);

    bool found = false;
    IMaterialVar* alpha = wall->FindVar("$ALPHA", &found);
    CHECK(found && alpha->type() == MATERIAL_VAR_TYPE_FLOAT && alpha->m_VecVal[0] == 0.5f);
    CHECK(wall->FindVar("$basetexture", &found)->type() == MATERIAL_VAR_TYPE_STRING && found);
    CHECK(!wall->FindVar("$color", &found)->IsDefined() && found);           // not in the file: undefined until the shader initialises
    CHECK(!wall->FindVar("$detail", &found)->IsDefined() && found);          // rejected by gpu>=9, so undefined
    CHECK(wall->FindVar("$basetexture2", &found)->IsDefined() && found);     // accepted by gpu>=1, a var of its own
    CHECK(wall->FindVar("$extra", &found)->m_intVal == 4 && found);
    Material* water = dict.find("water", "x", true);
    CHECK(water->FindVar("$alpha", &found)->m_intVal == 2);                  // a conditional key replaces a shader parameter's plain one
    CHECK(std::strcmp(water->FindVar("$detail", &found)->GetStringValue(), "d") == 0);
    CHECK(!water->FindVar("$basetexture", &found)->IsDefined());             // no HDR
    CHECK(water->FindVar("$own", &found)->m_intVal == 2);                    // the file's own is a second var, and the last is found (stock 0xE440)
    water->FindVar("%compilewater", &found, false);
    CHECK(!found);                                                           // the map compiler's key is no variable
    wall->FindVar("$nonexistent", &found, false);
    CHECK(!found);
    CHECK(wall->GetMaterialVarFlag(1u << 15) && !wall->GetMaterialVarFlag(1u << 13));
    const uint32_t before = wall->GetChangeID();
    wall->SetMaterialVarFlag(1u << 13, true);
    CHECK(wall->GetMaterialVarFlag(1u << 13) && wall->GetChangeID() != before);
    CHECK(wall->ShaderParamCount() == static_cast<int>(wall->varCount()) && wall->GetShaderParams()[0] != nullptr);

    const uint32_t warnsBefore = WarnCount();
    Material* dup = dict.find("dup", "x", true);
    CHECK(dup && WarnCount() >= warnsBefore + 2);                            // two multiply-defined warnings
    CHECK(dup && dup->FindVar("$alpha", &found)->m_intVal == 1);
    CHECK(std::strcmp(dict.find("oddshader", "x", true)->GetShaderName(), "Wireframe") == 0);   // unknown shader: wireframe
    CHECK(dict.find("aliased", "x", true)->GetShaderName() == std::string("UnlitGeneric"));

    const size_t missingBefore = dict.missingNames().size();
    CHECK(dict.find("no/such/thing", "x", true) == dict.errorMaterial());
    CHECK(dict.find("NO\\such/thing.vmt", "x", true) == dict.errorMaterial());
    CHECK(dict.missingNames().size() == missingBefore + 1);                  // listed once
    CHECK(dict.find("quiet/missing", "x", false) == dict.errorMaterial() && dict.missingNames().size() == missingBefore + 1);
    CHECK(dict.find(std::string(0x200, 'a'), "x", true) == nullptr);

    auto doc = std::make_unique<VmtDoc>();
    doc->parseOwned(std::vector<char>{'"', 'U', 'n', 'l', 'i', 't', 'G', 'e', 'n', 'e', 'r', 'i', 'c', '"', '{', '}'});
    Material* manual = dict.create("MyMaterial", std::move(doc));
    CHECK(manual && manual->IsManuallyCreated() && dict.find("!mymaterial", "x", true) == manual);
    CHECK(dict.find("mymaterial", "x", false) == dict.errorMaterial());      // the manual flag is part of the key
    auto docAgain = std::make_unique<VmtDoc>();
    docAgain->parseOwned(std::vector<char>{'"', 'U', 'n', 'l', 'i', 't', 'G', 'e', 'n', 'e', 'r', 'i', 'c', '"', '{', '}'});
    Material* again = dict.create("MyMaterial", std::move(docAgain));       // stock makes a second material of the name
    CHECK(again && again != manual && dict.find("!mymaterial", "x", true) == manual);
    manual->DeleteIfUnreferenced();
    CHECK(dict.find("!mymaterial", "x", true) == again);                     // the name passes to the one left

    size_t walked = 0;
    for (MaterialHandle h = dict.first(); h != kInvalidMaterial; h = dict.next(h)) ++walked;
    CHECK(walked == dict.count());

    wall->IncrementReferenceCount();
    wall->DeleteIfUnreferenced();
    CHECK(dict.find("brick/wall", "x", true) == wall);
    wall->DecrementReferenceCount();
    const size_t countBefore = dict.count();
    wall->DeleteIfUnreferenced();
    CHECK(dict.count() == countBefore - 1);
    Material* reloaded = dict.find("brick/wall", "x", true);
    CHECK(reloaded && !reloaded->IsErrorMaterial() && files.reads >= 3);

    // findReferenced takes the reference inside the lookup, and destroy checks the count again under the same lock: a material a
    // load job referenced is never freed under it. One thread references and lets go, the other deletes unreferenced materials;
    // every reference handed out must be to a live material of the name asked for.
    {
        CHECK(dict.findReferenced("brick/wall", "x", true) == reloaded && reloaded->GetReferenceCount() == 1);
        reloaded->DeleteIfUnreferenced();
        CHECK(dict.find("brick/wall", "x", true) == reloaded);
        reloaded->DecrementReferenceCount();
        CHECK(dict.findReferenced("no/such/thing", "x", false) == dict.errorMaterial());
        dict.errorMaterial()->DecrementReferenceCount();

        files.files["materials/race/page.vmt"] = "\"UnlitGeneric\" { \"$alpha\" 1 }";
        std::atomic<bool> stop{false};
        std::atomic<int> wrong{0};
        std::thread deleter([&] {
            while (!stop.load(std::memory_order_relaxed))
                if (Material* page = dict.find("race/page", "x", false); page != dict.errorMaterial()) page->DeleteIfUnreferenced();
        });
        for (int i = 0; i < 20000; ++i) {
            Material* page = dict.findReferenced("race/page", "x", false);
            if (!page || std::strcmp(page->GetName(), "race/page") != 0 || page->GetReferenceCount() < 1) wrong.fetch_add(1);
            if (page) page->DecrementReferenceCount();
        }
        stop = true;
        deleter.join();
        CHECK(wrong.load() == 0);
    }

    reloaded->Uncache(false);
    CHECK(!reloaded->IsPrecached() && reloaded->varCount() == 0);
    reloaded->Precache();
    CHECK(reloaded->IsPrecached() && reloaded->varCount() > 0);

    // The vtable: slot numbers are GMod's.
    void* m = static_cast<IMaterialInternal*>(reloaded);
    CHECK(std::strcmp(slot<const char* (*)(void*)>(m, 0)(m), "brick/wall") == 0);
    CHECK(std::strcmp(slot<const char* (*)(void*)>(m, 49)(m), "LightmappedGeneric") == 0);
    CHECK(slot<const char* (*)(void*)>(m, 1)(m) != nullptr);
    CHECK(slot<bool (*)(void*)>(m, 42)(m) == false);
    const int refs = slot<int (*)(void*)>(m, 58)(m);
    slot<void (*)(void*)>(m, 12)(m);
    slot<void (*)(void*)>(m, 12)(m);
    slot<void (*)(void*)>(m, 13)(m);
    CHECK(slot<int (*)(void*)>(m, 58)(m) == refs + 1);
    slot<void (*)(void*, int)>(m, 59)(m, 77);
    CHECK(slot<int (*)(void*)>(m, 14)(m) == 77);
    slot<void (*)(void*, bool)>(m, 60)(m, true);
    CHECK(slot<bool (*)(void*)>(m, 61)(m));
    slot<void (*)(void*, int)>(m, 66)(m, 3);
    slot<void (*)(void*, int)>(m, 67)(m, 5);
    CHECK(slot<int (*)(void*)>(m, 68)(m) == 3 && slot<int (*)(void*)>(m, 69)(m) == 5);
    CHECK(slot<bool (*)(void*)>(m, 82)(m) == false && slot<bool (*)(void*)>(m, 92)(m));
    slot<void (*)(void*, bool)>(m, 85)(m, true);
    CHECK(slot<bool (*)(void*)>(m, 86)(m));
    const uint32_t change = slot<uint32_t (*)(void*)>(m, 90)(m);
    slot<void (*)(void*, void*)>(m, 89)(m, nullptr);
    CHECK(slot<uint32_t (*)(void*)>(m, 90)(m) == change + 1);
    CHECK(slot<void* (*)(void*)>(m, 94)(m) == m && slot<void* (*)(void*)>(m, 95)(m) == m);
    CHECK(slot<bool (*)(void*)>(m, 71)(m));
    slot<void (*)(void*)>(m, 76)(m);
    CHECK(slot<bool (*)(void*)>(m, 77)(m));
    CHECK(slot<bool (*)(void*)>(m, 56)(m));
    CHECK(std::strcmp(static_cast<IMaterial*>(reloaded)->GetName(), reloaded->GetName()) == 0);

    // Lookup benchmark: a cached material found by a caller's raw name.
    const auto start = Clock::now();
    const int rounds = 2000000;
    uintptr_t sum = 0;
    for (int i = 0; i < rounds; ++i) sum += reinterpret_cast<uintptr_t>(dict.find("Brick\\Wall.vmt", "x", true));
    std::printf("materials: FindMaterial (cached, raw name) %.1f ns (%llu)\n", nanosSince(start) / rounds,
                static_cast<unsigned long long>(sum & 1));
}

// ------------------------------------------------------------------------------------------------ modulation

struct FakeShader final : IShader {
    const char* GetName() const override { return "UnlitGeneric"; }
    const char* GetFallbackShader(IMaterialVar**) const override { return nullptr; }
    int GetNumParams() const override { return 0; }
    void InitShaderParams(IMaterialVar**, const char*) override {}
    void InitShaderInstance(IMaterialVar**, IShaderInit*, const char*, const char*) override {}
    void DrawElements(IMaterialVar**, int, IShaderShadow*, IShaderDynamicAPI*, int, CBasePerMaterialContextData**) override {}
    const char* GetParamName(int) const override { return ""; }
    const char* GetParamHelp(int) const override { return ""; }
    int GetParamType(int) const override { return 0; }
    const char* GetParamDefault(int) const override { return ""; }
    int ComputeModulationFlags(IMaterialVar**, IShaderDynamicAPI*) override { return 0; }
    bool NeedsPowerOfTwoFrameBufferTexture(IMaterialVar**, bool) const override { return false; }
    bool NeedsFullFrameBufferTexture(IMaterialVar**, bool) const override { return false; }
    bool IsTranslucent(IMaterialVar** params) const override { return (params[0]->GetIntValueInternal() & MATERIAL_VAR_TRANSLUCENT) != 0; }
    int GetParamFlags(int) const override { return 0; }
    int GetFlags() const override { return 0; }
};

// Initialises a material as ShaderSystem does for a shader that falls back to another: the vars are laid out a second time.
struct FallbackRuntime final : MaterialShaderRuntime {
    float drawnAlpha = -1.0f, drawnRed = -1.0f;
    void initialiseMaterial(Material& material) override {
        if (material.shaderName() == "VertexLitGeneric") material.useFallbackShader("UnlitGeneric");
        IMaterialVar** params = material.GetShaderParams();
        if (!params[4]->IsDefined()) params[4]->SetVecValue3(1.0f, 1.0f, 1.0f);
        if (!params[5]->IsDefined()) params[5]->SetFloatValue(1.0f);
        auto state = std::make_unique<ShaderRenderState>();
        state->groups[0].passCount = 1;     // a material without passes is never translucent
        material.setRenderState(std::move(state));
    }
    void drawMesh(Material& material, int) override {
        drawnAlpha = material.GetShaderParams()[5]->GetFloatValueInternal();
        material.GetShaderParams()[4]->GetVecValueInternalCopy(&drawnRed, 1);
    }
};

// A fade set before the material was ever drawn, or after its vars were dropped, shows in the first draw.
void testFirstFade() {
    MemSource files;
    files.files["materials/plain.vmt"] = "\"UnlitGeneric\" { }";
    files.files["materials/fallback.vmt"] = "\"VertexLitGeneric\" { }";
    files.files["materials/glass.vmt"] = "\"UnlitGeneric\" { \"$translucent\" 1 }";
    FakeShader shader;
    MapShaderCatalog catalog;
    for (const char* name : {"UnlitGeneric", "VertexLitGeneric", "Wireframe"}) {
        ShaderDef def = *makeCatalog().find(name);
        def.shader = &shader;
        catalog.add(std::move(def));
    }
    FallbackRuntime runtime;
    MaterialDict dict(files, catalog);
    dict.setShaderRuntime(&runtime);

    for (const char* name : {"plain", "fallback"}) {
        Material* material = dict.find(name, "x", true);
        for (const bool dropped : {false, true}) {
            if (dropped) material->Uncache(false);
            material->ColorModulate(0.25f, 1.0f, 1.0f);
            material->AlphaModulate(0.5f);
            CHECK(material->GetAlphaModulation() == 0.5f && material->IsTranslucent());
            material->DrawMesh(static_cast<VertexCompressionType_t>(0));
            CHECK(runtime.drawnAlpha == 0.5f && runtime.drawnRed == 0.25f);
            material->ColorModulate(1.0f, 1.0f, 1.0f);
            material->AlphaModulate(1.0f);
            CHECK(!material->IsTranslucent());
        }
        material->AlphaModulate(0.5f);
        material->Uncache(false);
        CHECK(material->GetAlphaModulation() == 1.0f);   // the fade went with the vars
    }
    CHECK(dict.find("glass", "x", true)->IsTranslucent());
    std::printf("first fade: checked\n");
}

// ------------------------------------------------------------------------------------------------ corpus

struct VpkSource final : VmtFileSource {
    std::vector<std::shared_ptr<g64fs::VpkArchive>> archives;
    std::map<std::string, std::string> loose;      // lower path -> file on disk
    bool read(std::string_view path, std::vector<char>& bytes) override {
        std::string lower(path);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const auto it = loose.find(lower);
        if (it != loose.end()) return readLoose(it->second, bytes);
        for (const auto& archive : archives)
            if (const g64fs::PackEntryId entry = archive->find(lower); entry != g64fs::kNoPackEntry) return readEntry(*archive, entry, bytes);
        return false;
    }
    static bool readLoose(const std::string& file, std::vector<char>& bytes) {
        FILE* f = std::fopen(file.c_str(), "rb");
        if (!f) return false;
        std::fseek(f, 0, SEEK_END);
        bytes.resize(static_cast<size_t>(std::ftell(f)));
        std::fseek(f, 0, SEEK_SET);
        const size_t got = std::fread(bytes.data(), 1, bytes.size(), f);
        std::fclose(f);
        return got == bytes.size();
    }
    static bool readEntry(const g64fs::Pack& archive, g64fs::PackEntryId entry, std::vector<char>& bytes) {
        bytes.resize(static_cast<size_t>(archive.entrySize(entry)));
        return g64fs::readEntry(archive, entry, reinterpret_cast<uint8_t*>(bytes.data()));
    }
};

void collectVmts(const g64fs::VpkArchive& archive, const std::string& directory, std::vector<std::string>& out) {
    archive.forEachInDirectory(directory, [&](std::string_view leaf, bool isDirectory) {
        const std::string path = directory.empty() ? std::string(leaf) : directory + "/" + std::string(leaf);
        if (isDirectory) collectVmts(archive, path, out);
        else if (path.size() > 4 && path.compare(path.size() - 4, 4, ".vmt") == 0) out.push_back(path);
    });
}

// Any shader name works: the corpus run is about the files, not about a particular shader's parameters.
struct AnyShaderCatalog final : ShaderCatalog {
    mutable std::map<std::string, ShaderDef> made;
    const ShaderDef* find(std::string_view name) const override {
        std::string key(name);
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        auto it = made.find(key);
        if (it == made.end()) {
            ShaderDef def;
            def.name = std::string(name);
            constexpr ShaderParamType kInteger = ShaderParamType::Integer;
            def.params = {{"$flags", kInteger}, {"$flags_defined", kInteger}, {"$flags2", kInteger}, {"$flags_defined2", kInteger}, {"$basetexture"}};
            it = made.emplace(key, std::move(def)).first;
        }
        return &it->second;
    }
};

// False when the game's files were not found: nothing was compared.
bool testCorpus() {
    VpkSource source;
    std::vector<std::pair<std::shared_ptr<g64fs::VpkArchive>, std::vector<std::string>>> sets;
    const std::string root = kGameRoot;
    const char* packs[] = {"garrysmod\\garrysmod_dir.vpk", "garrysmod\\fallbacks_dir.vpk", "sourceengine\\hl2_misc_dir.vpk",
                           "sourceengine\\hl2_textures_dir.vpk", "sourceengine\\hl2_pak_dir.vpk",
                           "sourceengine\\hl2_sound_misc_dir.vpk", "platform\\platform_misc_dir.vpk",
                           "hl2\\hl2_misc_dir.vpk", "hl2\\hl2_textures_dir.vpk"};
    size_t total = 0;
    for (const char* pack : packs) {
        std::string error;
        auto archive = g64fs::VpkArchive::mount(root + pack, error);
        if (!archive) continue;
        source.archives.push_back(archive);
        std::vector<std::string> vmts;
        collectVmts(*archive, "materials", vmts);
        total += vmts.size();
        std::printf("corpus: %s: %zu .vmt files\n", pack, vmts.size());
        sets.emplace_back(archive, std::move(vmts));
    }
    std::error_code ec;
    const std::filesystem::path materialsDir = std::filesystem::path(root) / "garrysmod" / "materials";
    std::vector<std::string> looseNames;
    if (std::filesystem::exists(materialsDir, ec)) {
        for (const auto& item : std::filesystem::recursive_directory_iterator(materialsDir, ec)) {
            if (!item.is_regular_file() || item.path().extension() != ".vmt") continue;
            std::string rel = "materials/" + std::filesystem::relative(item.path(), materialsDir).generic_string();
            std::transform(rel.begin(), rel.end(), rel.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            source.loose[rel] = item.path().string();
            looseNames.push_back(rel);
        }
    }
    std::printf("corpus: %zu .vmt in VPKs, %zu loose\n", total, looseNames.size());
    if (total + looseNames.size() == 0) {
        std::printf("corpus: no game files found, skipped\n");
        return false;
    }

    // Read every file once, parse it, keep statistics.
    std::vector<std::vector<char>> contents;
    std::vector<std::string> names;
    for (auto& [archive, vmts] : sets)
        for (const std::string& path : vmts) {
            std::vector<char> bytes;
            if (const g64fs::PackEntryId entry = archive->find(path); entry != g64fs::kNoPackEntry && VpkSource::readEntry(*archive, entry, bytes)) {
                contents.push_back(std::move(bytes));
                names.push_back(path);
            }
        }
    for (const std::string& path : looseNames) {
        std::vector<char> bytes;
        if (source.readLoose(source.loose[path], bytes)) {
            contents.push_back(std::move(bytes));
            names.push_back(path);
        }
    }
    size_t bytesTotal = 0, withErrors = 0, empty = 0, patches = 0, directives = 0, bom = 0, backslash = 0;
    std::map<std::string, size_t> firstErrors;
    for (size_t i = 0; i < contents.size(); ++i) {
        bytesTotal += contents[i].size();
        VmtDoc doc;
        doc.parse(std::string_view(contents[i].data(), contents[i].size()));
        if (doc.empty()) ++empty;
        if (doc.errorCount()) { ++withErrors; std::printf("corpus: parse error in %s\n", names[i].c_str()); if (firstErrors.size() < 8) firstErrors[std::string(doc.firstError())]++; }
        if (doc.unsupportedDirectives()) ++directives;
        if (!doc.empty() && VmtDoc::equalsIgnoreCase(doc.node(doc.root()).key, "patch")) ++patches;
        if (contents[i].size() >= 3 && static_cast<unsigned char>(contents[i][0]) == 0xEF) ++bom;
        if (std::find(contents[i].begin(), contents[i].end(), '\\') != contents[i].end()) ++backslash;
    }
    std::printf("corpus: %zu files, %zu bytes, %zu empty, %zu with parse errors, %zu patch files, %zu with #include/#base, "
                "%zu with BOM, %zu with a backslash\n", contents.size(), bytesTotal, empty, withErrors, patches, directives, bom, backslash);
    for (const auto& [message, count] : firstErrors) std::printf("corpus: error x%zu: %s\n", count, message.c_str());

    // Parser benchmark: parse only, bytes already in memory.
    const int passes = 5;
    const auto start = Clock::now();
    size_t nodes = 0;
    for (int p = 0; p < passes; ++p)
        for (const auto& bytes : contents) {
            VmtDoc doc;
            doc.parse(std::string_view(bytes.data(), bytes.size()));
            nodes += doc.liveNodeCount();
        }
    const double perFileUs = nanosSince(start) / 1000.0 / (static_cast<double>(passes) * contents.size());
    std::printf("corpus: parse %.2f us per file (%zu nodes per pass)\n", perFileUs, nodes / passes);
    CHECK(perFileUs < 10.0);

    // Material state over the corpus: load every file through the full path (patches, shader, vars).
    AnyShaderCatalog catalog;
    MaterialDict dict(source, catalog);
    const uint32_t warnsBefore = WarnCount();
    size_t errorMaterials = 0, vars = 0, loaded = 0;
    const auto loadStart = Clock::now();
    for (const std::string& path : names) {
        const std::string name = path.substr(10, path.size() - 14);     // "materials/" and ".vmt"
        Material* material = dict.find(name, "Other", true);
        if (!material) continue;
        if (material->IsErrorMaterial()) { ++errorMaterials; std::printf("corpus: error material for %s\n", name.c_str()); continue; }
        ++loaded;
        vars += material->varCount();
    }
    std::printf("corpus: loaded %zu materials (%zu error), %zu vars, %u warnings, %.2f us per material incl. patches\n",
                loaded, errorMaterials, vars, WarnCount() - warnsBefore,
                nanosSince(loadStart) / 1000.0 / std::max<size_t>(1, names.size()));
    CHECK(loaded > 0 && dict.stats().loads == dict.count() - 1);
    return true;
}

// ------------------------------------------------------------------------------------------------ loader pause

// A scheduler for the loader: every job on a thread of its own, so that jobs run while the test thread holds the pause.
void submitOnThread(G64JobFn function, void* context, G64Priority, G64Counter*) { std::thread(function, context).detach(); }

// MaterialLoader::pause, as the picmip swap holds it: it returns only once running jobs have left their function, jobs that
// start while it is held wait at the gate, and a job that runs another inside its own (await) is not stopped by the gate it holds.
void testLoaderPause() {
    G64Core core{};
    core.size = sizeof core;
    core.Submit = &submitOnThread;
    MaterialLoader loader(&core);
    struct Probe {
        std::atomic<int> entered{0}, left{0};
        MaterialLoader* loader = nullptr;
        std::shared_ptr<LoadTicket> inner;
    };
    Probe slow, late, outer, nested;
    const auto waitFor = [](const std::atomic<int>& flag) {
        for (int i = 0; i < 5000 && !flag.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return flag.load() != 0;
    };
    const LoadTicket::Function slowJob = [](void* target) {
        auto* probe = static_cast<Probe*>(target);
        probe->entered.store(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        probe->left.store(1);
    };
    const LoadTicket::Function mark = [](void* target) {
        auto* probe = static_cast<Probe*>(target);
        probe->entered.store(1);
        probe->left.store(1);
    };
    const auto slowTicket = std::make_shared<LoadTicket>(slowJob, &slow);
    loader.schedule(slowTicket, G64_LOAD);
    CHECK(waitFor(slow.entered));
    const auto lateTicket = std::make_shared<LoadTicket>(mark, &late);
    {
        const auto paused = loader.pause();
        CHECK(slow.left.load() == 1);   // the running job left its function before pause returned
        loader.schedule(lateTicket, G64_LOAD);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        CHECK(late.entered.load() == 0);   // a job started meanwhile waits at the gate
    }
    CHECK(waitFor(late.left));   // and runs once the pause ends

    // A job awaiting another material's queued job runs it inside its own; a pause waiting meanwhile must not block that.
    outer.loader = &loader;
    outer.inner = std::make_shared<LoadTicket>(mark, &nested);
    const LoadTicket::Function awaiting = [](void* target) {
        auto* probe = static_cast<Probe*>(target);
        probe->entered.store(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));   // the pause below waits by now
        probe->inner->phase.store(LoadPhase::Queued);
        probe->loader->await(*probe->inner);
        probe->left.store(1);
    };
    const auto outerTicket = std::make_shared<LoadTicket>(awaiting, &outer);
    loader.schedule(outerTicket, G64_LOAD);
    CHECK(waitFor(outer.entered));
    { const auto paused = loader.pause(); }
    CHECK(outer.left.load() == 1 && nested.left.load() == 1);
    loader.await(*slowTicket);
    loader.await(*lateTicket);
    loader.await(*outerTicket);
    std::printf("loader pause: checked\n");
}

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    bool noGame = false;
    for (int i = 1; i < argc; ++i) noGame |= std::strcmp(argv[i], "--no-game") == 0;
    testNames();
    testParser();
    testVars();
    testMaterials();
    testFirstFade();
    varblocktest::run(&check);
    testLoaderPause();
    // A run without the game's files must not pass for a full one, unless the caller asked for it.
    constexpr int kExitSkipped = 3;
    const bool corpusRead = !noGame && testCorpus();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    if (noGame) std::printf("corpus: left out as asked, skipped\n");
    if (g_failed) return 1;
    if (corpusRead || noGame) return 0;
    std::printf("the game's .vmt files were not read: exit code %d\n", kExitSkipped);
    return kExitSkipped;
}
