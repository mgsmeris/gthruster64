// Read-only VPK (Valve pak, versions 1 and 2) reader: the directory tree in memory, file data
// read from the numbered archives on demand. Used by the D3D12 shader API to load .vcs shaders.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace sa12
{
class Vpk
{
public:
    struct Entry { uint32_t crc; uint16_t preload; uint16_t archive; uint32_t offset, length; uint32_t preloadAt; };

    // dirPath: ..._dir.vpk
    bool Open(const std::wstring& dirPath)
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, dirPath.c_str(), L"rb") || !f) return false;
        std::vector<uint8_t> head(28);
        size_t got = fread(head.data(), 1, head.size(), f);
        uint32_t sig, ver, treeSize;
        if (got < 12) { fclose(f); return false; }
        memcpy(&sig, &head[0], 4); memcpy(&ver, &head[4], 4); memcpy(&treeSize, &head[8], 4);
        if (sig != 0x55AA1234 || (ver != 1 && ver != 2)) { fclose(f); return false; }
        uint32_t headerSize = ver == 2 ? 28 : 12;
        tree.resize(treeSize);
        fseek(f, long(headerSize), SEEK_SET);
        if (fread(tree.data(), 1, treeSize, f) != treeSize) { fclose(f); return false; }
        fclose(f);
        dataStart = headerSize + treeSize;
        dir = dirPath;
        base = dirPath.substr(0, dirPath.size() - 8);   // strip "_dir.vpk"
        return Parse();
    }

    const Entry* Find(const std::string& path) const
    {
        auto it = files.find(Lower(path));
        return it == files.end() ? nullptr : &it->second;
    }

    bool Read(const Entry& e, std::vector<uint8_t>& out)
    {
        out.resize(size_t(e.preload) + e.length);
        if (e.preload) memcpy(out.data(), tree.data() + e.preloadAt, e.preload);
        if (!e.length) return true;
        std::lock_guard<std::mutex> g(lock);
        FILE*& f = Archive(e.archive);
        if (!f) return false;
        uint64_t at = e.archive == 0x7FFF ? uint64_t(dataStart) + e.offset : e.offset;
        if (_fseeki64(f, int64_t(at), SEEK_SET)) return false;
        return fread(out.data() + e.preload, 1, e.length, f) == e.length;
    }

    size_t Count() const { return files.size(); }
    template <class F> void ForEach(F f) const { for (auto& kv : files) f(kv.first, kv.second); }

    ~Vpk() { for (auto& kv : archives) if (kv.second) fclose(kv.second); }

    static std::string Lower(std::string s)
    {
        for (auto& c : s) { if (c == '\\') c = '/'; else c = char(tolower(uint8_t(c))); }
        return s;
    }

private:
    std::wstring dir, base;
    std::vector<uint8_t> tree;
    uint32_t dataStart = 0;
    std::unordered_map<std::string, Entry> files;
    std::unordered_map<uint16_t, FILE*> archives;
    std::mutex lock;

    FILE*& Archive(uint16_t i)
    {
        FILE*& f = archives[i];
        if (!f)
        {
            wchar_t n[16];
            std::wstring p = i == 0x7FFF ? dir : (swprintf_s(n, L"_%03u.vpk", unsigned(i)), base + n);
            if (_wfopen_s(&f, p.c_str(), L"rb")) f = nullptr;
        }
        return f;
    }

    bool Parse()
    {
        size_t p = 0, n = tree.size();
        auto str = [&](std::string& s) -> bool
        {
            size_t e = p;
            while (e < n && tree[e]) e++;
            if (e >= n) return false;
            s.assign(reinterpret_cast<const char*>(&tree[p]), e - p);
            p = e + 1;
            return true;
        };
        std::string ext, path, name;
        for (;;)
        {
            if (!str(ext)) return false;
            if (ext.empty()) break;
            for (;;)
            {
                if (!str(path)) return false;
                if (path.empty()) break;
                for (;;)
                {
                    if (!str(name)) return false;
                    if (name.empty()) break;
                    if (p + 18 > n) return false;
                    Entry e{};
                    uint16_t term;
                    memcpy(&e.crc, &tree[p], 4); memcpy(&e.preload, &tree[p + 4], 2); memcpy(&e.archive, &tree[p + 6], 2);
                    memcpy(&e.offset, &tree[p + 8], 4); memcpy(&e.length, &tree[p + 12], 4); memcpy(&term, &tree[p + 16], 2);
                    p += 18;
                    if (term != 0xFFFF) return false;
                    e.preloadAt = uint32_t(p);
                    p += e.preload;
                    std::string full = (path == " " ? "" : path + "/") + name + (ext == " " ? "" : "." + ext);
                    files.emplace(Lower(full), e);
                }
            }
        }
        return true;
    }
};
}  // namespace sa12
