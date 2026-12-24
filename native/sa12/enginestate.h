// Which map the engine is on, and whether it is loading, in play or in the menu. Read by the shader and pipeline warm-up
// (warmup.h) and by the in-game module's telemetry.
#pragma once
#include <windows.h>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace sa12
{
// Read through the engine's exported client interface, without a hook. The slots are GMod x64's
// VEngineClient015; each method's code is compared before the first call.
class EngineState
{
public:
    enum State { Unknown, Menu, Loading, InGame };
    static constexpr int SlotInGame = 26, SlotLoadingImage = 28, SlotLevelName = 51;
    void (*log)(const char*, ...) = nullptr;
    // tests: the state and map reported instead of the engine's
    std::atomic<int> testState{ -1 };
    char testMap[64] = "";

    // nullptr when the three methods are the known ones, else the one that is not.
    static const char* CheckMethods(void* const* vt)
    {
        // cmp dword [signon state], 6 (SIGNONSTATE_FULL); sete al; ret
        static const int inGame[] = { 0x83, 0x3D, -1, -1, -1, -1, 0x06, 0x0F, 0x94, 0xC0, 0xC3 };
        // movzx eax, byte [scr_drawloading]; ret
        static const int image[] = { 0x0F, 0xB6, 0x05, -1, -1, -1, -1, 0xC3 };
        // cmp byte [..], 0; je +8; lea rax, [..]; ret; cmp dword [signon state], 2 (connected); lea rax, [..]
        static const int level[] = { 0x80, 0x3D, -1, -1, -1, -1, 0x00, 0x74, 0x08, 0x48, 0x8D, 0x05, -1, -1, -1, -1, 0xC3, 0x83, 0x3D, -1, -1, -1, -1, 0x02, 0x48, 0x8D, 0x05 };
        if (!Match(vt[SlotInGame], inGame, _countof(inGame))) return "IsInGame";
        if (!Match(vt[SlotLoadingImage], image, _countof(image))) return "IsDrawingLoadingImage";
        if (!Match(vt[SlotLevelName], level, _countof(level))) return "GetLevelName";
        return nullptr;
    }

    // The state, and the map's name in lower case without folder and ending ("" when none).
    State Read(char (&map)[64])
    {
        map[0] = 0;
        if (int t = testState; t >= 0) { strncpy_s(map, testMap, _TRUNCATE); return State(t); }
        if (!Resolve()) return Unknown;
        void* const* vt = *reinterpret_cast<void* const* const*>(engine);
        const char* level = reinterpret_cast<const char*(__fastcall*)(void*)>(vt[SlotLevelName])(engine);
        if (!level || !*level) return Menu;
        const char* base = level;
        for (const char* c = level; *c; c++) if (*c == '/' || *c == '\\') base = c + 1;
        size_t n = 0;
        for (; base[n] && base[n] != '.' && n < sizeof map - 1; n++) map[n] = char(tolower(static_cast<unsigned char>(base[n])));
        map[n] = 0;
        bool in = reinterpret_cast<bool(__fastcall*)(void*)>(vt[SlotInGame])(engine);
        bool image = reinterpret_cast<bool(__fastcall*)(void*)>(vt[SlotLoadingImage])(engine);
        return in && !image ? InGame : Loading;
    }

private:
    std::mutex m;
    std::atomic<bool> decided{ false };
    void* engine = nullptr;

    static bool Match(const void* code, const int* want, size_t n)
    {
        auto c = static_cast<const uint8_t*>(code);
        for (size_t i = 0; i < n; i++) if (want[i] >= 0 && c[i] != want[i]) return false;
        return true;
    }
    bool Resolve()
    {
        if (decided.load(std::memory_order_acquire)) return engine != nullptr;
        std::lock_guard<std::mutex> g(m);
        if (decided) return engine != nullptr;
        HMODULE e = GetModuleHandleW(L"engine.dll");
        if (!e) return false;             // not loaded yet: asked again
        auto create = reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(e, "CreateInterface"));
        void* p = create ? create("VEngineClient015", nullptr) : nullptr;
        const char* why = !p ? "the interface" : CheckMethods(*static_cast<void* const* const*>(p));
        if (!why) engine = p;
        decided.store(true, std::memory_order_release);
        if (log && why) log("shaderapi12: warm-up: VEngineClient015 differs from the known build (%s): no wait at the end of loading", why);
        else if (log) log("shaderapi12: warm-up: the engine's load state is read through VEngineClient015");
        return engine != nullptr;
    }
};
}  // namespace sa12
