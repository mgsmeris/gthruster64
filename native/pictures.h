// Picture files that become materials (Material("x.png"), AddonMaterial) without decoding them again on every visit.
//
// resources.dll makes such a material in one call, and the script has it when the call returns: 2850 reads the file,
// decodes it with FreeImage, turns it into 32-bit pixels, scales it to a power of two and flips it; 2DF0 fills the
// texture and scales the full picture again for every smaller size. A 1920x1080 picture costs 60 to 130 ms that way.
//
// The file is still read by the shipped code, from the same place, with the same errors. What follows depends only
// on its bytes, so the finished pixels are kept on disk (picturestore.h) under a hash of those bytes and of
// everything else that shapes the result. On the next visit they are read instead of made. A picture seen for the first
// time is decoded by pngfast.h or jpegfast.h and scaled while it is being decoded; its smaller sizes are made together
// (picturescale.h) while the full one is copied into the texture. All of this happens inside the same call and gives the
// same pixels; a file that cannot be decoded goes through the shipped code every time and fails the way it always does.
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
#include "jpegfast.h"
#include "picturescale.h"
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
constexpr enginepatch::FunctionSite DropSite = { 0xBDC0, 0x1EF, 0xD21065DDD7FDE803 };                 // FreeImage_Unload
constexpr enginepatch::FunctionSite WeightsSite = { 0x12E40, 0x3B2, 0x955F1DBB2DAB2337 }, TriangleSite = { 0xDBB0, 0x30, 0x046A1FC719E904C2 };
constexpr size_t LoadSiteMoved = 8;                                        // push rbp; push rdi; lea rbp, [rsp-4Fh]
constexpr size_t RegenerateSiteMoved = 5;                                  // mov [rsp+18h], r8
constexpr size_t RvaHardwareConfig = 0xDC680, SlotAnySize = 0xA0;          // whether textures need no power of two

// FreeImage. A bitmap is a pointer to a pointer; its rows start with the bottom one until 2850 flips it.
constexpr size_t RvaDecode = 0xC020, RvaTo32 = 0xCC80, RvaDrop = 0xBDC0, RvaScale = 0xDDF0, RvaFlip = 0xD960;
constexpr size_t RvaAllocateMemory = 0x8020, RvaTriangleFunctions = 0xA8168;
constexpr size_t RvaBits = 0xA920, RvaPitch = 0xB230, RvaWidth = 0xB370, RvaHeight = 0xAE50, RvaBpp = 0xA7F0;
using DecodeFn = void*(int type, void* stream, int flags);
using To32Fn = void*(void* bitmap);
using DropFn = void(void* bitmap);
using ScaleFn = void*(void* bitmap, uint32_t width, uint32_t height, int filter);
using FlipFn = int(void* bitmap);
using AllocateMemoryFn = void*(size_t size);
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
constexpr size_t HeaderProfile = 0x118;                                    // of a bitmap: the colour profile, freed with it
constexpr size_t SlotLevelCount = 0x88;                                    // IVTFTexture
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
    void* full = nullptr;                                                  // from the store or decoded here: scaled and flipped
    Size real = {};
    std::shared_ptr<picturestore::Picture> stored;
    uint64_t began = 0;                                                    // when decoding started
};

// The picture that 2850 made last, until 2DF0 has used it. Another load takes its place: a full picture dropped
// elsewhere (reading one colour drops it at once) is never seen again, and its address cannot come back unnoticed,
// because every new one comes through 2850.
struct Finished
{
    struct Level { Size size; Bitmap bitmap; };

    void* full;
    picturestore::Key key;
    Size real;
    std::shared_ptr<picturestore::Picture> stored;                         // else it was made
    bool keep;                                                             // made, and worth a place in the store
    bool levelsStarted = false;
    std::shared_ptr<sharedwork::Job> levelsJob;                            // fills `levels` and reads the full picture
    std::vector<Level> levels;                                             // not asked for yet
    std::vector<Level> used;                                               // made, and done with
    Size lentSize = {};
    void* lent = nullptr;                                                  // made, and still in use by 2DF0, which owns it until then

    Finished(void* bitmap, const Loading& load, bool worthKeeping) : full(bitmap), key(load.key), real(load.real), stored(load.stored), keep(worthKeeping) {}
    Finished(const Finished&) = delete;
    Finished& operator=(const Finished&) = delete;
    ~Finished() { FinishLevels(); }

    bool FinishLevels()                                                    // false when they could not be read
    {
        const std::shared_ptr<sharedwork::Job> job = std::move(levelsJob);
        return !job || job->Finish();
    }
};

struct Statistics
{
    std::atomic<uint64_t> stored, storedTicks, made, madeTicks, fastPng, fastJpeg, kept;
};

inline unsigned char* g_module;
inline bool(*g_shippedLoad)(void* image);
inline void(*g_shippedRegenerate)(void* image, void* texture, void* pixels);
inline enginepatch::Detour g_load, g_regenerate;
inline enginepatch::CallPatch g_calls[CallCount];
inline picturestore::Store* g_store;                                       // a plain pointer: at process exit its thread is gone already
inline thread_local Loading* t_loading;
inline std::atomic<int> g_callsRunning;                                     // of 2850 and 2DF0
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

inline Bitmap NewBitmap(Size size, bool headerOnly, void* pixels = nullptr)
{
    constexpr int StandardType = 1;
    return Bitmap(Shipped<AllocateFn>(AllocateSite.rva)(headerOnly, pixels, pixels ? size.width * 4 : 0, StandardType, static_cast<int>(size.width),
                                                        static_cast<int>(size.height), 32, 0xFF0000, 0xFF00, 0xFF), Drop);
}

// A bitmap whose pixels hold anything. FreeImage clears the ones it allocates, which for a large picture costs the calling
// thread several milliseconds; here the threads that fill the pixels touch them first. The pixels are memory of the
// module's own allocator in the place of a colour profile of no length, so the shipped code frees them with the bitmap.
inline Bitmap NewBitmap(Size size)
{
    void* const pixels = Shipped<AllocateMemoryFn>(RvaAllocateMemory)(size.Bytes());
    if (!pixels) return Bitmap(nullptr, Drop);
    Bitmap bitmap = NewBitmap(size, false, pixels);
    if (!bitmap) { Shipped<DropFn>(imgresize::RvaFree)(pixels); return bitmap; }
    enginepatch::At<void*>(*static_cast<void**>(bitmap.get()), HeaderProfile) = pixels;
    return bitmap;
}

inline picturescale::TriangleFilter Triangle() { return { g_module + RvaTriangleFunctions, 1.0 }; }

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

// A new full picture and the bitmap that stands for the decoded file: the full one when it has the file's own size, else
// a header that has only this size, while the scaled picture waits for the call that asks for it.
struct Target
{
    Bitmap full{ nullptr, Drop }, header{ nullptr, Drop };
    Size real, size;

    Target(const void* image, Size fileSize) : real(fileSize), size(FullSize(image, fileSize))
    {
        constexpr size_t MostBytes = 1u << 30;
        if (size.Bytes() > MostBytes) return;
        if (!(real == size) && !(header = NewBitmap(real, true))) return;
        full = NewBitmap(size);
    }
    explicit operator bool() const { return full != nullptr; }
    void* GiveTo(Loading& load)
    {
        load.full = full.release();
        return load.finished32 = header ? header.release() : load.full;
    }
};

inline void* FromStore(Loading& load)
{
    std::shared_ptr<picturestore::Picture> stored = g_store->Find(load.key);
    if (!stored) return nullptr;
    Target target(load.image, stored->Real());
    if (!target || !(target.size == stored->Level(0))) return nullptr;
    const auto reading = std::make_shared<picturestore::Reading>(stored, 0, 1, std::vector<uint8_t*>{ PixelsOf(target.full.get()) });
    sharedwork::Job::Start(reading, reading->UsefulHelpers() - 1);
    if (!reading->Finish())
    {
        g_store->Discard(load.key);
        return nullptr;
    }
    load.stored = std::move(stored);
    return target.GiveTo(load);
}

// Decodes a PNG or JPEG of the common kinds. `start(enlarger)` starts the decoder and may refuse.
template <class StartDecoder>
void* DecodeHere(Loading& load, Size real, const StartDecoder& start)
{
    Target target(load.image, real);
    if (!target) return nullptr;
    picturescale::TriangleFilter filter = Triangle();
    const auto enlarger = std::make_shared<picturescale::Enlarger>();
    if (!enlarger->Prepare(g_module, filter, real, target.size, PixelsOf(target.full.get()))) return nullptr;
    const std::shared_ptr<sharedwork::Job> decoder = start(enlarger);
    return decoder && decoder->Finish() ? target.GiveTo(load) : nullptr;
}

inline void* FastPng(Loading& load, const StreamData& file)
{
    pngfast::Info info;
    if (!pngfast::ReadInfo(file.bytes, file.size, info)) return nullptr;
    void* const bitmap = DecodeHere(load, { info.width, info.height }, [&](const auto& enlarger) { return pngfast::Start(file.bytes, file.size, info, enlarger); });
    if (bitmap) g_statistics.fastPng++;
    return bitmap;
}

inline void* FastJpeg(Loading& load, const StreamData& file)
{
    auto parsed = std::make_unique<jpegfast::File>();
    if (!parsed->Read(file.bytes, file.size)) return nullptr;
    void* const bitmap = DecodeHere(load, { parsed->info.width, parsed->info.height }, [&](const auto& enlarger) { return jpegfast::Start(std::move(parsed), enlarger); });
    if (bitmap) g_statistics.fastJpeg++;
    return bitmap;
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
        if (void* const bitmap = FastPng(*load, file)) return bitmap;
        if (void* const bitmap = FastJpeg(*load, file)) return bitmap;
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
    if (void* const full = Bits(load.image); full && load.began)
    {
        (load.stored ? g_statistics.stored : g_statistics.made)++;
        (load.stored ? g_statistics.storedTicks : g_statistics.madeTicks) += ticks;
        const bool keep = !load.stored && load.hashed && Milliseconds(ticks) >= WorthKeepingMs && g_store->Ready();
        if (Is32(full)) finished = std::make_unique<Finished>(full, load, keep);
    }
    {
        std::lock_guard lock(g_finishedLock);
        std::swap(g_finished, finished);
    }
}

struct RunningCall
{
    RunningCall() { g_callsRunning++; }
    ~RunningCall() { g_callsRunning--; }
};

inline bool LoadBits(void* image)
{
    if (Bits(image) || (WantedBpp(image) != 0 && WantedBpp(image) != 32)) return g_shippedLoad(image);
    Loading load = { image };
    struct Frame
    {
        const RunningCall running;
        Loading* const outer = t_loading;
        explicit Frame(Loading* load) { t_loading = load; }
        ~Frame() { t_loading = outer; }
    } frame(&load);
    const bool good = g_shippedLoad(image);
    if (good) Finish(load);
    return good;
}

// ---- inside 2DF0 ------------------------------------------------------------------------------
// Starts on all smaller sizes at once; a size that is not among them in the end is scaled by the shipped code.
// `count`: levels of the texture, the full one among them.
inline void StartLevels(Finished& picture, uint32_t count)
{
    if (picture.levelsStarted) return;
    picture.levelsStarted = true;
    std::vector<Finished::Level> levels;
    const auto add = [&levels](Size size) {
        levels.push_back({ size, NewBitmap(size) });
        return levels.back().bitmap ? PixelsOf(levels.back().bitmap.get()) : nullptr;
    };
    if (picture.stored)
    {
        const uint32_t end = (std::min)(count, picture.stored->LevelCount());
        if (end < 2) return;
        std::vector<uint8_t*> pixels;
        for (uint32_t i = 1; i < end; i++)
        {
            pixels.push_back(add(picture.stored->Level(i)));
            if (!pixels.back()) return;
        }
        const auto reading = std::make_shared<picturestore::Reading>(picture.stored, 1, end, std::move(pixels));
        sharedwork::Job::Start(reading, reading->UsefulHelpers());
        picture.levelsJob = reading;
    }
    else
    {
        const Size full = SizeOf(picture.full);
        std::vector<picturescale::SmallerSizes::Level> wanted;
        for (Size size = full; size.width * size.height > 1 && wanted.size() + 1 < count;)
        {
            size = { (std::max)(1u, size.width / 2), (std::max)(1u, size.height / 2) };
            wanted.push_back({ size, add(size) });
            if (!wanted.back().pixels) return;
        }
        if (wanted.empty()) return;
        picturescale::TriangleFilter filter = Triangle();
        const auto scaling = picturescale::SmallerSizes::Make(g_module, filter, PixelsOf(picture.full), full, wanted);
        if (!scaling) return;
        sharedwork::Job::Start(scaling, scaling->UsefulHelpers());
        picture.levelsJob = scaling;
    }
    picture.levels = std::move(levels);
}

inline void Regenerate(void* image, void* texture, void* pixels)
{
    const RunningCall running;
    if (void* const full = Bits(image); full && pixels)
    {
        std::lock_guard lock(g_finishedLock);
        // the full picture is copied into the texture while other threads make the smaller ones
        if (g_finished && g_finished->full == full) StartLevels(*g_finished, static_cast<uint32_t>(enginepatch::Method<int(void*)>(pixels, SlotLevelCount)(pixels)));
    }
    g_shippedRegenerate(image, texture, pixels);
}

inline void* ScaleLevel(void* full, uint32_t width, uint32_t height, int filter)
{
    const Size size = { width, height };
    const uint64_t began = imgresize::Ticks();
    std::lock_guard lock(g_finishedLock);
    Finished* const picture = g_finished && g_finished->full == full ? g_finished.get() : nullptr;
    std::atomic<uint64_t>& ticks = picture && picture->stored ? g_statistics.storedTicks : g_statistics.madeTicks;
    void* scaled = nullptr;
    if (picture)
    {
        StartLevels(*picture, picturestore::MaxLevels);
        if (!picture->FinishLevels())
        {
            picture->levels.clear();
            g_store->Discard(picture->key);
        }
        for (Finished::Level& level : picture->levels)
            if (level.bitmap && level.size == size) { scaled = level.bitmap.release(); break; }
    }
    if (!scaled) scaled = Shipped<ScaleFn>(RvaScale)(full, width, height, filter);
    ticks += imgresize::Ticks() - began;
    if (scaled && picture && picture->keep && Is32(scaled))
    {
        picture->lentSize = size;
        picture->lent = scaled;
    }
    return scaled;
}

inline void DropLevel(void* bitmap)
{
    Bitmap level(bitmap, Drop);
    std::lock_guard lock(g_finishedLock);
    if (g_finished && g_finished->lent == bitmap)                          // kept for the store
    {
        g_finished->used.push_back({ g_finished->lentSize, std::move(level) });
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
    if (finished) finished->FinishLevels();
    if (!finished || !finished->keep) return;
    picturestore::Record record = { finished->key, finished->real, {} };
    const auto add = [&record](Size size, Bitmap owner) {
        const uint8_t* const pixels = PixelsOf(owner.get());
        record.levels.push_back({ size, pixels, std::move(owner) });
    };
    const Size size = SizeOf(bitmap);
    add(size, std::move(full));
    for (Finished::Level& level : finished->used) add(level.size, std::move(level.bitmap));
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
    for (const enginepatch::FunctionSite& site : { LoadSite, RegenerateSite, AllocateSite, DropSite, WeightsSite, TriangleSite })
        if (!enginepatch::MatchesBuild(module, site)) return "a function of resources.dll differs from the known build (or is already rewritten)";
    for (const CallSite& call : Calls)
        if (!enginepatch::CallsFunction(module, call.at, call.target)) return "a call in resources.dll goes elsewhere";
    return nullptr;
}

// Puts the shipped code back; the store finishes what it has. nullptr when every site was restored, else why not.
inline const char* Remove()
{
    const char* why = g_calls[CallDecode].Remove();
    // A call that runs now may hold a picture made here and needs the other calls to the end.
    for (int waited = 0; g_callsRunning && waited < 200; waited++) Sleep(10);
    if (g_callsRunning) return "a picture was still being loaded; the calls stay and pass everything on";
    for (enginepatch::Detour* detour : { &g_load, &g_regenerate })
        if (const char* const whyNot = detour->Remove(); whyNot && !why) why = whyNot;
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
    if (!why) why = g_regenerate.Install(module, RegenerateSite, RegenerateSiteMoved, &Regenerate, g_shippedRegenerate);
    for (size_t i = CallCount; !why && i-- > 0;)
        if (!g_calls[i].Write(module + Calls[i].at, stubs + i * StubSize, ours[i])) why = "a code page could not be unprotected";
    if (why) Remove();
    return why;
}
}
