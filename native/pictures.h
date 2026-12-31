// Picture files that become materials (Material("x.png"), AddonMaterial) without decoding them again on every visit.
//
// resources.dll makes such a material in one call, and the script has it when the call returns: 2850 reads the file,
// decodes it with FreeImage, turns it into 32-bit pixels, scales it to a power of two and flips it; 2DF0 fills the
// texture and scales the full picture again for every smaller size. A 1920x1080 picture costs 60 to 130 ms that way.
//
// The file is still read by the shipped code, from the same place, with the same errors. What follows depends only
// on its bytes, so the finished pixels are kept on disk (picturestore.h) under a hash of those bytes and of
// everything else that shapes the result. On the next visit they are read instead of made. A PNG seen for the first
// time is unpacked by pngfast.h. All of this happens inside the same call and gives the same pixels; a file that
// cannot be decoded goes through the shipped code every time and fails the way it always does.
//
// The shipped functions stay in place. 2850 gets a frame around it, and single calls inside 2850 and 2DF0 are
// answered from here while the picture they work on is one of ours; else they go where they always went.
#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "engine/detour.h"
#include "imgresize.h"
#include "picturestore.h"
#include "pngfast.h"
#pragma comment(lib, "bcrypt.lib")

namespace pictures
{
// ---- resources.dll, Dec 2026 build ------------------------------------------------------------
constexpr DWORD BuildTime = 0x6B11EB88, BuildCheckSum = 0x000EAA0E;
constexpr enginepatch::FunctionSite LoadSite = { 0x2850, 0x59F, 0x42F177A06B79FC60 };       // bool LoadBits(CImage*)
constexpr enginepatch::FunctionSite RegenerateSite = { 0x2DF0, 0x380, 0xE54727FA1171071C };  // with its jump table
constexpr enginepatch::FunctionSite AllocateSite = { 0x8F50, 0x394, 0x8107BA1C28F1D86A };
constexpr size_t LoadSiteMoved = 8;                                        // push rbp; push rdi; lea rbp, [rsp-4Fh]
constexpr size_t RvaHardwareConfig = 0xDC680, SlotAnySize = 0xA0;          // whether textures need no power of two

// FreeImage. A bitmap is a pointer to a pointer; its rows start with the bottom one until 2850 flips it.
constexpr size_t RvaDecode = 0xC020, RvaTo32 = 0xCC80, RvaDrop = 0xBDC0, RvaScale = 0xDDF0, RvaFlip = 0xD960;
constexpr size_t RvaBits = 0xA920, RvaPitch = 0xB230, RvaWidth = 0xB370, RvaHeight = 0xAE50, RvaBpp = 0xA7F0;
using DecodeFn = void*(int type, void* stream, int flags);
using To32Fn = void*(void* bitmap);
using DropFn = void(void* bitmap);
using ScaleFn = void*(void* bitmap, uint32_t width, uint32_t height, int filter);
using FlipFn = int(void* bitmap);
using AllocateFn = void*(int headerOnly, void* bits, uint32_t pitch, int type, int width, int height, int bpp, unsigned red, unsigned green, unsigned blue);

// The calls that are answered here, in the order in which they are made. Only Decode starts something: the others
// pass everything on until it has, so it is the last one written and the first one taken back.
struct CallSite { size_t at, target; };
enum Call : size_t { CallDecode, CallTo32, CallDropDecoded, CallScaleFull, CallFlip, CallScaleLevel, CallDropLevel, CallDropFull, CallCount };
constexpr CallSite Calls[CallCount] = { { 0x2C50, RvaDecode }, { 0x2CA3, RvaTo32 }, { 0x2CAF, RvaDrop }, { 0x2D6D, RvaScale }, { 0x2D82, RvaFlip },
                                        { 0x2FF4, RvaScale }, { 0x30B8, RvaDrop }, { 0x3105, RvaDrop } };

// Fields of the shipped CImage and of FreeImage's memory stream.
inline void*& Bits(void* image) { return enginepatch::At<void*>(image, 0x50); }
inline int WantedBpp(const void* image) { return enginepatch::At<int>(image, 0x5C); }         // 0: not chosen yet, it becomes 32
inline bool AlwaysPowerOfTwo(const void* image) { return enginepatch::At<bool>(image, 0x70); }
struct StreamData { bool owned; uint32_t size, end, at; const uint8_t* bytes; };

// ---- state ------------------------------------------------------------------------------------
using picturestore::Size;
using Bitmap = std::unique_ptr<void, void (*)(void*)>;

// One run of 2850, while it is on the stack.
struct Loading
{
    void* image;
    picturestore::Key key;
    bool hashed = false;
    void* finished32 = nullptr;                                            // a 32-bit bitmap the decode call returned
    void* full = nullptr;                                                  // from the store: scaled and flipped
    Size real = {};
    std::unique_ptr<picturestore::Picture> stored;
    uint64_t began = 0;                                                    // when decoding started
};

// The picture that 2850 made last, until 2DF0 has used it. Another load takes its place: a full picture dropped
// elsewhere (reading one colour drops it at once) is never seen again, and its address cannot come back unnoticed,
// because every new one comes through 2850.
struct Finished
{
    void* full;
    picturestore::Key key;
    Size real;
    std::unique_ptr<picturestore::Picture> stored;                         // else it was made and may be kept
    bool levelsRead = false;
    struct Level { Size size; Bitmap bitmap; };
    std::vector<Level> levels;                                             // stored: not asked for yet; made: done with
    Size lentSize = {};
    void* lent = nullptr;                                                  // made, and still in use by 2DF0, which owns it until then
};

struct Statistics
{
    std::atomic<uint64_t> stored, storedTicks, made, madeTicks, fastPng, kept;
};

inline unsigned char* g_module;
inline bool(*g_shippedLoad)(void* image);
inline enginepatch::Detour g_load;
inline enginepatch::CallPatch g_calls[CallCount];
inline picturestore::Store* g_store;                                       // a plain pointer: at process exit its thread is gone already
inline thread_local Loading* t_loading;
inline std::atomic<int> g_loadsRunning;
inline std::mutex g_finishedLock;
inline std::unique_ptr<Finished> g_finished;
inline Statistics g_statistics;

constexpr double WorthKeepingMs = 1.5;                                       // faster ones are not worth a file

template <class Function> Function* Shipped(size_t rva) { return reinterpret_cast<Function*>(g_module + rva); }
inline void Drop(void* bitmap) { Shipped<DropFn>(RvaDrop)(bitmap); }
inline uint32_t Ask(size_t rva, void* bitmap) { return Shipped<uint32_t(void*)>(rva)(bitmap); }
inline Size SizeOf(void* bitmap) { return { Ask(RvaWidth, bitmap), Ask(RvaHeight, bitmap) }; }
inline uint8_t* PixelsOf(void* bitmap) { return Shipped<uint8_t*(void*)>(RvaBits)(bitmap); }
inline bool Is32(void* bitmap) { return Ask(RvaBpp, bitmap) == 32 && Ask(RvaPitch, bitmap) == Ask(RvaWidth, bitmap) * 4; }

inline Bitmap NewBitmap(Size size, bool headerOnly = false)
{
    constexpr int StandardType = 1;
    return Bitmap(Shipped<AllocateFn>(AllocateSite.rva)(headerOnly, nullptr, 0, StandardType, static_cast<int>(size.width), static_cast<int>(size.height), 32,
                                                        0xFF0000, 0xFF00, 0xFF), Drop);
}

// ---- inside 2850 ------------------------------------------------------------------------------
inline uint32_t PowerOfTwo(uint32_t n)                                     // the next one, as 2850 rounds up
{
    uint32_t p = 1;
    while (p < n) p *= 2;
    return p;
}
inline bool KeepsItsSize(const void* image)
{
    const void* const hardware = enginepatch::At<const void*>(g_module, RvaHardwareConfig);
    return !AlwaysPowerOfTwo(image) && enginepatch::Method<bool(const void*)>(hardware, SlotAnySize)(hardware);
}
inline Size FullSize(const void* image, Size real)
{
    return KeepsItsSize(image) ? real : Size{ PowerOfTwo(real.width), PowerOfTwo(real.height) };
}

// Everything that shapes the pixels: the file, the size rule, the floating-point mode of the scaler and the build of the decoder.
inline bool MakeKey(const StreamData& file, const void* image, picturestore::Key& key)
{
    constexpr unsigned RoundingAndDenormals = 0xE040;
    struct
    {
        picturestore::Key file;
        uint32_t buildTime, buildCheckSum, keepsItsSize, floatingPoint;
    } inputs = { {}, BuildTime, BuildCheckSum, KeepsItsSize(image), _mm_getcsr() & RoundingAndDenormals };
    const auto hash = [](const void* bytes, size_t n, picturestore::Key& to) {
        return BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(const_cast<void*>(bytes)), static_cast<ULONG>(n), to.data(), static_cast<ULONG>(to.size())) == 0;
    };
    return hash(file.bytes, file.size, inputs.file) && hash(&inputs, sizeof inputs, key);
}

// The bitmap that stands for the decoded file: the finished one when it has the file's own size, else a header that
// has only this size, while the scaled picture waits for the call that asks for it.
inline void* FromStore(Loading& load)
{
    auto stored = g_store->Find(load.key);
    if (!stored) return nullptr;
    const Size real = stored->Real(), size = stored->Level(0);
    if (!(FullSize(load.image, real) == size)) return nullptr;
    Bitmap full = NewBitmap(size), header(nullptr, Drop);
    const bool scaled = !(real == size);
    if (scaled) header = NewBitmap(real, true);
    if (!full || (scaled && !header)) return nullptr;
    uint8_t* const pixels = PixelsOf(full.get());
    if (!stored->Read(0, 1, &pixels))
    {
        g_store->Discard(load.key);
        return nullptr;
    }
    load.full = full.release();
    load.stored = std::move(stored);
    load.finished32 = scaled ? header.release() : load.full;
    return load.finished32;
}

inline void* FastPng(const StreamData& file)
{
    pngfast::Info info;
    if (!pngfast::ReadInfo(file.bytes, file.size, info)) return nullptr;
    Bitmap bitmap = NewBitmap({ info.width, info.height });
    if (!bitmap || !pngfast::Decode(file.bytes, file.size, info, PixelsOf(bitmap.get()), size_t(info.width) * 4)) return nullptr;
    g_statistics.fastPng++;
    return bitmap.release();
}

inline void* Decode(int type, void* stream, int flags)
{
    Loading* const load = t_loading;
    if (load)
    {
        const StreamData& file = *enginepatch::At<const StreamData*>(stream, 0);
        load->began = imgresize::Ticks();
        load->hashed = MakeKey(file, load->image, load->key);
        if (load->hashed)
            if (void* const bitmap = FromStore(*load)) return bitmap;
        if (void* const bitmap = FastPng(file)) return load->finished32 = bitmap;
    }
    return Shipped<DecodeFn>(RvaDecode)(type, stream, flags);
}

inline void* To32(void* bitmap)
{
    Loading* const load = t_loading;
    if (load && load->finished32 == bitmap)
    {
        load->real = SizeOf(bitmap);
        return bitmap;
    }
    void* const converted = Shipped<To32Fn>(RvaTo32)(bitmap);
    if (load && converted) load->real = SizeOf(converted);
    return converted;
}

inline void DropDecoded(void* bitmap)                                      // To32 has passed it on as its result
{
    if (!t_loading || t_loading->finished32 != bitmap) Drop(bitmap);
}

inline void* ScaleFull(void* bitmap, uint32_t width, uint32_t height, int filter)
{
    return t_loading && t_loading->full ? t_loading->full : Shipped<ScaleFn>(RvaScale)(bitmap, width, height, filter);
}

inline int Flip(void* bitmap)
{
    return t_loading && t_loading->full ? 1 : Shipped<FlipFn>(RvaFlip)(bitmap);
}

inline double Milliseconds(uint64_t ticks)
{
    static const double perMillisecond = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return static_cast<double>(q.QuadPart) / 1000.0; }();
    return static_cast<double>(ticks) / perMillisecond;
}

// Remembers the finished picture for 2DF0 when there is something to gain there.
inline void Finish(Loading& load)
{
    const uint64_t ticks = imgresize::Ticks() - load.began;
    std::unique_ptr<Finished> finished;
    if (load.full)
    {
        g_statistics.stored++;
        g_statistics.storedTicks += ticks;
        finished = std::make_unique<Finished>(Finished{ load.full, load.key, load.real, std::move(load.stored) });
    }
    else if (void* const full = Bits(load.image); full && load.began)
    {
        g_statistics.made++;
        g_statistics.madeTicks += ticks;
        if (load.hashed && Milliseconds(ticks) >= WorthKeepingMs && g_store->Ready() && Is32(full))
            finished = std::make_unique<Finished>(Finished{ full, load.key, load.real, nullptr });
    }
    std::lock_guard lock(g_finishedLock);
    g_finished = std::move(finished);
}

inline bool LoadBits(void* image)
{
    if (Bits(image) || (WantedBpp(image) != 0 && WantedBpp(image) != 32)) return g_shippedLoad(image);
    Loading load = { image };
    struct Frame
    {
        Loading* const outer = t_loading;
        explicit Frame(Loading* load) { t_loading = load; g_loadsRunning++; }
        ~Frame() { t_loading = outer; g_loadsRunning--; }
    } frame(&load);
    const bool good = g_shippedLoad(image);
    if (good) Finish(load);
    return good;
}

// ---- inside 2DF0 ------------------------------------------------------------------------------
// All smaller sizes at once; without them, or without the wanted one, the shipped code scales the full picture.
inline void ReadLevels(Finished& picture)
{
    picture.levelsRead = true;
    const uint32_t count = picture.stored->LevelCount();
    if (count < 2) return;
    std::vector<Finished::Level> levels;
    std::vector<uint8_t*> pixels;
    for (uint32_t i = 1; i < count; i++)
    {
        const Size size = picture.stored->Level(i);
        levels.push_back({ size, NewBitmap(size) });
        if (!levels.back().bitmap) return;
        pixels.push_back(PixelsOf(levels.back().bitmap.get()));
    }
    if (picture.stored->Read(1, count, pixels.data())) picture.levels = std::move(levels); else g_store->Discard(picture.key);
}

inline void* ScaleLevel(void* full, uint32_t width, uint32_t height, int filter)
{
    const Size size = { width, height };
    {
        std::lock_guard lock(g_finishedLock);
        if (g_finished && g_finished->full == full && g_finished->stored)
        {
            const uint64_t began = imgresize::Ticks();
            if (!g_finished->levelsRead) ReadLevels(*g_finished);
            g_statistics.storedTicks += imgresize::Ticks() - began;
            for (Finished::Level& level : g_finished->levels)
                if (level.bitmap && level.size == size) return level.bitmap.release();
        }
    }
    const uint64_t began = imgresize::Ticks();
    void* const scaled = Shipped<ScaleFn>(RvaScale)(full, width, height, filter);
    g_statistics.madeTicks += imgresize::Ticks() - began;
    std::lock_guard lock(g_finishedLock);
    if (scaled && g_finished && g_finished->full == full && !g_finished->stored && Is32(scaled))
    {
        g_finished->lentSize = size;
        g_finished->lent = scaled;
    }
    return scaled;
}

inline void DropLevel(void* bitmap)
{
    Bitmap level(bitmap, Drop);
    std::lock_guard lock(g_finishedLock);
    if (g_finished && g_finished->lent == bitmap)                          // kept for the store
    {
        g_finished->levels.push_back({ g_finished->lentSize, std::move(level) });
        g_finished->lent = nullptr;
    }
}

inline void DropFull(void* bitmap)
{
    std::unique_ptr<Finished> finished;
    {
        std::lock_guard lock(g_finishedLock);
        if (g_finished && g_finished->full == bitmap) finished = std::move(g_finished);
    }
    Bitmap full(bitmap, Drop);
    if (!finished || finished->stored) return;
    picturestore::Record record = { finished->key, finished->real, {} };
    const auto add = [&record](Size size, Bitmap owner) {
        const uint8_t* const pixels = PixelsOf(owner.get());
        record.levels.push_back({ size, pixels, std::move(owner) });
    };
    const Size size = SizeOf(bitmap);
    add(size, std::move(full));
    for (Finished::Level& level : finished->levels) add(level.size, std::move(level.bitmap));
    if (g_store->Keep(std::move(record))) g_statistics.kept++;
}

// ---- installing -------------------------------------------------------------------------------
inline const char* Check(const unsigned char* module)
{
    if (!module) return "resources.dll not loaded";
    if (!imgresize::HasAvx2()) return "the processor has no AVX2";
    int registers[4];
    __cpuid(registers, 1);
    constexpr int Pclmul = 1 << 1;
    if (!(registers[2] & Pclmul)) return "the processor has no carry-less multiplication";
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + reinterpret_cast<const IMAGE_DOS_HEADER*>(module)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != BuildTime || nt->OptionalHeader.CheckSum != BuildCheckSum) return "resources.dll is not the known build";
    for (const enginepatch::FunctionSite& site : { LoadSite, RegenerateSite, AllocateSite })
        if (!enginepatch::MatchesBuild(module, site)) return "a function of resources.dll differs from the known build (or is already rewritten)";
    for (const CallSite& call : Calls)
        if (!enginepatch::CallsFunction(module, call.at, call.target)) return "a call in resources.dll goes elsewhere";
    return nullptr;
}

// Puts the shipped code back; the store finishes what it has. nullptr when every site was restored, else why not.
inline const char* Remove()
{
    const char* why = g_calls[CallDecode].Remove();
    // A load that runs now may hold a picture from the store and needs the other calls to the end.
    for (int waited = 0; g_loadsRunning && waited < 200; waited++) Sleep(10);
    if (g_loadsRunning) return "a picture was still being loaded; the calls stay and pass everything on";
    if (const char* const whyNot = g_load.Remove(); whyNot && !why) why = whyNot;
    for (enginepatch::CallPatch& call : g_calls)
        if (const char* const whyNot = call.Remove(); whyNot && !why) why = whyNot;
    std::lock_guard lock(g_finishedLock);
    g_finished = nullptr;
    return why;
}

// `folder`: where the store keeps its files, with a backslash at the end. nullptr when installed, else why not.
inline const char* Install(unsigned char* module, const std::wstring& folder, picturestore::Limits limits = {})
{
    if (const char* const why = Check(module)) return why;
    constexpr size_t StubSize = 16;
    static unsigned char* stubs;                                           // for the life of the process, like the detour's own
    if (!stubs) stubs = enginepatch::AllocateNear(module, CallCount * StubSize);
    if (!stubs) return "no memory near the module";
    // The engine unloads resources.dll when the game quits; the store's thread may still have bitmaps to free with its code then.
    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<const wchar_t*>(module), &pinned)) return "resources.dll could not be kept loaded";
    g_module = module;
    if (!g_store) g_store = new picturestore::Store(folder, limits);

    const void* const ours[CallCount] = { reinterpret_cast<const void*>(&Decode), reinterpret_cast<const void*>(&To32), reinterpret_cast<const void*>(&DropDecoded),
                                          reinterpret_cast<const void*>(&ScaleFull), reinterpret_cast<const void*>(&Flip), reinterpret_cast<const void*>(&ScaleLevel),
                                          reinterpret_cast<const void*>(&DropLevel), reinterpret_cast<const void*>(&DropFull) };
    const char* why = g_load.Install(module, LoadSite, LoadSiteMoved, &LoadBits, g_shippedLoad);
    for (size_t i = CallCount; !why && i-- > 0;)
        if (!g_calls[i].Write(module + Calls[i].at, stubs + i * StubSize, ours[i])) why = "a code page could not be unprotected";
    if (why) Remove();
    return why;
}
}
