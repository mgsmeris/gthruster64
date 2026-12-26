// Model, material and texture prefetch from a map's lumps: see prefetch.h.
#include "prefetch.h"
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <string_view>
#include "../matsys/g64_material_ext.h"

namespace prefetch
{
namespace
{
constexpr uint32_t DictNameBytes = 128;
constexpr size_t MaxNameBytes = 260;
constexpr uint32_t ModelFiles = 4;        // .mdl, .vvd, .dx90.vtx, .phy

std::string Normalised(const char* s, size_t n)
{
    std::string out(s, n);
    for (char& c : out)
    {
        if (c == '\\') c = '/';
        else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// "materials/brick/wall.vmt" -> "brick/wall": what FindMaterial and FindTexture take.
bool GameName(const char* path, const char* extension, std::string& name)
{
    constexpr std::string_view Root = "materials/";
    std::string_view text(path);
    if (text.substr(0, Root.size()) != Root) return false;
    text.remove_prefix(Root.size());
    const size_t extensionBytes = std::strlen(extension);
    if (text.size() <= extensionBytes || text.compare(text.size() - extensionBytes, extensionBytes, extension) != 0) return false;
    name.assign(text.substr(0, text.size() - extensionBytes));
    return true;
}

g64ms::IG64MaterialSystem* g_materialSystem = nullptr;

bool PrefetchMaterialThunk(const char* vmtPath)
{
    std::string name;
    if (!g_materialSystem || !GameName(vmtPath, ".vmt", name)) return false;
    g_materialSystem->PrefetchMaterial(name.c_str(), G64_LOAD);   // the player is waiting for the map
    return true;
}

bool PrefetchTextureThunk(const char* vtfPath, int)
{
    std::string name;
    if (!g_materialSystem || !GameName(vtfPath, ".vtf", name)) return false;
    g_materialSystem->PrefetchTexture(name.c_str(), G64_LOAD);
    return true;
}

bool EndsWith(const std::string& s, const char* suffix)
{
    const size_t n = strlen(suffix);
    return s.size() >= n && !s.compare(s.size() - n, n, suffix);
}

// Keys of a material file whose value is a texture.
const char* const TextureKeys[] = { "$basetexture", "$basetexture2", "$texture2", "$bumpmap", "$bumpmap2", "$normalmap", "$normalmap2", "$detail", "$detail2",
                                    "$envmap", "$envmapmask", "$lightwarptexture", "$phongexponenttexture", "$blendmodulatetexture", "$selfillummask",
                                    "$ambientoccltexture", "$decaltexture", "$iris", "$corneatexture" };

bool IsTextureKey(const std::string& key)
{
    for (const char* k : TextureKeys)
        if (key == k) return true;
    return false;
}

// The next token of a material file: a quoted string or a bare word; braces are tokens of their own.
// Comments run from // to the end of the line. False at the end of the text.
bool NextToken(const char*& p, const char* end, std::string& token)
{
    for (;;)
    {
        while (p < end && (std::isspace(static_cast<unsigned char>(*p)) || *p == '\0')) p++;
        if (p + 1 < end && p[0] == '/' && p[1] == '/')
        {
            while (p < end && *p != '\n') p++;
            continue;
        }
        break;
    }
    if (p >= end) return false;
    token.clear();
    if (*p == '"')
    {
        for (p++; p < end && *p != '"' && *p != '\n'; p++) token.push_back(*p);
        if (p < end && *p == '"') p++;
        return true;
    }
    if (*p == '{' || *p == '}') { token.push_back(*p++); return true; }
    while (p < end && !std::isspace(static_cast<unsigned char>(*p)) && *p != '"' && *p != '{' && *p != '}') token.push_back(*p++);
    return true;
}
}   // namespace

bool ConnectRenderer()
{
    g_materialSystem = nullptr;
    const HMODULE module = GetModuleHandleW(L"materialsystem.dll");
    const auto create = module ? reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(module, "CreateInterface")) : nullptr;
    if (create) g_materialSystem = static_cast<g64ms::IG64MaterialSystem*>(create(g64ms::kMaterialExtensionName, nullptr));
    if (!g_materialSystem)
    {
        // Another module's hooks stay; ours are taken back.
        if (g_renderer.prefetchMaterial == &PrefetchMaterialThunk) g_renderer = {};
        return false;
    }
    g_renderer.prefetchMaterial = &PrefetchMaterialThunk;
    g_renderer.prefetchTexture = &PrefetchTextureThunk;
    return true;
}

std::vector<std::string> ModelBases(const uint8_t* d, uint32_t size)
{
    std::vector<std::string> out;
    if (size < 4) return out;
    int32_t count;
    memcpy(&count, d, 4);
    if (count < 0 || 4 + uint64_t(count) * DictNameBytes > size) return out;
    std::unordered_set<std::string> seen;
    for (int32_t i = 0; i < count; i++)
    {
        const char* name = reinterpret_cast<const char*>(d) + 4 + size_t(i) * DictNameBytes;
        const size_t length = strnlen(name, DictNameBytes);
        std::string path = Normalised(name, length);
        if (!EndsWith(path, ".mdl")) continue;
        path.resize(path.size() - 4);
        if (seen.insert(path).second) out.push_back(std::move(path));
    }
    return out;
}

std::vector<std::string> MaterialPaths(const uint8_t* data, uint32_t dataSize, const uint8_t* table, uint32_t tableSize)
{
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (uint32_t i = 0; i + 4 <= tableSize; i += 4)
    {
        int32_t offset;
        memcpy(&offset, table + i, 4);
        if (offset < 0 || static_cast<uint32_t>(offset) >= dataSize) continue;
        const char* name = reinterpret_cast<const char*>(data) + offset;
        const size_t length = strnlen(name, (std::min<size_t>)(MaxNameBytes, dataSize - static_cast<uint32_t>(offset)));
        if (!length) continue;
        std::string path = "materials/" + Normalised(name, length) + ".vmt";
        if (seen.insert(path).second) out.push_back(std::move(path));
    }
    return out;
}

void TextureNamesFromVmt(const char* text, size_t size, std::vector<std::string>& out)
{
    const char* p = text;
    const char* end = text + size;
    std::string token, key;
    bool wantValue = false;
    while (NextToken(p, end, token))
    {
        if (wantValue)
        {
            wantValue = false;
            std::string name = Normalised(token.data(), token.size());
            if (EndsWith(name, ".vtf")) name.resize(name.size() - 4);
            if (name.compare(0, 10, "materials/") == 0) name.erase(0, 10);
            // Render targets start with an underscore; "env_cubemap" is the map's own cubemap, not a file.
            if (!name.empty() && name[0] != '_' && name[0] != '{' && name[0] != '}' && name != "env_cubemap" && name.size() < MaxNameBytes)
                out.push_back("materials/" + name + ".vtf");
            continue;
        }
        key = Normalised(token.data(), token.size());
        wantValue = IsTextureKey(key);
    }
}

// ---- the reads -------------------------------------------------------------------------------------

void Prefetcher::AddMaterials(std::vector<std::string> paths)
{
    std::lock_guard<std::mutex> guard(lock_);
    for (auto& p : paths) materials_.push_back(std::move(p));
}

void Prefetcher::AddModels(std::vector<std::string> bases)
{
    std::lock_guard<std::mutex> guard(lock_);
    for (auto& p : bases) items_.push_back({ Kind::Model, std::move(p) });
}

void Prefetcher::Start()
{
    bool pump;
    uint32_t materialJobs = 0;
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (g_renderer.prefetchMaterial)
        {
            materialJobs = (std::min)({ MaxMaterialJobs, static_cast<uint32_t>((std::max)(core_.Workers() - 1, 1)), static_cast<uint32_t>(materials_.size()) });
            jobs_ += materialJobs;
        }
        else
        {
            for (; !materials_.empty(); materials_.pop_back()) items_.push_front({ Kind::Material, std::move(materials_.back()) });
        }
        pump = ReservePump();
    }
    for (uint32_t i = 0; i < materialJobs; i++) SubmitMaterials();
    if (pump) SubmitPump();
}

void Prefetcher::HandOverMaterials()
{
    for (uint32_t handed = 0; handed < MaterialsPerJob; handed++)
    {
        std::string path;
        {
            std::lock_guard<std::mutex> guard(lock_);
            if (cancelled_.load(std::memory_order_relaxed) || materials_.empty())
            {
                jobs_--;
                idle_.notify_all();
                return;
            }
            path = std::move(materials_.front());
            materials_.pop_front();
        }
        const bool taken = A2PrefetchMaterial(path.c_str());
        {
            std::lock_guard<std::mutex> guard(lock_);
            if (taken) stats_.taken++;
            else inFlight_++;
        }
        if (!taken) Read(Kind::Material, std::move(path));
    }
    SubmitMaterials();      // makes room for other jobs in between
}

// With the lock held. A reserved pump counts in jobs_ from here, so WaitIdle cannot report idle (and the
// owner free this object) between the reservation and the job's run.
bool Prefetcher::ReservePump()
{
    if (cancelled_.load(std::memory_order_relaxed) || pumps_ >= MaxPumpJobs) return false;
    pumps_++;
    jobs_++;
    return true;
}

// No counter: the core would write it after the job returns, when the owner may already have freed this
// object. WaitIdle's jobs_ is the wait.
void Prefetcher::SubmitPump() { core_.Submit(&Prefetcher::PumpJob, this, G64_STREAM, nullptr); }

bool Prefetcher::Next(Item& item)
{
    // Called with the lock held. Textures found in material files go first: they are the freshest names.
    if (stats_.bytes >= limits_.maxBytes) return false;
    std::deque<Item>& from = !found_.empty() ? found_ : items_;
    if (from.empty()) return false;
    item = std::move(from.front());
    from.pop_front();
    return true;
}

void Prefetcher::Pump()
{
    for (;;)
    {
        Item item;
        {
            std::lock_guard<std::mutex> guard(lock_);
            if (cancelled_.load(std::memory_order_relaxed) || inFlight_ >= limits_.window || !Next(item))
            {
                pumps_--;
                jobs_--;
                idle_.notify_all();
                return;
            }
            inFlight_ += item.kind == Kind::Model ? ModelFiles : 1;   // reserved here, so two jobs cannot both fill the last slot
        }
        Issue(item.kind, item.path);
    }
}

// The read's slot is reserved in inFlight_.
void Prefetcher::Read(Kind kind, std::string path)
{
    auto* request = new Request{ this, kind, std::move(path) };
    {
        std::lock_guard<std::mutex> guard(lock_);
        stats_.issued++;
    }
    if (read_(files_, request->path.c_str(), &Prefetcher::Finished, request)) return;
    delete request;
    std::lock_guard<std::mutex> guard(lock_);
    inFlight_--;
    stats_.missing++;
    idle_.notify_all();
}

void Prefetcher::Issue(Kind kind, const std::string& path)
{
    // A name another module took is not read: its reserved slots are free again.
    auto taken = [this, kind](bool by)
    {
        if (!by) return false;
        std::lock_guard<std::mutex> guard(lock_);
        stats_.taken++;
        inFlight_ -= kind == Kind::Model ? ModelFiles : 1;
        idle_.notify_all();
        return true;
    };

    switch (kind)
    {
    case Kind::Material:        // no renderer takes them (Start)
        Read(kind, path);
        break;
    case Kind::Texture:
        if (!taken(A2PrefetchTexture(path.c_str()))) Read(kind, path);
        break;
    case Kind::Model:
        if (taken(B2PrefetchModel((path + ".mdl").c_str()))) break;
        for (const char* extension : { ".mdl", ".vvd", ".dx90.vtx", ".phy" }) Read(kind, path + extension);   // ModelFiles of them
        break;
    }
}

void Prefetcher::Finished(void* request, const uint8_t* data, int size, bool ok)
{
    std::unique_ptr<Request> r(static_cast<Request*>(request));
    r->owner->Completed(*r, data, size, ok);
}

void Prefetcher::Completed(Request& request, const uint8_t* data, int size, bool ok)
{
    std::vector<std::string> textures;
    if (ok && request.kind == Kind::Material && data && size > 0) TextureNamesFromVmt(reinterpret_cast<const char*>(data), static_cast<size_t>(size), textures);
    bool pump;
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (ok) stats_.bytes += static_cast<uint32_t>((std::max)(size, 0));
        else stats_.missing++;
        for (auto& t : textures)
            if (seenTextures_.insert(t).second)
            {
                found_.push_back({ Kind::Texture, std::move(t) });
                stats_.textures++;
            }
        inFlight_--;
        pump = (!items_.empty() || !found_.empty()) && ReservePump();
        if (!pump) idle_.notify_all();
    }
    if (pump) SubmitPump();
}

bool Prefetcher::WaitIdle(uint32_t ms)
{
    std::unique_lock<std::mutex> guard(lock_);
    return idle_.wait_for(guard, std::chrono::milliseconds(ms), [this] { return inFlight_ == 0 && jobs_ == 0; });
}

Stats Prefetcher::Snapshot() const
{
    std::lock_guard<std::mutex> guard(lock_);
    return stats_;
}
}
