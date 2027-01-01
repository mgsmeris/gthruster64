#include "material.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

#include "diag.h"
#include "draw_run.h"
#include "gmod/ishader.h"
#include "material_dict.h"
#include "render/textures/gmod_texture.h"
#include "var_block.h"
#include "../sr/a2_api.h"

namespace g64ms {

namespace {

// The material whose load job the current thread is inside: its calls into itself must not wait for the job they belong to.
thread_local const Material* t_loading = nullptr;

struct LoadingScope {
    explicit LoadingScope(const Material* material) : previous(t_loading) { t_loading = material; }
    ~LoadingScope() { t_loading = previous; }
    LoadingScope(const LoadingScope&) = delete;
    LoadingScope& operator=(const LoadingScope&) = delete;
    const Material* previous;
};

constexpr size_t kMaxVars = 256;
constexpr int kPreviewNone = 2;   // MATERIAL_NO_PREVIEW_IMAGE
constexpr int kFlagVarCount = 4;
// Every shader's parameters start with the four flag vars, $color, $alpha and $basetexture.
constexpr size_t kColorVar = 4;
constexpr size_t kFlags2Var = 2;
constexpr size_t kAlphaVar = 5;
constexpr size_t kBaseTextureVar = 6;
constexpr const char* kFlagVarNames[kFlagVarCount] = {"$flags", "$flags_defined", "$flags2", "$flags_defined2"};

// Index = bit number in MaterialVarFlags_t. The names the stock shader system lists for the flags.
constexpr const char* kFlagNames[31] = {
    "$debug", "$no_fullbright", "$no_draw", "$use_in_fillrate_mode", "$vertexcolor", "$vertexalpha", "$selfillum",
    "$additive", "$alphatest", "$multipass", "$znearer", "$model", "$flat", "$nocull", "$nofog", "$ignorez",
    "$decal", "$envmapsphere", "$noalphamod", "$envmapcameraspace", "$basealphaenvmapmask", "$translucent",
    "$normalmapalphaenvmapmask", "$softwareskin", "$opaquetexture", "$envmapmode", "$nodecal", "$halflambert",
    "$wireframe", "$allowalphatocoverage", "$ignorealphamodulation"};

// The shader name that makes a .vmt a sub-rectangle (stock compares it, ignoring case, at 0x1BC0B before any shader lookup).
constexpr std::string_view kSubRectShader = "subrect";
// The group stock looks a sub-rectangle's page up in (0x157C7).
constexpr const char* kPageTextureGroup = "Decal textures";
// Stock insets the rectangle by one texel on each side when it turns it into page coordinates (the 1.0 and 2.0 at 0xADB34
// and 0xAF670), so that bilinear filtering never reaches the neighbouring image of the atlas.
constexpr float kPageInsetTexels = 1.0f;

bool equalsNoCase(std::string_view a, std::string_view b) { return VmtDoc::equalsIgnoreCase(a, b); }

bool containsNoCase(std::string_view text, std::string_view part) {
    for (size_t at = 0; at + part.size() <= text.size(); ++at)
        if (equalsNoCase(text.substr(at, part.size()), part)) return true;
    return false;
}

// "$Pos" and "$Size" are read as stock does, sscanf("%f %f"): a missing second number leaves that coordinate as it was.
void readFloatPair(std::string_view text, float* pair) {
    std::sscanf(std::string(text).c_str(), "%f %f", &pair[0], &pair[1]);
}

int flagBitOf(std::string_view name) {
    for (int bit = 0; bit < 31; ++bit)
        if (equalsNoCase(name, kFlagNames[bit])) return bit;
    return -1;
}

constexpr int kMaxMissingVarWarnings = 100;   // stock 0xE46D

int intOfNode(const VmtNode& node) {
    switch (node.type) {
        case VmtType::Int: return node.intValue;
        case VmtType::Float: return static_cast<int>(node.floatValue);
        case VmtType::String: return std::atoi(std::string(node.text).c_str());
        default: return 0;
    }
}

// The decision FUN_180011e50 makes for the text before '?': true when the key is to be ignored.
bool conditionRejects(std::string_view condition, const MaterialConditions& cfg) {
    const bool negate = !condition.empty() && condition[0] == '!';
    if (negate) condition.remove_prefix(1);
    bool reject;
    if (equalsNoCase(condition, "lowfill")) reject = !cfg.lowFill;
    else if (equalsNoCase(condition, "GPU>=3")) reject = cfg.gpuLevel < 3;
    else if (equalsNoCase(condition, "GPU>=2")) reject = cfg.gpuLevel < 2;
    else if (equalsNoCase(condition, "GPU>=1")) reject = cfg.gpuLevel < 1;
    else if (equalsNoCase(condition, "GPU<2")) reject = cfg.gpuLevel > 1;
    else if (equalsNoCase(condition, "GPU<3")) reject = cfg.gpuLevel > 2;
    else if (equalsNoCase(condition, "GPU<1")) reject = cfg.gpuLevel > 0;
    else if (equalsNoCase(condition, "hdr")) reject = !cfg.hdr || !cfg.hdr();
    else if (equalsNoCase(condition, "ldr")) reject = cfg.hdr && cfg.hdr();
    else if (equalsNoCase(condition, "srgb") || equalsNoCase(condition, "srgb_pc")) reject = !cfg.srgb || !cfg.srgb();
    else reject = true;   // the console and CSM tokens, and the unrecognised ones
    return negate != reject;
}

}   // namespace

std::string_view ResolveShaderAlias(std::string_view name) {
    struct Alias { const char* from; const char* to; };
    static constexpr Alias aliases[] = {
        {"zp_lightmappedgeneric", "LightmappedGeneric"}, {"zp_vertexlitgeneric", "VertexLitGeneric"},
        {"zp_worldvertextransition", "WorldVertexTransition"}, {"zp_water", "Water"}, {"grass", "UnlitGeneric"},
        {"character", "VertexLitGeneric"}, {"splinerope", "Cable"}, {"black", "UnlitGeneric"},
        {"SurfaceGGX", "VertexLitGeneric"}, {"WorldGGX", "WorldVertexTransition"},
        {"VertexBeckman", "VertexLitGeneric"}, {"sdk_unlitgeneric", "UnlitGeneric"},
        {"sdk_vertexlitgeneric", "VertexLitGeneric"}, {"sdk_vertexlitgeneric_dx9", "VertexLitGeneric"},
        {"sdk_lightmappedgeneric", "LightmappedGeneric"}, {"sdk_lightmappedgeneric_dx9", "LightmappedGeneric"},
        {"sdk_water", "Water"}, {"sdk_water_dx90", "Water"}};
    for (const Alias& alias : aliases)
        if (equalsNoCase(name, alias.from)) return alias.to;
    return name;
}

void MapShaderCatalog::add(ShaderDef def) {
    std::string key = def.name;
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    byLowerName_[std::move(key)] = std::move(def);
}

const ShaderDef* MapShaderCatalog::find(std::string_view name) const {
    std::string key(name);
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto it = byLowerName_.find(key);
    return it == byLowerName_.end() ? nullptr : &it->second;
}

Material::~Material() {
    dict_.loader().cancel(*ticket_);
    dropReplacement();
    if (page_) page_->DecrementReferenceCount();
    releaseRepresentativeTexture();
    releasePublishedVars();
    closeBlockPool();
    // The render thread still knows the material it bound last. An uncached one was drawn before it was destroyed (DeleteIfUnreferenced).
    MaterialShaderRuntime* runtime = dict_.shaderRuntime();
    if (!runtime) return;
    if (renderState_) runtime->finishDraws();
    runtime->materialGone(*this);
}

void Material::publishVars(VarBlock* block, uint32_t changeId) {
    if (publishedVars_) publishedVars_->release();
    publishedVars_ = block;
    publishedChangeId_ = changeId;
    heldBind_ = {};
    tintMoved_ = false;
    if (!block) return;
    block->changeId = changeId;
    readTint(publishedTint_);
}

void Material::keepShadowBlock(const ShadowBlock& kept) {
    if (shadowBlock_.block) shadowBlock_.block->release();
    shadowBlock_ = kept;
}

void Material::readTint(float tint[4]) const {
    const MaterialVar* color = commonVar(kColorVar);
    const MaterialVar* alpha = commonVar(kAlphaVar);
    for (int i = 0; i < 3; ++i) tint[i] = color ? color->m_VecVal[i] : 1.0f;
    tint[3] = alpha ? alpha->m_VecVal[0] : 1.0f;
}

uint32_t Material::alphaBits() const {
    const MaterialVar* alpha = commonVar(kAlphaVar);
    return std::bit_cast<uint32_t>(alpha && alpha->IsDefined() ? alpha->GetFloatValueInternal() : 1.0f);
}

std::optional<bool> Material::heldSolid() const {
    if (!(knownVarsFound_ & kSolidHeld) || solidAt_ != changeId_.load(std::memory_order_relaxed) || solidState_ != renderState_.serial() || loadPending())
        return std::nullopt;
    if (solidAlpha_ != alphaBits()) return std::nullopt;    // read last: a load job may be making the variables anew
    return solid_;
}

void Material::noteSolid(bool solid) {
    if (page_ || !renderState_) return;
    solid_ = solid;
    solidAt_ = changeId_.load(std::memory_order_relaxed);
    solidState_ = renderState_.serial();
    solidAlpha_ = alphaBits();
    knownVarsFound_ |= kSolidHeld;
}

bool Material::tintUnpublished() const {
    if (!tintMoved_) return false;
    float now[4];
    readTint(now);
    return !std::equal(now, now + 4, publishedTint_);
}

void Material::modulateUnreported(const float* color, float alpha) {
    if (holdsModulation(color, alpha)) return;
    MaterialVar* alphaVar = commonVar(kAlphaVar);
    MaterialVar* colorVar = commonVar(kColorVar);
    if (!alphaVar || !colorVar) return;
    const uint32_t changeId = changeId_.load(std::memory_order_relaxed);
    // A block made at this change id may have the old values: the write counts for the next one.
    if (alphaVar->storeFloat(alpha)) {
        tintMoved_ = true;
        noteVarWritten(kAlphaVar, changeId + 1);
    }
    if (color && colorVar->storeVector(color, 3)) {
        tintMoved_ = true;
        noteVarWritten(kColorVar, changeId + 1);
    }
    if (color) std::copy(color, color + 3, modulation_);
    else if (modulationAt_ != changeId) std::fill(modulation_, modulation_ + 3, std::numeric_limits<float>::quiet_NaN());
    modulation_[3] = alpha;
    modulationAt_ = changeId;
}

const std::shared_ptr<VarBlockPool>& Material::blockPool() {
    if (!blockPool_) {
        blockPool_ = std::make_shared<VarBlockPool>();
        varWrites_.assign(vars_.size(), changeId_.load(std::memory_order_relaxed));
    }
    return blockPool_;
}

// A block of the old list of variables must not be filled for the new one.
void Material::closeBlockPool() {
    if (!blockPool_) return;
    blockPool_->close();
    blockPool_.reset();
    varWrites_.clear();
}

Material::Material(MaterialDict& dict, std::string name, std::string textureGroup, bool manual)
    : dict_(dict),
      ticket_(std::make_shared<LoadTicket>(&Material::loadEntry, this)),
      name_(std::move(name)),
      textureGroup_(std::move(textureGroup)),
      manual_(manual) {}

bool Material::setSource(std::unique_ptr<VmtDoc> source) {
    // "black" is an old name of the black tool texture (stock 0xF6F8).
    if (source && source->root() != VmtDoc::kNone && equalsNoCase(source->node(source->root()).key, "black") && !dict_.shaders().find("black"))
        source->setString(source->root(), "$basetexture", "tools/toolsblack");
    source_ = std::move(source);
    textNodes_.clear();
    shaderOverride_.clear();
    precachedVars_ = buildVars();
    precached_ = precachedVars_;
    // With streaming the proxies are made by the game thread once the load job has ended (ensureProxies at the first bind).
    if (!dict_.streaming()) ensureProxies();
    return precachedVars_;
}

void Material::awaitLoad() const {
    if (t_loading != this) dict_.loader().await(*ticket_);
}

uint8_t Material::declaredIn(const VmtDoc& document) {
    const uint32_t root = document.root();
    if (root == VmtDoc::kNone) return kDeclarationsRead;
    // Also in a section for some shader level, which the load alone decides on.
    const auto declares = [&](uint32_t section) { const uint32_t list = document.find(section, "Proxies"); return list != VmtDoc::kNone && document.firstChild(list) != VmtDoc::kNone; };
    bool proxies = declares(root);
    for (uint32_t child = document.firstChild(root); !proxies && child != VmtDoc::kNone; child = document.next(child)) proxies = declares(child);
    return static_cast<uint8_t>(kDeclarationsRead | (proxies ? kDeclaresProxies : 0) | (equalsNoCase(document.node(root).key, kSubRectShader) ? kDeclaresSubRect : 0));
}

uint8_t Material::pendingDeclares() {
    uint8_t declared = declared_.load(std::memory_order_acquire);
    if (!declared) {
        const std::unique_ptr<VmtDoc> document = dict_.readDocument(name_, false);   // the load reports what is wrong with the file
        declared = document ? declaredIn(*document) : kDeclarationsRead;
        declared_.store(declared, std::memory_order_release);
    }
    return declared;
}

void Material::cancelLoad() { dict_.loader().cancel(*ticket_); }

void Material::requestLoad(G64Priority priority) {
    MaterialLoader& loader = dict_.loader();
    if (!loader.threaded() || loadPending() || failed_) return;
    // A sub-rectangle has no shader of its own: once read it is complete.
    if (!unread_ && (renderState_ || page_ || !dict_.shaderRuntime() || (!precachedVars_ && !source_))) return;
    // Never in the frame class: a texture header wait helps with frame jobs, also while its thread holds the shader entry lock,
    // which a material job takes again (the lock is not recursive). A thread that needs the material runs its job itself.
    proxiesMayChange();
    matrixReadAt_.reset();
    translucentAt_.reset();   // so holdsDraw says no without a look at what the job writes
    loader.schedule(ticket_, (std::max)(priority, G64_LOAD));
}

void Material::loadAhead() {
    requestLoad(G64_LOAD);
    if (loadPending() && pendingIsSubRect()) awaitLoad();
}

bool Material::readVars() {
    if (unread_) {
        unread_ = false;
        std::unique_ptr<VmtDoc> document = prereadSource_ ? std::move(prereadSource_) : dict_.readDocument(name_, true);
        if (!document) {
            failed_ = true;
            return false;
        }
        setSource(std::move(document));
    } else if (source_ && !precachedVars_) {
        PrecacheVars();
    }
    return true;
}

void Material::completeVars() {
    if (t_loading == this || (!loadPending() && (precachedVars_ || failed_))) return;
    if (inDrawRun()) {
        drawRunHazard("a material without its variables");
        return;
    }
    settle();
    if (precachedVars_ || failed_) return;
    const LoadingScope scope(this);
    readVars();
}

void Material::load() {
    const LoadingScope scope(this);
    if (!readVars()) return;
    precached_ = precachedVars_;
    if (!precachedVars_ || renderState_ || page_) return;
    if (MaterialShaderRuntime* runtime = dict_.shaderRuntime()) {
        runtime->initialiseMaterial(*this);
        takeRepresentativeTexture();
        if (lacksPasses()) becomeErrorShader(*runtime);
    }
}

MaterialVar* Material::addVar(std::unique_ptr<MaterialVar> var) {
    var->setOwner(varOwner_);
    var->setIndex(vars_.size());
    closeBlockPool();
    vars_.push_back(std::move(var));
    knownVarsFound_ = 0;
    return vars_.back().get();
}

MaterialVar* Material::findOwnVar(std::string_view name) const {
    const size_t index = findSymbol(MaterialDict::varSymbol(name, false));
    return index < vars_.size() ? vars_[index].get() : nullptr;
}

size_t Material::findSymbol(uint16_t symbol) const {
    if (symbol == kInvalidVarSymbol) return vars_.size();
    // From the last: a shader with a parameter of its own that has a common one's name uses that one (stock 0xE440).
    for (size_t index = vars_.size(); index-- > 0;)
        if (vars_[index]->m_nameSymbol == symbol) return index;
    return vars_.size();
}

MaterialVar* Material::commonVar(size_t index) const { return index < vars_.size() ? vars_[index].get() : nullptr; }

void Material::rebuildParamPointers() {
    paramPointers_.clear();
    for (const auto& var : vars_) paramPointers_.push_back(var.get());
}

uint32_t Material::shaderSection(std::string_view shader) const {
    const uint32_t root = source_ ? source_->root() : VmtDoc::kNone;
    if (root == VmtDoc::kNone) return VmtDoc::kNone;
    const auto named = [&](std::string_view suffix) {
        if (const uint32_t plain = source_->find(root, suffix); plain != VmtDoc::kNone) return plain;
        return source_->find(root, std::string(shader) + "_" + std::string(suffix));
    };
    const MaterialConditions& machine = dict_.conditions();
    const int gpu = machine.gpuLevel, dx = machine.dxLevel ? machine.dxLevel() : 95;
    const bool hdr = machine.hdr && machine.hdr(), srgb = machine.srgb && machine.srgb();
    const struct { bool applies; const char* suffix; } candidates[] = {
        {gpu < 1, "GPU<1"}, {gpu < 2, "GPU<2"}, {gpu >= 1, "GPU>=1"}, {gpu >= 2, "GPU>=2"},
        {dx < 90, "<DX90"}, {dx < 95, "<DX95"}, {dx < 90, "<DX90_20b"}, {dx >= 90, ">=DX90_20b"}, {dx <= 90, "<=DX90"}, {dx >= 90, ">=DX90"}, {dx > 90, ">DX90"},
        {hdr, "hdr_dx9"}, {hdr, "hdr"}, {!hdr, "ldr"}, {srgb, "srgb"}, {dx >= 90, "dx9"}};
    for (const auto& candidate : candidates)
        if (candidate.applies)
            if (const uint32_t section = named(candidate.suffix); section != VmtDoc::kNone) return section;
    return VmtDoc::kNone;
}

// A key's value as KeyValues::GetString gives it.
static std::string textOf(const VmtNode& node) {
    char text[64];
    if (node.type == VmtType::Int) std::snprintf(text, sizeof text, "%d", node.intValue);
    else if (node.type == VmtType::Float) std::snprintf(text, sizeof text, "%f", node.floatValue);
    else return std::string(node.text);
    return text;
}

// Stock 0x10940.
void Material::readKeys(uint32_t section, bool over, KeysRead& read) {
    const size_t params = shaderDef_->params.size();
    // Stock asks for the text of the first key it reads (0x10A7A), and the key keeps it: a number there, "$abovewater" "1", makes a
    // variable of type string.
    if (const uint32_t first = source_->firstChild(section); first != VmtDoc::kNone && (over || shaderSection_ == VmtDoc::kNone))
    {
        read.firstText = textOf(source_->node(first));
        if (std::find(textNodes_.begin(), textNodes_.end(), first) == textNodes_.end()) textNodes_.push_back(first);
    }
    for (uint32_t child = source_->firstChild(section); child != VmtDoc::kNone; child = source_->next(child)) {
        const VmtNode& node = source_->node(child);
        std::string_view key = node.key;
        const size_t question = key.rfind('?');
        if (onModel_) {
            const std::string name(key.substr(question == std::string_view::npos ? 0 : question + 1));
            if (containsNoCase(name, "$ignorez")) {
                if (varOwner_ == this) Warn("Ignoring material flag '%s' on material '%s'.\n", name.c_str(), read.firstText.c_str());
                continue;
            }
        }
        const bool conditional = question != std::string_view::npos && question != 0;
        if (conditional && conditionRejects(key.substr(0, question), dict_.conditions())) continue;
        if (question != std::string_view::npos) key.remove_prefix(question + 1);

        // A key for the map compiler and the editor (%compilewater) is no variable in the game (stock 0x10B14).
        if (key.starts_with('%')) continue;

        const int bit = flagBitOf(key);
        if (bit >= 0) {
            const uint32_t mask = 1u << bit;
            uint32_t& seen = over ? read.overFlags : read.flags;
            if (seen & mask) {
                Warn("Error! Flag \"%s\" is multiply defined in material \"%s\"!\n", std::string(node.key).c_str(), name_.c_str());
                continue;
            }
            if (read.overFlags & mask) continue;
            seen |= mask;
            const uint32_t flags = static_cast<uint32_t>(vars_[0]->m_intVal);
            vars_[0]->SetIntValue(static_cast<int>(intOfNode(node) ? (flags | mask) : (flags & ~mask)));
            vars_[1]->SetIntValue(vars_[1]->m_intVal | static_cast<int>(mask));
            continue;
        }

        // A shader parameter is found by the key without its condition, any other var by the whole key: a conditional key replaces the
        // plain one of a parameter ("$fogcolor", then "srgb?$fogcolor"; 0x10CDA) and is a second var of the name otherwise.
        size_t index = vars_.size();
        for (size_t i = (std::min)(params, vars_.size()); i-- > 0;)
            if (VmtDoc::equalsIgnoreCase(vars_[i]->GetName(), key)) { index = i; break; }
        for (size_t i = params; index == vars_.size() && i < vars_.size(); ++i)
            if (VmtDoc::equalsIgnoreCase(vars_[i]->GetName(), node.key)) index = i;
        const bool known = index < vars_.size();
        if (known && read.defined[index] && !(conditional && index < params)) {
            if (over || !read.over[index]) Warn("Error! Variable \"%s\" is multiply defined in material \"%s\"!\n", std::string(node.key).c_str(), name_.c_str());
            continue;
        }
        std::unique_ptr<MaterialVar> var = MaterialVar::FromVmtNode(*source_, child, nullptr);
        if (var && (node.type == VmtType::Int || node.type == VmtType::Float) && std::find(textNodes_.begin(), textNodes_.end(), child) != textNodes_.end())
            var->SetStringValue(textOf(node).c_str());
        if (!var) continue;
        if (!known && vars_.size() >= kMaxVars) {
            Warn("%s got too many parameters! %zu\n", name_.c_str(), vars_.size() + 1);
            continue;
        }
        var->m_nameSymbol = dict_.varSymbol(var->GetName(), true);
        read.defined[index] = 1;
        if (over) read.over[index] = 1;
        if (known) {
            var->setOwner(varOwner_);
            var->setIndex(index);
            vars_[index] = std::move(var);
        } else {
            addVar(std::move(var));
        }
    }
}

bool Material::buildVars() {
    // A model's flag stays from one shader of the fallback chain to the next (stock 0xF9E4).
    const bool modelFlag = !shaderOverride_.empty() && !vars_.empty() && (static_cast<uint32_t>(vars_[0]->m_intVal) & MATERIAL_VAR_MODEL) != 0;
    closeBlockPool();
    shaderParamsInitialised_ = false;
    vars_.clear();
    knownVarsFound_ = 0;
    paramPointers_.clear();
    shaderName_.clear();
    matrixReadAt_.reset();
    shaderDef_ = nullptr;
    renderState_.reset();
    const uint32_t root = source_ ? source_->root() : VmtDoc::kNone;
    proxiesMayChange();
    declaresProxies_ = false;
    if (root != VmtDoc::kNone)
        if (const uint32_t proxies = source_->find(root, "Proxies"); proxies != VmtDoc::kNone) declaresProxies_ = source_->firstChild(proxies) != VmtDoc::kNone;

    // Only the file loader makes sub-rectangles; a material made from a tree keeps the shader lookup (and its unknown-shader error).
    if (root != VmtDoc::kNone && !manual_ && shaderOverride_.empty() && equalsNoCase(source_->node(root).key, kSubRectShader)) {
        buildSubRect(root);
        rebuildParamPointers();
        return true;
    }
    if (page_) {
        page_->DecrementReferenceCount();
        page_ = nullptr;
        pageOffset_[0] = pageOffset_[1] = 0.0f;
        pageScale_[0] = pageScale_[1] = 1.0f;
        rectSize_[0] = rectSize_[1] = 0.0f;
    }

    std::string wanted = "Wireframe";
    if (!shaderOverride_.empty()) {
        wanted = shaderOverride_;
    } else if (root == VmtDoc::kNone) {
        Warn("Shader not specified in material %s\nUsing wireframe instead...\n", name_.c_str());
    } else {
        // The old names stand for others only while no shader has them.
        wanted = std::string(source_->node(root).key);
        if (!dict_.shaders().find(wanted)) wanted = std::string(ResolveShaderAlias(wanted));
    }
    const ShaderDef* def = dict_.shaders().find(wanted);
    if (!def) {
        if (equalsNoCase(wanted, "patch")) {
            Warn("Error: Patch material \"%s\" encountered an error\n", name_.c_str());
            wanted = "LightmappedGeneric";
        } else {
            Warn("Error: Material \"%s\" uses unknown shader \"%s\"\n", name_.c_str(), wanted.c_str());
            wanted = "Wireframe";
        }
        def = dict_.shaders().find(wanted);
        if (!def) return false;
    }
    shaderName_ = def->name;
    shaderDef_ = def;
    if (shaderOverride_.empty()) {
        shaderSection_ = shaderSection(wanted);
        shaderSectionNew_ = shaderSection_ != VmtDoc::kNone;
    }
    if (shaderSection_ != VmtDoc::kNone)
        if (const uint32_t proxies = source_->find(shaderSection_, "Proxies"); proxies != VmtDoc::kNone) declaresProxies_ = source_->firstChild(proxies) != VmtDoc::kNone;

    declared_.store(static_cast<uint8_t>(kDeclarationsRead | (declaresProxies_ ? kDeclaresProxies : 0)), std::memory_order_release);

    for (const char* flagName : kFlagVarNames) {
        auto var = std::make_unique<MaterialVar>(flagName, dict_.varSymbol(flagName, true), nullptr);
        var->SetIntValue(0);
        addVar(std::move(var));
    }
    // A shader indexes params[] by its own parameter numbers, so a real shader's list (it starts with the four flag
    // vars) is followed position by position, repeated names included. A parameter the file does not set stays
    // undefined (stock ParseMaterialVars, RVA 0x10DCC); the shader system gives it its type's value after InitShaderParams.
    const bool positional = def->params.size() >= kFlagVarCount && equalsNoCase(def->params[0].name, kFlagVarNames[0]);
    for (size_t index = positional ? kFlagVarCount : 0; index < def->params.size(); ++index) {
        const ShaderParamDef& param = def->params[index];
        if (!positional && findOwnVar(param.name)) continue;
        addVar(std::make_unique<MaterialVar>(param.name, dict_.varSymbol(param.name, true), nullptr));
    }

    if (def->params.size() > 0 && modelFlag) vars_[0]->SetIntValue(static_cast<int>(MATERIAL_VAR_MODEL));
    if (root != VmtDoc::kNone) {
        KeysRead read;
        read.defined.assign(kMaxVars, 0);
        read.over.assign(kMaxVars, 0);
        if (shaderSection_ != VmtDoc::kNone) readKeys(shaderSection_, true, read);
        readKeys(root, false, read);
    }
    rebuildParamPointers();
    return true;
}

// Every key becomes one of the material's own vars ($Pos, $Size and $Material included), as stock's loop at 0x15700 does.
void Material::buildSubRect(uint32_t root) {
    float position[2] = {0.0f, 0.0f};
    rectSize_[0] = rectSize_[1] = 0.0f;
    std::string_view pageName;
    bool namesPage = false;
    for (uint32_t child = source_->firstChild(root); child != VmtDoc::kNone; child = source_->next(child)) {
        const VmtNode& node = source_->node(child);
        if (equalsNoCase(node.key, "$Pos")) {
            readFloatPair(node.text, position);
        } else if (equalsNoCase(node.key, "$Size")) {
            readFloatPair(node.text, rectSize_);
        } else if (equalsNoCase(node.key, "$Material")) {
            pageName = node.text;
            namesPage = true;
        }
        std::unique_ptr<MaterialVar> var = MaterialVar::FromVmtNode(*source_, child, nullptr);
        if (!var) continue;
        var->m_nameSymbol = dict_.varSymbol(var->GetName(), true);
        addVar(std::move(var));
    }

    // Stock stops the game here with Error(). The error material keeps every forwarded call valid instead. A page naming the
    // sub-rectangle itself would forward each call back to it without end.
    // This runs on a load job: the page is referenced inside the dictionary's lookup, so the game thread cannot free it between
    // the lookup and the reference.
    Material* page = namesPage && !equalsNoCase(pageName, name_) ? dict_.findReferenced(pageName, kPageTextureGroup, true) : nullptr;
    // A page that is a sub-rectangle itself could lead back here the same way through a longer chain.
    if (page && page->subRectPage()) {
        Warn("Subrect material '%s' names another subrect material as its page\n", name_.c_str());
        page->DecrementReferenceCount();
        page = nullptr;
    } else if (!page) {
        Warn("Fatal: Subrect material '%s' is missing $material parameter!\n", name_.c_str());
    }
    if (!page) {
        page = dict_.errorMaterial();
        page->IncrementReferenceCount();
    }
    adoptPage(page);

    const float pageWidth = static_cast<float>(page->GetMappingWidth());
    const float pageHeight = static_cast<float>(page->GetMappingHeight());
    pageOffset_[0] = (position[0] + kPageInsetTexels) / pageWidth;
    pageOffset_[1] = (position[1] + kPageInsetTexels) / pageHeight;
    pageScale_[0] = (rectSize_[0] - 2.0f * kPageInsetTexels) / pageWidth;
    pageScale_[1] = (rectSize_[1] - 2.0f * kPageInsetTexels) / pageHeight;
}

// Takes over a reference the caller holds on `page`, and lets the old page's go.
void Material::adoptPage(Material* page) {
    if (page_) page_->DecrementReferenceCount();
    page_ = page;
    proxiesMayChange();
}

bool Material::flag(uint32_t bit) const {
    settle();
    return !vars_.empty() && (static_cast<uint32_t>(vars_[0]->m_intVal) & bit) != 0;
}

bool Material::flag2(uint32_t bit) const {
    settle();
    return vars_.size() > kFlags2Var && (static_cast<uint32_t>(vars_[kFlags2Var]->m_intVal) & bit) != 0;
}

// ---- what the shader decided about the material. Stock's accessors (CMaterial vtable 0xADF68, the slot in brackets) all
// complete the material first (Precache, slot 63) and then read $flags2; the engine builds the map's surfaces, lightmaps and
// tangents from the answers, and the particle system picks its vertex layout from IsSpriteCard.

bool Material::IsVertexLit() {   // [19] 0x101B0
    // The shader API asks at every bind.
    if (const DrawValues* recorded = recordedValues())
        return recorded->state && (recorded->params[kFlags2Var]->GetIntValueInternal() & MATERIAL_VAR2_LIGHTING_VERTEX_LIT) != 0;
    if (Material* page = subRectPage()) return page->IsVertexLit();
    Precache();
    return renderState_ && flag2(MATERIAL_VAR2_LIGHTING_VERTEX_LIT);
}
bool Material::UsesEnvCubemap() {   // [22] 0x12520
    if (Material* page = subRectPage()) return page->UsesEnvCubemap();
    Precache();
    return shader() && flag2(MATERIAL_VAR2_USES_ENV_CUBEMAP);
}
bool Material::NeedsTangentSpace() {   // [23] 0x106E0
    if (Material* page = subRectPage()) return page->NeedsTangentSpace();
    Precache();
    return shader() && flag2(MATERIAL_VAR2_NEEDS_TANGENT_SPACES);
}
bool Material::NeedsPowerOfTwoFrameBufferTexture(bool checkThisFrame) {   // [24] 0x10600: the shader answers (its slot 11)
    if (Material* page = subRectPage()) return page->NeedsPowerOfTwoFrameBufferTexture(checkThisFrame);
    Precache();
    IShader* instance = shader();
    return instance && !paramPointers_.empty() && instance->NeedsPowerOfTwoFrameBufferTexture(paramPointers_.data(), checkThisFrame);
}
bool Material::NeedsFullFrameBufferTexture(bool checkThisFrame) {   // [25] 0x10550: the shader's slot 12
    if (Material* page = subRectPage()) return page->NeedsFullFrameBufferTexture(checkThisFrame);
    Precache();
    IShader* instance = shader();
    return instance && !paramPointers_.empty() && instance->NeedsFullFrameBufferTexture(paramPointers_.data(), checkThisFrame);
}
bool Material::GetPropertyFlag(int type) {   // [32] 0xEEA0
    constexpr int kNeedsLightmap = 0;          // MATERIAL_PROPERTY_NEEDS_LIGHTMAP
    constexpr int kNeedsBumpedLightmaps = 3;   // MATERIAL_PROPERTY_NEEDS_BUMPED_LIGHTMAPS
    if (Material* page = subRectPage()) return page->GetPropertyFlag(type);
    Precache();
    if (!renderState_) return false;
    if (type == kNeedsLightmap) return flag2(MATERIAL_VAR2_LIGHTING_LIGHTMAP);
    if (type == kNeedsBumpedLightmaps) return flag2(MATERIAL_VAR2_LIGHTING_BUMPED_LIGHTMAP);
    return false;
}
bool Material::NeedsLightmapBlendAlpha() {   // [38] 0x105B0
    if (Material* page = subRectPage()) return page->NeedsLightmapBlendAlpha();
    Precache();
    return flag2(MATERIAL_VAR2_BLEND_WITH_LIGHTMAP_ALPHA);
}
bool Material::NeedsSoftwareLighting() {   // [39] 0x10660
    if (Material* page = subRectPage()) return page->NeedsSoftwareLighting();
    Precache();
    return shader() && flag2(MATERIAL_VAR2_NEEDS_SOFTWARE_LIGHTING);
}
bool Material::IsSpriteCard() {   // [51] 0xFFD0
    if (Material* page = subRectPage()) return page->IsSpriteCard();
    Precache();
    return renderState_ && flag2(MATERIAL_VAR2_IS_SPRITECARD);
}
bool Material::IsUsingVertexID() const {   // [84] 0x10170: no Precache
    if (Material* page = subRectPage()) return page->IsUsingVertexID();
    return flag2(MATERIAL_VAR2_USES_VERTEXID);
}
int Material::GetNumAnimationFrames() {   // [6] 0xE870: the representative texture's frames
    if (Material* page = subRectPage()) return page->GetNumAnimationFrames();
    Precache();
    g64tex::gmod::ITexture* texture = sizeTexture_ ? sizeTexture_ : representativeTexture();
    if (texture) return texture->GetNumAnimationFrames();
    Warn("CMaterial::GetNumAnimationFrames:\nno representative texture for material %s\n", name_.c_str());
    return 1;
}

void Material::setFlags(uint32_t flags) {
    if (!vars_.empty()) vars_[0]->SetIntValue(static_cast<int>(flags));
}

// Stock 0x11710: a flag that is as asked is left alone; one that changes counts as defined from then on.
void Material::SetMaterialVarFlag(uint32_t bit, bool on) {
    if (Material* page = subRectPage()) return page->SetMaterialVarFlag(bit, on);
    if (vars_.empty()) return;
    const uint32_t flags = static_cast<uint32_t>(vars_[0]->m_intVal);
    if (((flags & bit) != 0) == on) return;
    setFlags(on ? (flags | bit) : (flags & ~bit));
    vars_[1]->SetIntValue(static_cast<int>(static_cast<uint32_t>(vars_[1]->m_intVal) | bit));
}

bool Material::GetMaterialVarFlag(uint32_t bit) const {
    if (Material* page = subRectPage()) return page->GetMaterialVarFlag(bit);
    return flag(bit);
}

int Material::GetPreviewImageProperties(int* width, int* height, int* imageFormat, bool* isTranslucent) const {
    if (Material* page = subRectPage()) return page->GetPreviewImageProperties(width, height, imageFormat, isTranslucent);
    *width = 0;
    *height = 0;
    *imageFormat = 0;
    *isTranslucent = false;
    return kPreviewNone;
}

int Material::GetPreviewImage(unsigned char* data, int width, int height, int imageFormat) const {
    if (Material* page = subRectPage()) return page->GetPreviewImage(data, width, height, imageFormat);
    return kPreviewNone;
}

void Material::GetMaterialOffset(float* offset) {
    settle();
    offset[0] = pageOffset_[0];
    offset[1] = pageOffset_[1];
}

void Material::GetMaterialScale(float* scale) {
    settle();
    scale[0] = pageScale_[0];
    scale[1] = pageScale_[1];
}

void Material::GetLowResColorSample(float s, float t, float* color) const {
    if (Material* page = subRectPage()) return page->GetLowResColorSample(s, t, color);
    settle();
    const g64tex::gmod::ITexture* texture = sizeTexture_ ? sizeTexture_ : precached_ ? representativeTexture() : nullptr;
    if (texture) return texture->GetLowResColorSample(s, t, color);
    color[0] = color[1] = 255.0f;   // stock's answer without a texture (0xE710)
    color[2] = 0.0f;
}

// A sub-rectangle answers with its page's var first and its own second (stock 0x15330); the complaint is its own.
IMaterialVar* Material::FindVar(const char* name, bool* found, bool complain) {
    completeVars();
    if (Material* page = subRectPage()) {
        bool inPage = false;
        IMaterialVar* pageVar = page->FindVar(name, &inPage, false);
        if (inPage) {
            if (found) *found = true;
            return pageVar;
        }
    }
    MaterialVar* var = findOwnVar(name);
    if (found) *found = var != nullptr;
    if (var) return var;
    static std::atomic<int> warnings{0};
    if (complain && warnings.load(std::memory_order_relaxed) < kMaxMissingVarWarnings) {
        Warn("No such variable \"%s\" for material \"%s\"\n", name, name_.c_str());
        warnings.fetch_add(1, std::memory_order_relaxed);
    }
    static MaterialVar dummy("$dummyVar", kInvalidVarSymbol, nullptr);
    return &dummy;
}

MaterialVar* Material::knownVar(KnownVar which) {
    static constexpr const char* kNames[] = {"$treesway", "$lightmap", "$translucent_material"};
    static_assert(std::size(kNames) == static_cast<size_t>(KnownVar::FirstEye));
    static_assert(std::size(kNames) + std::size(sr::kEyeVarNames) == static_cast<size_t>(KnownVar::Count));
    if (Material* page = subRectPage())
        if (MaterialVar* pageVar = page->knownVar(which)) return pageVar;
    const size_t index = static_cast<size_t>(which);
    if (!(knownVarsFound_ & 1u << index)) {
        knownVars_[index] = findOwnVar(index < std::size(kNames) ? kNames[index] : sr::kEyeVarNames[index - std::size(kNames)]);
        knownVarsFound_ |= 1u << index;
    }
    return knownVars_[index];
}

bool Material::readsModelMatrix() {
    static constexpr const char* kSkinning[] = {"VertexLitGeneric", "UnlitGeneric", "EyeRefract", "Eyes", "Teeth", "DepthWrite"};
    const uint32_t changeId = changeId_.load(std::memory_order_relaxed);
    if (matrixReadAt_ == changeId) return matrixRead_;   // never that of a part of a page, and dropped before a load
    if (Material* page = subRectPage()) return page->readsModelMatrix();
    const IMaterialVar* sway = treeSwayVar();
    matrixRead_ = (sway && sway->GetIntValueInternal() != 0) || !flag2(MATERIAL_VAR2_SUPPORTS_HW_SKINNING) ||
                  std::none_of(std::begin(kSkinning), std::end(kSkinning), [&](const char* name) { return _stricmp(shaderName_.c_str(), name) == 0; });
    matrixReadAt_ = changeId;
    return matrixRead_;
}

// Stock 0xE4F0. The caller keeps the token, 0 at first, for the one name it asks for: the name's symbol once it has one, and the place the
// variable had in the last material that has it (most callers ask materials of one shader). Callers on two threads may share a token.
IMaterialVar* Material::FindVarFast(const char* name, unsigned int* token) {
    constexpr uint32_t kPlaceShift = 16, kPlaceMask = 0xFF, kNamed = 1u << 24;
    static_assert(kMaxVars <= kPlaceMask + 1);
    completeVars();
    if (Material* page = subRectPage())
        if (IMaterialVar* pageVar = page->FindVarFast(name, token)) return pageVar;
    std::atomic_ref<unsigned int> kept(*token);
    const uint32_t known = kept.load(std::memory_order_relaxed);
    const size_t last = known >> kPlaceShift & kPlaceMask;
    uint16_t symbol = static_cast<uint16_t>(known);
    if (!(known & kNamed)) symbol = MaterialDict::varSymbol(name, false);
    else if (last < vars_.size() && vars_[last]->m_nameSymbol == symbol) return vars_[last].get();
    if (symbol == kInvalidVarSymbol) return nullptr;
    const size_t place = findSymbol(symbol);
    const bool found = place < vars_.size();
    if (found || !(known & kNamed)) kept.store(kNamed | static_cast<uint32_t>(found ? place : 0) << kPlaceShift | symbol, std::memory_order_relaxed);
    return found ? vars_[place].get() : nullptr;
}

// The modulation goes to the vars, so the shader's initialisation comes first, as in stock (ColorModulate, AlphaModulate 0xD0F0 and
// their getters 0xE600 and 0xE660 all begin with Precache). It may lay the vars out again for a fallback shader, and a material whose
// vars were dropped has none until then: a value set earlier was lost, and the first faded draw came out opaque.
void Material::ColorModulate(float r, float g, float b) {
    if (Material* page = subRectPage()) return page->ColorModulate(r, g, b);
    Precache();
    if (MaterialVar* color = commonVar(kColorVar)) color->SetVecValue3(r, g, b);
}

void Material::AlphaModulate(float alpha) {
    if (Material* page = subRectPage()) return page->AlphaModulate(alpha);
    Precache();
    if (MaterialVar* var = commonVar(kAlphaVar)) var->SetFloatValue(alpha);
}

float Material::GetAlphaModulation() {
    if (Material* page = subRectPage()) return page->GetAlphaModulation();
    Precache();
    const MaterialVar* var = commonVar(kAlphaVar);
    return var && var->IsDefined() ? var->GetFloatValueInternal() : 1.0f;
}

void Material::GetColorModulation(float* r, float* g, float* b) {
    if (Material* page = subRectPage()) return page->GetColorModulation(r, g, b);
    Precache();
    const MaterialVar* color = commonVar(kColorVar);
    *r = *g = *b = 1.0f;
    if (color && color->type() == MATERIAL_VAR_TYPE_VECTOR) {
        *r = color->m_VecVal[0];
        *g = color->m_VecVal[1];
        *b = color->m_VecVal[2];
    }
}

void Material::SetShader(const char* shaderName) {
    if (Material* page = subRectPage()) return page->SetShader(shaderName);
    const ShaderDef* def = dict_.shaders().find(ResolveShaderAlias(shaderName));
    if (!def) return;
    shaderName_ = def->name;
    for (const ShaderParamDef& param : def->params) {
        if (findOwnVar(param.name) || vars_.size() >= kMaxVars) continue;
        addVar(std::make_unique<MaterialVar>(param.name, dict_.varSymbol(param.name, true), nullptr));
    }
    rebuildParamPointers();
    changeId_.fetch_add(1, std::memory_order_relaxed);
}

// Stock 0x11A80. A .vmt of the material's own name whose root is "patch" is laid over the parameters. A sub-rectangle keeps its page
// and its place on it whatever it is given, unless that names another page (0x15B70, 0x15650); nobody gives it that.
void Material::SetShaderAndParams(KeyValues* keyValues) {
    if (subRectPage()) return;
    Uncache(false);
    dropReplacement();
    manual_ = true;
    shaderOverride_.clear();
    ProxyKeyValuesBridge* bridge = dict_.proxyHost().bridge();
    std::unique_ptr<VmtDoc> source = keyValues && bridge ? bridge->read(*keyValues) : nullptr;
    if (source) dict_.overlayPatchFile(name_, *source);
    source_ = std::move(source);
    textNodes_.clear();
    unread_ = !source_;
    failed_ = false;
    Precache();
    ensureProxies();
}

void Material::Refresh() {
    if (Material* page = subRectPage()) return page->Refresh();
    Uncache(false);
    Precache();
    ensureProxies();
}

void Material::RefreshPreservingMaterialVars() {
    if (Material* page = subRectPage()) return page->RefreshPreservingMaterialVars();
    Uncache(true);
    Precache();
    ensureProxies();
}

void Material::DeleteIfUnreferenced() {
    if (error_ || heldByGame()) return;
    // One that is still being drawn stays, as it always did. Not when it has been uncached: nobody would ask for its end again, so its
    // draws are finished first.
    if (frameReferences_ > 0 && (loadPending() || (!renderState_ && !page_)))
        if (MaterialShaderRuntime* runtime = dict_.shaderRuntime()) runtime->finishDraws();
    if (refCount_ <= 0) dict_.destroy(this);
}

void Material::buildProxies() {
    proxiesMayChange();
    if (source_) proxies_.build(dict_.proxyHost(), this, name_, *source_, shaderSection_);
    proxiesBuilt_ = true;
}

void Material::ensureProxies() {
    settle();
    // Making them may run Lua. A load the render thread does while the game thread waits leaves them for the next bind.
    if (precachedVars_ && !proxiesBuilt_ && !onDrawingThread()) buildProxies();
}

// The next bind makes a new copy of the variables, also when none has changed.
void Material::leaveStateToFrames() {
    releasePublishedVars();
    MaterialShaderRuntime* runtime = dict_.shaderRuntime();
    if (runtime && renderState_.share().use_count() > 1) runtime->stateReplaced();
}

void Material::Uncache(bool preserveVars) {
    settle();
    // Stock's sub-rectangle only clears its precached bit (0x15C00): it keeps its vars and its page.
    if (page_) {
        precached_ = false;
        return;
    }
    // Of a load job that was taken back: the next load reads the file as it is then.
    prereadSource_.reset();
    if (unread_) declared_.store(0, std::memory_order_release);
    leaveStateToFrames();
    renderState_.reset();
    translucentAt_.reset();
    releaseRepresentativeTexture();
    proxiesMayChange();
    proxies_.release();
    proxiesBuilt_ = false;
    // As stock (0x1240F): a material told to keep them has its vars for as long as anything holds it.
    if (!preserveVars && !(keepVars_ && heldByGame())) {
        onModel_ = false;
        declaresProxies_ = false;   // kept with the vars: buildVars sets it from the .vmt they came from
        declared_.store(0, std::memory_order_release);
        closeBlockPool();
        discardVars();
        knownVarsFound_ = 0;
        paramPointers_.clear();
        precachedVars_ = false;
        // Stock reads the .vmt whenever it makes the variables (0x112A4), so a file that was edited, or that another mounted
        // addon now provides, counts from the next use on. A material made from a tree has no file: it keeps the tree.
        if (!manual_) {
            dropReplacement();   // built from the file as it was read before
            source_.reset();
            textNodes_.clear();
            shaderSection_ = VmtDoc::kNone;
            shaderSectionNew_ = false;
            unread_ = true;
            failed_ = false;
        }
    }
    precached_ = false;
}

// The variables give back what they hold here, in their order: that decides which textures and materials are still held, and the
// thread that asked sees it at once. What is left of them is memory. A material has a few hundred blocks of it and the allocator's
// lock is one the load jobs take all the time, so a worker frees them.
void Material::discardVars() {
    if (vars_.empty()) return;
    for (const std::unique_ptr<MaterialVar>& var : vars_) var->dropKept();
    auto* discarded = new std::vector<std::unique_ptr<MaterialVar>>(std::move(vars_));
    vars_.clear();
    dict_.loader().runDetached([](void* vars) { delete static_cast<std::vector<std::unique_ptr<MaterialVar>>*>(vars); }, discarded);
}

void Material::buildReplacement(uint32_t generation) {
    dropReplacement();
    auto built = std::make_unique<Material>(dict_, name_, textureGroup_, manual_);
    built->varOwner_ = this;
    built->source_ = source_;
    built->onModel_ = onModel_;
    std::copy(reflectivity_, reflectivity_ + 3, built->reflectivity_);
    built->load();
    replacement_ = std::move(built);
    replacementGeneration_ = generation;
}

bool Material::adoptReplacement(uint32_t generation) {
    if (!replacement_ || replacementGeneration_ != generation) return false;
    replacementGeneration_ = 0;
    releasePublishedVars();
    closeBlockPool();
    Material& other = *replacement_;
    vars_.swap(other.vars_);
    knownVarsFound_ = other.knownVarsFound_ = 0;
    paramPointers_.swap(other.paramPointers_);
    shaderName_.swap(other.shaderName_);
    shaderOverride_.swap(other.shaderOverride_);
    std::swap(shaderSection_, other.shaderSection_);
    std::swap(shaderSectionNew_, other.shaderSectionNew_);
    textNodes_.swap(other.textNodes_);
    std::swap(shaderDef_, other.shaderDef_);
    renderState_.swap(other.renderState_);
    std::swap(declaresProxies_, other.declaresProxies_);
    std::swap(precached_, other.precached_);
    std::swap(precachedVars_, other.precachedVars_);
    std::swap(sizeTexture_, other.sizeTexture_);
    std::swap(mappingWidth_, other.mappingWidth_);
    std::swap(mappingHeight_, other.mappingHeight_);
    std::swap(reflectivity_, other.reflectivity_);
    // The proxies hold the old vars: they stay with them, and the next bind makes new ones.
    proxiesMayChange();
    proxies_.swap(other.proxies_);
    proxiesBuilt_ = false;
    changeId_.fetch_add(1, std::memory_order_relaxed);
    const std::vector<const IMaterialVar*> changed = std::move(varsChanged_);
    varsChanged_.clear();
    if (varsChangedFor_ != s_varWatch.load(std::memory_order_relaxed)) return true;
    for (const std::unique_ptr<MaterialVar>& old : other.vars_) {
        if (!old || std::find(changed.begin(), changed.end(), old.get()) == changed.end()) continue;
        bool found = false;
        IMaterialVar* now = FindVar(old->GetName(), &found, false);
        if (found && now) now->CopyFrom(old.get());
    }
    return true;
}

void Material::watchVarChanges(uint32_t change) {
    s_varWatchThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    s_varWatch.store(change, std::memory_order_relaxed);
}

bool Material::dropReplacement() {
    replacementGeneration_ = 0;
    if (!replacement_) return false;
    replacement_->proxies_.release();   // before the vars they point at
    replacement_.reset();
    return true;
}

// A call from inside this material's own load (the shader reading a texture it has just loaded) finds the load under way,
// as stock's does (its precached bit is set before the shader runs).
void Material::Precache() {
    // A parallel run's threads read materials only: one that still has work to do here stops the run.
    const bool recorded = recordedValues() != nullptr;
    if (inDrawRun()) {
        if (!(recorded || drawReady()) || drawRunForced(DrawRunSite::Material)) drawRunHazard("a material not loaded");
        return;
    }
    if (recorded) return;
    settle();
    if (t_loading == this) return;
    load();
}

g64tex::gmod::ITexture* Material::representativeTexture() const {
    ITexture* texture = nullptr;
    for (const char* name : {"$basetexture", "$envmapmask", "$bumpmap", "$dudvmap", "$normalmap"}) {
        const MaterialVar* var = findOwnVar(name);
        if (!var || !var->storedTexture() || var->storedTexture() == kLocalCubemapTexture) continue;
        texture = var->storedTexture();
        break;
    }
    if (!texture) texture = MaterialVar::ErrorTexture();
    // The materials' textures are the texture library's fronts (texture_services.h).
    return reinterpret_cast<g64tex::gmod::ITexture*>(texture);
}

void Material::takeRepresentativeTexture() {
    g64tex::gmod::ITexture* texture = representativeTexture();
    if (texture) texture->IncrementReferenceCount();
    releaseRepresentativeTexture();
    if (const MaterialVar* base = commonVar(kBaseTextureVar)) base->textureReflectivity(reflectivity_[0], reflectivity_[1], reflectivity_[2]);
    if (!texture) return;   // no error texture yet: asked for at every call until there is one
    sizeTexture_ = texture;
    mappingWidth_ = static_cast<uint16_t>(texture->GetMappingWidth());
    mappingHeight_ = static_cast<uint16_t>(texture->GetMappingHeight());
}

void Material::releaseRepresentativeTexture() {
    if (sizeTexture_) sizeTexture_->DecrementReferenceCount();
    sizeTexture_ = nullptr;
}

int Material::mappingSize(bool height) {
    constexpr int kNoTextureSize = 64;
    Precache();
    if (page_) return static_cast<int>(rectSize_[height ? 1 : 0]);   // stock truncates the float (cvttss2si)
    if (sizeTexture_) return height ? mappingHeight_ : mappingWidth_;
    g64tex::gmod::ITexture* texture = representativeTexture();
    if (!texture) return kNoTextureSize;
    return height ? texture->GetMappingHeight() : texture->GetMappingWidth();
}

VertexFormat_t Material::GetVertexFormat() const {
    if (const DrawValues* recorded = recordedValues()) return recorded->state ? recorded->state->vertexFormat : 0;
    if (Material* page = subRectPage()) return page->GetVertexFormat();
    // The format comes out of the shader's snapshots, so a material that has none yet gets them now, as stock does.
    const_cast<Material*>(this)->Precache();
    return renderState_ ? renderState_->vertexFormat : 0;
}

bool Material::HasProxy() const {
    if (Material* page = subRectPage()) return page->HasProxy();
    return !proxies_.empty() || declaresProxies_;
}

bool Material::countsProxies() {
    if (Material* page = subRectPage()) return page->countsProxies();
    if (!HasProxy()) return false;
    // A material that is never bound, as that of a skin no prop has, would else be one whose proxies nobody knows for as long as it lives.
    if (!proxiesBuilt_ && !loadPending()) ensureProxies();
    return !proxiesBuilt_ || !proxies_.repeatable();
}

Material::ProxyUse Material::proxyUse() {
    settle();
    proxiesAsked_.store(true, std::memory_order_relaxed);
    if (Material* page = subRectPage()) return page->proxyUse();
    if (!HasProxy()) return ProxyUse::None;
    const bool counted = countsProxies();
    proxiesAsked_.store(true, std::memory_order_relaxed);   // countsProxies may have made them, which is a change
    return counted ? ProxyUse::Counted : ProxyUse::Repeatable;
}

bool Material::IsTranslucent() {
    if (Material* page = subRectPage()) return page->IsTranslucent();
    return IsTranslucentInternal(GetAlphaModulation());
}

bool Material::translucentNow() {
    if (Material* page = subRectPage()) return page->translucentNow();
    const uint32_t changeId = changeId_.load(std::memory_order_relaxed);
    if (translucentAt_ != changeId) {
        if (!hasPasses()) return IsTranslucent();
        translucentOpaque_ = IsTranslucentInternal(1.0f);
        translucentAt_ = changeId;
    }
    if (translucentOpaque_) return true;
    if (modulationAt_ == changeId) return modulation_[3] < 1.0f && hasPasses();   // what $alpha has
    const MaterialVar* alpha = commonVar(kAlphaVar);
    return (alpha && alpha->m_VecVal[0] < 1.0f && hasPasses());
}

void Material::DrawMesh(VertexCompressionType_t compression) {
    // A recorded draw reads nothing but its values. One without them has the material to itself: page_ is read without waiting.
    const bool recorded = drawValues().params != nullptr;
    if (!recorded && page_) return page_->DrawMesh(compression);
    MaterialShaderRuntime* runtime = dict_.shaderRuntime();
    if (!runtime || !(recorded || precachedVars_)) return;
    if (const IMaterialVar* const* params = drawParams(); params[0] && (params[0]->GetIntValueInternal() & MATERIAL_VAR_NO_DRAW)) return;
    if (!recorded && !renderState_) Precache();
    if (drawRunStopped()) return;
    if (drawState()) runtime->drawMesh(*this, compression);
}

bool Material::PrecacheVars(KeyValues*, KeyValues*, void*, int) {
    settle();
    if (unread_) {
        const LoadingScope scope(this);
        return readVars() && precachedVars_;
    }
    if (!source_) return false;
    shaderOverride_.clear();   // the chain of fallback shaders starts again
    precachedVars_ = buildVars();
    return precachedVars_;
}

bool Material::useFallbackShader(std::string_view shaderName) {
    // The section named after the fallback shader, else the one found before, else one for this shader (stock 0xF913 to 0xFA2C).
    if (!shaderSectionNew_ && source_ && source_->root() != VmtDoc::kNone)
        if (const uint32_t section = source_->find(source_->root(), shaderName); section != VmtDoc::kNone) shaderSection_ = section;
    shaderSectionNew_ = false;
    if (shaderSection_ == VmtDoc::kNone) {
        shaderSection_ = shaderSection(shaderName);
        shaderSectionNew_ = shaderSection_ != VmtDoc::kNone;
    }
    shaderOverride_ = std::string(shaderName);
    precachedVars_ = buildVars();
    return precachedVars_;
}

void Material::AddMaterialVar(IMaterialVar* var) {
    settle();
    if (vars_.size() >= kMaxVars) return;
    addVar(std::unique_ptr<MaterialVar>(static_cast<MaterialVar*>(var)));
    rebuildParamPointers();
}

// ---- the rest of the calls a sub-rectangle hands to its page. The ones the render thread makes read page_ without waiting:
// it only draws materials a bind found loaded.

void Material::RecomputeStateSnapshots() {
    if (Material* page = subRectPage()) return page->RecomputeStateSnapshots();
    settle();
    MaterialShaderRuntime* runtime = dict_.shaderRuntime();
    if (!precached_ || !renderState_ || !runtime) return;   // stock 0xFBE0: nothing to remake before the material was used
    leaveStateToFrames();
    runtime->recomputeState(*this);
    if (lacksPasses()) becomeErrorShader(*runtime);
}

// Whether a shader ran and drew nothing.
bool Material::lacksPasses() const { return shaderDef_ && renderState_ && renderState_->groups[0].passCount == 0; }

// Stock 0x11CC0, for a material whose shader takes no snapshot: it has the Wireframe shader's variables until it is read again.
void Material::becomeErrorShader(MaterialShaderRuntime& runtime) {
    constexpr int kKeptFlags = 0x800;
    Warn("Material \"%s\":\n   No render states in shader \"%s\"\n", GetName(), shaderName_.c_str());
    const int kept = vars_.empty() ? 0 : vars_[0]->GetIntValueInternal() & kKeptFlags;
    proxiesMayChange();
    proxies_.release();
    releasePublishedVars();
    closeBlockPool();
    vars_.clear();
    std::shared_ptr<const VmtDoc> source;
    source.swap(source_);
    shaderOverride_ = "Wireframe";
    const bool built = buildVars();
    source.swap(source_);
    proxiesBuilt_ = true;   // it has none
    declaresProxies_ = false;
    if (!built) return;
    for (const size_t flags : {size_t(0), size_t(1)}) vars_[flags]->SetIntValue(vars_[flags]->GetIntValueInternal() | kept);
    runtime.initialiseMaterial(*this);
    takeRepresentativeTexture();
}
// Whether the shader made a render state: one without passes is none to stock (0xFC96).
bool Material::hasPasses() const { return renderState_ && renderState_->groups[0].passCount > 0; }
bool Material::IsAlphaTested() {
    completeVars();
    if (Material* page = subRectPage()) return page->IsAlphaTested();
    Precache();
    // Stock's (0xFED0): the shader's state or the material's own flag; without a state neither.
    return hasPasses() && ((renderState_->flags & kStateAlphaTested) != 0 || flag(MATERIAL_VAR_ALPHATEST));
}
bool Material::NeedsSoftwareSkinning() {
    completeVars();
    if (Material* page = subRectPage()) return page->NeedsSoftwareSkinning();
    Precache();
    return flag(MATERIAL_VAR_NEEDS_SOFTWARE_SKINNING);
}
void Material::GetReflectivity(MaterialVec3& reflectivity) {
    if (Material* page = subRectPage()) return page->GetReflectivity(reflectivity);
    Precache();
    // Stock's (0xE230): the base texture's, and no other's. The engine lights models with what the world around them reflects.
    reflectivity = {reflectivity_[0], reflectivity_[1], reflectivity_[2]};
    if (sizeTexture_) return;
    if (const MaterialVar* base = commonVar(kBaseTextureVar)) base->textureReflectivity(reflectivity.x, reflectivity.y, reflectivity.z);
}
bool Material::IsTwoSided() {
    completeVars();
    if (Material* page = subRectPage()) return page->IsTwoSided();
    return flag(MATERIAL_VAR_NOCULL);
}
int Material::GetNumPasses() {
    if (Material* page = subRectPage()) return page->GetNumPasses();
    return 1;
}
int Material::GetTextureMemoryBytes() {
    if (Material* page = subRectPage()) return page->GetTextureMemoryBytes();
    G64_UNIMPLEMENTED();
    return 0;
}
int Material::ShaderParamCount() const {
    if (Material* page = subRectPage()) return page->ShaderParamCount();
    return static_cast<int>(vars_.size());
}
IMaterialVar** Material::GetShaderParams() {
    if (Material* page = subRectPage()) return page->GetShaderParams();
    return paramPointers_.data();
}
void Material::SetUseFixedFunctionBakedLighting(bool enable) {
    if (Material* page = subRectPage()) return page->SetUseFixedFunctionBakedLighting(enable);
    G64_UNIMPLEMENTED();
}
MorphFormat_t Material::GetMorphFormat() const {
    if (Material* page = subRectPage()) return page->GetMorphFormat();
    G64_UNIMPLEMENTED();
    return 0;
}
const char* Material::GetShaderName() const {
    const_cast<Material*>(this)->completeVars();
    if (Material* page = subRectPage()) return page->GetShaderName();
    return shaderName_.empty() ? "shader_error" : shaderName_.c_str();   // stock's answer without a shader (0xF066)
}
void Material::CallBindProxy(void* renderable) {
    if (Material* page = subRectPage()) return page->CallBindProxy(renderable);
    if (onDrawingThread()) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) Note("proxies of \"%s\" asked for on a drawing thread: not called\n", name_.c_str());
        return;
    }
    ensureProxies();
    proxies_.bind(renderable);
}
IMaterial* Material::CheckProxyReplacement(void* renderable) {
    if (Material* page = subRectPage()) return page->CheckProxyReplacement(renderable);
    return this;
}
bool Material::WasReloadedFromWhitelist() {
    if (Material* page = subRectPage()) return page->WasReloadedFromWhitelist();
    return false;
}
void Material::SetNeedsWhiteLightmap(bool value) {
    if (Material* page = subRectPage()) return page->SetNeedsWhiteLightmap(value);
    needsWhiteLightmap_ = value;
}
bool Material::GetNeedsWhiteLightmap() const {
    if (Material* page = subRectPage()) return page->GetNeedsWhiteLightmap();
    return needsWhiteLightmap_;
}
void Material::ReloadTextures() {
    if (Material* page = subRectPage()) return page->ReloadTextures();
    G64_UNIMPLEMENTED();
}
IShader* Material::GetShader() const {
    if (page_) return page_->GetShader();
    return shader();
}
bool Material::PerformDebugTrace() {
    if (page_) return page_->PerformDebugTrace();
    return debugTrace_;
}
bool Material::NoDebugOverride() const {
    if (page_) return page_->NoDebugOverride();
    return flag(MATERIAL_VAR_NO_DEBUG_OVERRIDE);
}
void Material::ToggleSuppression() {
    if (Material* page = subRectPage()) return page->ToggleSuppression();
    suppressed_ = !suppressed_;
}
bool Material::IsSuppressed() const {
    if (page_) return page_->IsSuppressed();
    return suppressed_;
}
void Material::ToggleDebugTrace() {
    if (Material* page = subRectPage()) return page->ToggleDebugTrace();
    debugTrace_ = !debugTrace_;
}
bool Material::UseFog() const {
    if (page_) return page_->UseFog();
    return !flag(MATERIAL_VAR_NOFOG);
}
ShaderRenderState_t* Material::GetRenderState() {
    if (page_) return page_->GetRenderState();
    return nullptr;
}
bool Material::NeedsFixedFunctionFlashlight() const {
    if (page_) return page_->NeedsFixedFunctionFlashlight();
    return false;
}
void Material::ReportVarChanged(IMaterialVar* var) {
    if (page_) return page_->ReportVarChanged(var);
    const uint32_t changeId = changeId_.fetch_add(1, std::memory_order_relaxed) + 1;
    // A sub-rectangle reports its own variables to its page, whose list they are not in.
    if (auto* changed = static_cast<MaterialVar*>(var); changed && changed->GetOwningMaterial() == this) noteVarWritten(changed->index(), changeId);
    const uint32_t watch = s_varWatch.load(std::memory_order_relaxed);
    if (!watch || t_loading || s_varWatchThread.load(std::memory_order_relaxed) != std::this_thread::get_id()) return;
    if (varsChangedFor_ != watch) {
        varsChanged_.clear();
        varsChangedFor_ = watch;
    }
    if (std::find(varsChanged_.begin(), varsChanged_.end(), var) == varsChanged_.end()) varsChanged_.push_back(var);
}
uint32_t Material::GetChangeID() const {
    if (page_) return page_->GetChangeID();
    return changeId_.load(std::memory_order_relaxed);
}
// Stock 0x100D0: the snapshots are taken at full alpha, so a faded material is translucent whatever they say.
bool Material::IsTranslucentInternal(float alphaModulation) const {
    if (page_) return page_->IsTranslucentInternal(alphaModulation);
    const IShader* instance = shader();
    if (!instance || !hasPasses()) return false;
    return (renderState_->flags & kStateTranslucent) != 0 || alphaModulation < 1.0f ||
           instance->IsTranslucent(const_cast<IMaterialVar**>(paramPointers_.data()));
}
void Material::PrecacheMappingDimensions() {
    if (Material* page = subRectPage()) page->PrecacheMappingDimensions();
}
void Material::FindRepresentativeTexture() {
    if (Material* page = subRectPage()) page->FindRepresentativeTexture();
}
void Material::DecideShouldReloadFromWhitelist(IFileList* filesToReload) {
    if (Material* page = subRectPage()) page->DecideShouldReloadFromWhitelist(filesToReload);
}
void Material::ReloadFromWhitelistIfMarked() {
    if (Material* page = subRectPage()) page->ReloadFromWhitelistIfMarked();
}

}   // namespace g64ms
