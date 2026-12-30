// The pixels of characters Windows has drawn are kept, so that surface.CreateFont does not have the whole screen's text drawn again
// (vgui_font_cache), and fonts that Windows draws the same in any order are drawn before the game shows them (vgui_font_ahead).
//
// The client follows every surface.CreateFont with a call that empties vguimatsurface.dll's whole glyph cache (17210, DA70), also
// when the font is new or defined as before. The next frame has every character on the screen drawn by Windows again, through 98E60,
// in freezes of 70 to 88 ms. The fonts themselves live on: the font manager gives an equal definition the same font object (97320).
// So 98E60 is answered with the pixels it gave for the same font object, character and size before.
//
// The cache is still emptied, and its pages, texture numbers, coordinates and uploads are the game's own. Keeping the glyphs in the
// cache instead would save the uploads too, but it can be told apart: the numbers surface.GetTextureID returns come from the same
// list as the pages', and a font that the scheme loader redefines keeps its old characters only if they were drawn since the last
// emptying.
//
// The pixels belong to a font's device context, which keeps the same font for as long as it exists. They are dropped
// - when the context is deleted: Windows uses the handle's number again;
// - when the game added a font file. Windows then picks the face behind an existing font handle again: a handle made for "Roboto" at
//   weight 700 draws the thickened regular face until Roboto-Bold.ttf is added, and the real bold face from then on. Two functions
//   add font files, both reached through a virtual table only: vguimatsurface.dll 10F90 and vgui2.dll 12310.
//
// Drawn ahead. The first text in a font costs one drawing by Windows per character, in the frame that shows it. So when 987E0 has
// made a font object, a thread of our own makes the font a second time, from the LOGFONT of the game's handle and in a device
// context of the same kind, and has the game's own 98E60 draw the likely characters with it, each into a picture of the size DF00
// asks for: ASCII, and the characters above it that the game has shown, as far as the font has glyphs for them. The game thread
// finds them in 98E60; what is not there it draws itself as before. Neither waits for the other's drawing: they share a lock only
// to hand a picture over. Windows lets one thread at a time draw with a face, so the thread keeps out of Windows for a moment
// after every character the game thread had to draw itself.
//
// Only a font whose face has no hinting programs in its glyphs is drawn ahead. With programs, what Windows draws can depend on what
// it did with the face before. Measured with the calls 987E0 and 98E60 make, in a script outside this tree: Verdana at 57 high
// draws another '8', '$' and cent sign once the yen sign was drawn. The first ones come back when another size of Verdana is made
// or used, when a width is asked of Windows for the first time, and when the font's file is read through a second device context
// after Windows has forgotten the font there; 38 of 171 sizes and weights of Verdana and 40 of 171 of Trebuchet MS have characters
// like that. A second thread would change what the game's own drawings give, and its pictures would be those of its own order.
// Without glyph programs a glyph's pixels follow from its outline and the size alone: 30 such faces drew 290 characters each the
// same before, after and during another thread's drawing of them, in any order.
//
// So the other thread is never told of a font of a hinted face, and Windows is asked nothing about a font before the game has
// drawn with it. A face is judged right after the first character that Windows draws for the game with a font of it, through that
// font's own device context, which Windows has just used: reading the font's file there changed none of Verdana's drawings. The
// verdict holds for every font that asks Windows for the same thing but for the height, until the game adds a font file: the
// height does not decide which file Windows picks for a TrueType font (1968 names, weights, italics and character sets, with and
// without antialiasing, at 92 heights each). The other thread still compares the file behind its copy with the judged one before
// it draws. The first font of a face is therefore drawn ahead only from its second character on. A copy takes no place of its own
// among the fonts Windows remembers, so hinted faces are forgotten when they would be without it: 200 copies of fonts that were
// alive pushed Verdana out no sooner, where 48 fonts Windows had not seen did.
//
// For the same reason the kept pixels of a hinted face are those of a character's first drawing, where the game, drawing it again
// after it emptied its cache, could get the other variant.
//
// Not done: fetching a new font's ASCII widths with one call of GetCharABCWidthsW instead of one call each (2.8 against 0.1 ms per
// font). The widths are the same, but a width asked for the first time also brings a hinted face back to its first variants, and
// with the widths fetched before, an '8' first drawn after the yen sign is the other one (Verdana, 57 high).
#pragma once
#include "engine/patch.h"

#include <xmmintrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "gdi32.lib")

namespace fontcache
{
using namespace enginepatch;

// The pixels of drawn characters, RGBA. Two generations bound the memory: when the young one is full it becomes the old one and the
// old one goes; what is asked for moves to the young one.
class PixelStore
{
public:
    static constexpr size_t MaxGenerationBytes = 16 * 1024 * 1024;

    // nullptr: not kept.
    const std::vector<std::byte>* Find(HDC context, uint64_t character)
    {
        if (const auto* pixels = young_.Find(context, character)) return pixels;
        std::vector<std::byte>* const old = old_.Find(context, character);
        return old ? &Keep(context, character, std::move(*old)) : nullptr;
    }

    const std::vector<std::byte>& Keep(HDC context, uint64_t character, std::vector<std::byte> pixels)
    {
        if (young_.bytes + pixels.size() > MaxGenerationBytes) old_ = std::exchange(young_, {});
        young_.bytes += pixels.size();
        return young_.fonts[context][character] = std::move(pixels);
    }

    void DropFont(HDC context)
    {
        young_.fonts.erase(context);
        old_.fonts.erase(context);
    }

    void DropAll()
    {
        young_ = {};
        old_ = {};
    }

    size_t Bytes() const { return young_.bytes + old_.bytes; }

private:
    struct Generation
    {
        std::unordered_map<HDC, std::unordered_map<uint64_t, std::vector<std::byte>>> fonts;
        size_t bytes = 0;   // put in since it began; what was dropped since still counts

        std::vector<std::byte>* Find(HDC context, uint64_t character)
        {
            const auto font = fonts.find(context);
            if (font == fonts.end()) return nullptr;
            const auto found = font->second.find(character);
            return found == font->second.end() || found->second.empty() ? nullptr : &found->second;
        }
    };
    Generation young_, old_;
};

// ---- The game's functions and what they work on -------------------------------------------------------------------------

using CreateFn = bool (*)(char* font, const char* name, int tall, int weight, int blur, int scanlines, int flags);
using DrawFn = void (*)(const char* font, wchar_t character, int wide, int tall, std::byte* rgba);
using DeleteDcFn = decltype(&DeleteDC);
using AddFontFileFn = bool (*)(void* owner, const char* fontName, const char* file);
inline CreateFn g_create;
inline DrawFn g_draw;
inline DeleteDcFn g_deleteDc;
inline AddFontFileFn g_surfaceAddFile, g_localizeAddFile;

struct Report
{
    std::atomic<uint64_t> drawn, repeated;         // characters Windows drew for the game thread, and answered with kept pixels
    std::atomic<size_t> bytes;                     // of kept pixels
    std::atomic<uint64_t> ahead, taken;            // characters drawn ahead, and those of them the game thread asked for
    std::atomic<size_t> aheadBytes;                // of pictures drawn ahead that wait to be asked for
    std::atomic<uint64_t> fontsAhead, fontsLeft;   // fonts given to the other thread, and fonts of hinted faces, left to the game thread
};
inline Report g_report;

// The font object (68h bytes) as 987E0 fills it: the handles, then from the name on the sizes, flags and effects. The last four of
// those bytes hold the height with shadow and outline, the widest character, the ascent, and one bit for each effect.
constexpr size_t FontVirtuals = 0x00, FontHandle = 0x08, FontContext = 0x10, FontBitmap = 0x18, FontObjectSize = 0x68;
constexpr size_t FontFields = 0x28, FontFieldsEnd = 0x40;
constexpr size_t FontBlur = 0x32, FontBitmapWide = 0x34, FontBitmapTall = 0x36, FontUnderlined = 0x38, FontBits = 0x3C;
constexpr uint32_t FontHeightBits = 0xFF, FontShadowBit = 1u << 24, FontOutlineBit = 1u << 25, FontAntialiasBit = 1u << 26;
constexpr size_t WidthsSlot = 4, VirtualCount = 5;   // GetCharABCWidths (98B20), the one virtual 98E60 calls

constexpr int LargestSide = 256;   // of a glyph cache page

// A picture is asked for by its size and character.
constexpr uint64_t PictureKey(int wide, int tall, wchar_t character)
{
    return static_cast<uint64_t>(wide) << 32 | static_cast<uint64_t>(tall) << 16 | character;
}

// An empty picture is a space, or Windows was out of memory for the moment.
inline bool IsBlank(const std::vector<std::byte>& pixels)
{
    return pixels[0] == std::byte{} && !memcmp(pixels.data(), pixels.data() + 1, pixels.size() - 1);
}

// ---- Fonts that Windows draws the same in any order ---------------------------------------------------------------------

inline uint16_t BigEndian16(const std::byte* at)
{
    return static_cast<uint16_t>(std::to_integer<unsigned>(at[0]) << 8 | std::to_integer<unsigned>(at[1]));
}
inline uint32_t BigEndian32(const std::byte* at) { return static_cast<uint32_t>(BigEndian16(at)) << 16 | BigEndian16(at + 2); }

inline DWORD TableName(const char (&tag)[5])
{
    DWORD name;
    memcpy(&name, tag, sizeof name);
    return name;
}

// A table of the font file behind the font selected into the context. Empty: it has none, or one larger than `most`.
inline std::vector<std::byte> FontTable(HDC context, const char (&tag)[5], size_t most)
{
    const DWORD size = GetFontData(context, TableName(tag), 0, nullptr, 0);
    if (size == GDI_ERROR || size > most) return {};
    std::vector<std::byte> table(size);
    if (GetFontData(context, TableName(tag), 0, table.data(), size) != size) table.clear();
    return table;
}

// One glyph of the 'glyf' table: ten bytes of header, then for a simple glyph the last point of each contour and the length of its
// program, for a composite one its components and, where one of them says so, the length of the program after the last.
inline bool GlyphHasNoProgram(const std::byte* glyph, size_t size)
{
    constexpr size_t Header = 10, ComponentHead = 4;
    constexpr unsigned WordArguments = 0x1, OneScale = 0x8, MoreComponents = 0x20, TwoScales = 0x40, Matrix = 0x80, Program = 0x100;
    if (size < Header) return false;
    const int contours = static_cast<int16_t>(BigEndian16(glyph));
    size_t at = Header;
    bool programLengthFollows = contours >= 0;
    if (contours >= 0) at += static_cast<size_t>(contours) * 2;
    else
    {
        unsigned flags;
        do
        {
            if (at + ComponentHead > size) return false;
            flags = BigEndian16(glyph + at);
            at += ComponentHead + (flags & WordArguments ? 4 : 2) + (flags & OneScale ? 2 : flags & TwoScales ? 4 : flags & Matrix ? 8 : 0);
            programLengthFollows |= (flags & Program) != 0;
        } while (flags & MoreComponents);
    }
    if (!programLengthFollows) return true;
    return at + 2 <= size && BigEndian16(glyph + at) == 0;
}

constexpr DWORD HeadSize = 54;   // of the 'head' table

// True when the font selected into the context is a TrueType face of which no glyph has a hinting program: then nothing a glyph's
// drawing leaves behind can reach another's. False for everything that does not read as such a face: a collection, whose faces
// share tables; PostScript outlines; tables that are cut short, or larger than a face for text or icons has them.
inline bool HasNoGlyphPrograms(HDC context)
{
    constexpr size_t MostGlyphBytes = 1024 * 1024, HeadLongOffsets = 50, MaxpSize = 32, MaxpGlyphs = 4;
    if (GetFontData(context, TableName("ttcf"), 0, nullptr, 0) != GDI_ERROR) return false;
    const std::vector<std::byte> head = FontTable(context, "head", HeadSize), maxp = FontTable(context, "maxp", MaxpSize);
    const std::vector<std::byte> offsets = FontTable(context, "loca", MostGlyphBytes), glyphs = FontTable(context, "glyf", MostGlyphBytes);
    if (head.size() < HeadSize || maxp.size() < MaxpGlyphs + 2 || glyphs.empty()) return false;

    const size_t count = BigEndian16(maxp.data() + MaxpGlyphs);
    const unsigned longOffsets = BigEndian16(head.data() + HeadLongOffsets);
    const size_t entry = longOffsets ? 4 : 2;
    if (longOffsets > 1 || offsets.size() < (count + 1) * entry) return false;
    const auto offsetOf = [&](size_t glyph) -> size_t
    {
        const std::byte* at = offsets.data() + glyph * entry;
        return longOffsets ? BigEndian32(at) : size_t{ BigEndian16(at) } * 2;
    };
    for (size_t glyph = 0; glyph < count; glyph++)
    {
        const size_t begin = offsetOf(glyph), end = offsetOf(glyph + 1);
        if (begin == end) continue;   // no outline
        if (begin > end || end > glyphs.size() || !GlyphHasNoProgram(glyphs.data() + begin, end - begin)) return false;
    }
    return true;
}

// What tells the file behind the font selected into the context from another, without reading it whole: its 'head' table, which
// holds the file's check sum and dates, and the size of its glyph table. All zero: the font has no such file.
using FontFile = std::array<std::byte, HeadSize + sizeof(DWORD)>;
inline FontFile FontFileOf(HDC context)
{
    FontFile file{};
    const DWORD glyphBytes = GetFontData(context, TableName("glyf"), 0, nullptr, 0);
    if (GetFontData(context, TableName("head"), 0, file.data(), HeadSize) != HeadSize) return {};
    memcpy(file.data() + HeadSize, &glyphBytes, sizeof glyphBytes);
    return file;
}

// A font as the game asked Windows for it, but for its height.
using FontAsked = std::array<std::byte, sizeof(LOGFONTA)>;
inline FontAsked AskedOf(LOGFONTA definition)
{
    definition.lfHeight = 0;
    FontAsked asked;
    memcpy(asked.data(), &definition, sizeof definition);
    return asked;
}

// ---- Characters drawn ahead ------------------------------------------------------------------------------------------

// The width DF00 gives a character's picture (E5BA) when the font's width cache holds the character, as it does whenever text is
// drawn: both callers of the glyph cache ask for the width first (13357, 14147). 98B20 puts Windows' widths there with room for the
// outline, the blur and the shadow, in 8, 16 and 8 bits (98D1F), and an underlined font's picture also spans the space on both sides.
inline int PictureWide(const ABC& windows, int blur, bool outline, bool shadow, bool underlined)
{
    const int room = (outline ? 1 : 0) + blur;
    const auto before = static_cast<int8_t>(windows.abcA - room);
    const auto body = static_cast<int16_t>(static_cast<int>(windows.abcB) + 2 + room * 2 + (shadow ? 1 : 0));
    const auto after = static_cast<int8_t>(windows.abcC - 2 - (shadow ? 1 : 0) - room);
    return (std::max)(1, static_cast<int>(body)) + (underlined ? before + after : 0);
}

// A font of the game's, by what made it: enough to make it a second time.
struct FontMade
{
    HDC context;                                                // the game's: its pictures are asked for by it
    LOGFONTA definition;                                        // of the game's font handle
    std::array<std::byte, FontFieldsEnd - FontFields> fields;   // of the game's font object
    unsigned floatControl;                                      // of the game thread: the blur rounds as it does there
    FontFile file;                                              // behind the font that its face was judged by
};

struct Picture
{
    uint64_t key;
    std::vector<std::byte> pixels;   // empty: none
};

// A font of the game's made a second time: a device context, bitmap and font handle of its own, and an object laid out like the
// game's for 98E60 to draw with. The one virtual 98E60 calls asks the font's width cache, which in the game holds the character by
// then; here Windows was asked for the widths just before, as 98B20 asks it.
class FontCopy
{
public:
    explicit FontCopy(const FontMade& font)
    {
        memcpy(object_ + FontFields, font.fields.data(), font.fields.size());
        BITMAPINFO bitmap{};
        bitmap.bmiHeader = { sizeof bitmap.bmiHeader, Field<uint16_t>(FontBitmapWide), -static_cast<LONG>(Field<uint16_t>(FontBitmapTall)), 1, 32, BI_RGB };
        void* bits;
        context_ = CreateCompatibleDC(nullptr);
        font_ = CreateFontIndirectA(&font.definition);
        bitmap_ = CreateDIBSection(context_, &bitmap, DIB_RGB_COLORS, &bits, nullptr, 0);
        // As 987E0 leaves the game's context.
        SetMapMode(context_, MM_TEXT);
        SetTextAlign(context_, TA_UPDATECP);
        SelectObject(context_, font_);
        SelectObject(context_, bitmap_);

        virtuals_[WidthsSlot] = reinterpret_cast<void*>(&WidthsAreCached);
        void* const virtuals = virtuals_;
        memcpy(object_ + FontVirtuals, &virtuals, sizeof virtuals);
        memcpy(object_ + FontHandle, &font_, sizeof font_);
        memcpy(object_ + FontContext, &context_, sizeof context_);
    }

    ~FontCopy()
    {
        DeleteDC(context_);
        DeleteObject(bitmap_);
        DeleteObject(font_);
    }

    FontCopy(const FontCopy&) = delete;
    FontCopy& operator=(const FontCopy&) = delete;

    // False: Windows did not make all of it, and nothing is drawn with it.
    bool Made() const { return context_ && font_ && bitmap_; }
    HDC Context() const { return context_; }

    // Those of the characters that the font has a glyph for. The game shows the others in "Tahoma": surface.CreateFont gives a font
    // only the characters Windows lists for it (982A0).
    std::vector<wchar_t> Covered(const std::vector<wchar_t>& characters) const
    {
        constexpr WORD NoGlyph = 0xFFFF;
        std::vector<WORD> glyphs(characters.size());
        if (GetGlyphIndicesW(context_, characters.data(), static_cast<int>(characters.size()), glyphs.data(), GGI_MARK_NONEXISTING_GLYPHS) == GDI_ERROR) return {};
        std::vector<wchar_t> covered;
        for (size_t i = 0; i < characters.size(); i++)
            if (glyphs[i] != NoGlyph) covered.push_back(characters[i]);
        return covered;
    }

    // The picture the game will ask for, or none: Windows has no widths or no pixels for the character, or the picture is larger
    // than those that are kept.
    Picture Draw(wchar_t character) const
    {
        static constexpr MAT2 Unchanged = { { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
        const uint32_t bits = Field<uint32_t>(FontBits);
        ABC widths;
        GLYPHMETRICS glyph;
        if (!GetCharABCWidthsW(context_, character, character, &widths)) return {};
        // 98E60 goes on with what its stack happens to hold when Windows refuses the character, so Windows is asked here first.
        const DWORD glyphBytes = GetGlyphOutlineW(context_, character, bits & FontAntialiasBit ? GGO_GRAY8_BITMAP : GGO_BITMAP, &glyph, 0, nullptr, &Unchanged);
        if (glyphBytes == 0 || glyphBytes == GDI_ERROR) return {};

        const int wide = PictureWide(widths, Field<uint16_t>(FontBlur), (bits & FontOutlineBit) != 0, (bits & FontShadowBit) != 0, Field<uint8_t>(FontUnderlined) != 0);
        const int tall = (std::max)(1, static_cast<int>(bits & FontHeightBits));
        if (wide < 1 || wide > LargestSide) return {};
        Picture picture{ PictureKey(wide, tall, character), std::vector<std::byte>(static_cast<size_t>(wide) * static_cast<size_t>(tall) * 4) };
        g_draw(reinterpret_cast<const char*>(object_), character, wide, tall, picture.pixels.data());
        if (IsBlank(picture.pixels)) picture.pixels.clear();
        return picture;
    }

private:
    static void WidthsAreCached(char*, int, int* before, int* body, int* after) { *before = *body = *after = 0; }

    template <class T>
    T Field(size_t offset) const
    {
        T value;
        memcpy(&value, object_ + offset, sizeof value);
        return value;
    }

    HDC context_ = nullptr;
    HFONT font_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    void* virtuals_[VirtualCount]{};
    alignas(void*) std::byte object_[FontObjectSize]{};
};

// The thread that draws ahead, the fonts that wait for it and what it has drawn. A font is drawn in the order it was given; its
// pictures stay until the game thread asks for them, its device context is deleted or the game adds a font file. When they are over
// their bound, those of the font that was drawn or asked for longest ago go.
class DrawAhead
{
public:
    static constexpr size_t MaxBytes = 32 * 1024 * 1024;
    static constexpr ULONGLONG QuietMs = 50;    // after the game thread had Windows draw a character
    static constexpr size_t MaxShownAhead = 128;

    ~DrawAhead()
    {
        {
            const std::lock_guard held(lock_);
            stop_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }

    // Game thread: 987E0 has made this font object. A font without its bitmap is left alone: Windows would draw for it into
    // another kind of surface than for a copy that has one.
    void Made(const char* font)
    {
        FontMade made{};
        HFONT handle;
        HBITMAP bitmap;
        memcpy(&made.context, font + FontContext, sizeof made.context);
        memcpy(&handle, font + FontHandle, sizeof handle);
        memcpy(&bitmap, font + FontBitmap, sizeof bitmap);
        if (!bitmap || GetObjectA(handle, sizeof made.definition, &made.definition) != static_cast<int>(sizeof made.definition)) return;
        memcpy(made.fields.data(), font + FontFields, made.fields.size());
        made.floatControl = _mm_getcsr();

        const auto face = faces_.find(AskedOf(made.definition));
        if (face == faces_.end()) unjudged_.insert_or_assign(made.context, made);
        else Decide(made, face->second, false);
    }

    // Game thread: Windows has just drawn a character for the game with the font of this context. If the font's face is not judged
    // yet, it is here, where reading the file through the context sets nothing up in Windows. A file's glyphs are read once: the
    // same file is behind many fonts. The fonts of the face that wait for the verdict go with it, behind this one, which is on the
    // screen.
    void GameThreadDrew(HDC context)
    {
        gameDrew_.store(GetTickCount64(), std::memory_order_relaxed);
        const auto shown = unjudged_.find(context);
        if (shown == unjudged_.end()) return;

        const FontAsked asked = AskedOf(shown->second.definition);
        const FontFile file = FontFileOf(context);
        auto read = files_.find(file);
        if (read == files_.end()) read = files_.emplace(file, HasNoGlyphPrograms(context)).first;
        const Face face{ read->second, file };
        faces_.emplace(asked, face);
        Decide(shown->second, face, true);
        unjudged_.erase(shown);
        for (auto font = unjudged_.begin(); font != unjudged_.end();)
        {
            if (AskedOf(font->second.definition) != asked)
            {
                ++font;
                continue;
            }
            Decide(font->second, face, false);
            font = unjudged_.erase(font);
        }
    }

    // Game thread: the font's device context is being deleted. At the end of the process the thread is gone, perhaps with the lock.
    void Gone(HDC context)
    {
        if (processEnding_()) return;
        unjudged_.erase(context);
        const std::lock_guard held(lock_);
        std::erase_if(waiting_, [context](const FontMade& font) { return font.context == context; });
        if (drawing_ == context) drawing_ = nullptr;
        if (const auto font = fonts_.find(context); font != fonts_.end()) Drop(font);
    }

    // Game thread: the game added a font file, and Windows may pick another file for a font from here on. Every verdict and every
    // font made before go: a font is drawn ahead only if no file came between its making and the drawing.
    void FontFilesChanged()
    {
        faces_.clear();
        unjudged_.clear();
        const std::lock_guard held(lock_);
        waiting_.clear();
        drawing_ = nullptr;
        fonts_.clear();
        SetBytes(0);
    }

    // Game thread: the picture, handed over, or an empty one. The character counts as shown from here on.
    std::vector<std::byte> Take(HDC context, uint64_t key, wchar_t character)
    {
        if (character > LastAscii) shown_[character / CharactersPerWord].fetch_or(1ull << (character % CharactersPerWord), std::memory_order_relaxed);
        const std::lock_guard held(lock_);
        const auto font = fonts_.find(context);
        if (font == fonts_.end()) return {};
        const auto found = font->second.pictures.find(key);
        if (found == font->second.pictures.end()) return {};
        std::vector<std::byte> pixels = std::move(found->second);
        font->second.pictures.erase(found);
        font->second.bytes -= pixels.size();
        font->second.used = ++uses_;
        SetBytes(bytes_ - pixels.size());
        return pixels;
    }

    // Any thread: no font waits and none is being drawn. The offline test waits for this.
    bool Idle()
    {
        const std::lock_guard held(lock_);
        return waiting_.empty() && !busy_;
    }

private:
    static constexpr wchar_t LastAscii = L'~';
    static constexpr size_t CharactersPerWord = 64, CharacterCount = 0x10000;

    struct Face
    {
        bool sameInAnyOrder;
        FontFile file;
    };

    struct Pictures
    {
        std::unordered_map<uint64_t, std::vector<std::byte>> pictures;
        size_t bytes = 0;
        uint64_t used = 0;   // when the font was first drawn or last asked for, counted in uses_
    };
    using Fonts = std::unordered_map<HDC, Pictures>;

    using ProcessEndingFn = BOOLEAN (NTAPI*)();
    static ProcessEndingFn FindProcessEnding()
    {
        return reinterpret_cast<ProcessEndingFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress"));
    }

    // Game thread: the font's face is judged. A font that is on the screen is drawn before those that only wait to be shown.
    void Decide(FontMade font, const Face& face, bool onScreen)
    {
        (face.sameInAnyOrder ? g_report.fontsAhead : g_report.fontsLeft).fetch_add(1, std::memory_order_relaxed);
        if (!face.sameInAnyOrder) return;
        font.file = face.file;
        {
            const std::lock_guard held(lock_);
            if (onScreen) waiting_.push_front(font);
            else waiting_.push_back(font);
        }
        wake_.notify_one();
    }

    void Run()
    {
        SetThreadDescription(GetCurrentThread(), L"gthruster64 fonts");
        for (;;)
        {
            FontMade font;
            {
                std::unique_lock held(lock_);
                busy_ = false;
                wake_.wait(held, [this] { return stop_ || !waiting_.empty(); });
                if (stop_) return;
                font = waiting_.front();
                waiting_.pop_front();
                drawing_ = font.context;
                busy_ = true;
            }
            Draw(font);
        }
    }

    void Draw(const FontMade& font)
    {
        if (!WaitUntilQuiet()) return;
        _mm_setcsr(font.floatControl);
        const FontCopy copy(font);
        if (!copy.Made() || FontFileOf(copy.Context()) != font.file) return;
        for (const wchar_t character : copy.Covered(Characters()))
        {
            if (!WaitUntilQuiet()) return;
            Picture picture = copy.Draw(character);
            if (picture.pixels.empty()) continue;

            const std::lock_guard held(lock_);
            // Not when the game deleted the font or added a font file meanwhile, and not when the font alone is over the bound.
            if (drawing_ != font.context || !Keep(font.context, std::move(picture))) return;
            g_report.ahead.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // The printable ASCII characters, digits and letters first, then the lowest of the characters above them that the game has shown
    // in any font: what a server writes in besides English.
    std::vector<wchar_t> Characters() const
    {
        static constexpr wchar_t Ascii[] = L"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~";
        std::vector<wchar_t> characters(std::begin(Ascii), std::end(Ascii) - 1);
        size_t room = MaxShownAhead;
        for (size_t word = 0; word < shown_.size() && room > 0; word++)
            for (uint64_t bits = shown_[word].load(std::memory_order_relaxed); bits && room > 0; bits &= bits - 1, room--)
                characters.push_back(static_cast<wchar_t>(word * CharactersPerWord + static_cast<size_t>(std::countr_zero(bits))));
        return characters;
    }

    // Waits while the game thread has Windows draw characters. False: the thread is to end.
    bool WaitUntilQuiet()
    {
        std::unique_lock held(lock_);
        for (;;)
        {
            if (stop_) return false;
            const ULONGLONG gameDrew = gameDrew_.load(std::memory_order_acquire);   // before the clock is read: never later than it
            const ULONGLONG quietFor = GetTickCount64() - gameDrew;
            if (quietFor >= QuietMs) return true;
            wake_.wait_for(held, std::chrono::milliseconds(static_cast<long long>(QuietMs - quietFor)));
        }
    }

    // With the lock. False: the font's pictures alone are over the bound.
    bool Keep(HDC context, Picture picture)
    {
        const size_t size = picture.pixels.size();
        while (bytes_ + size > MaxBytes)
        {
            auto oldest = fonts_.end();
            for (auto font = fonts_.begin(); font != fonts_.end(); ++font)
                if (font->first != context && (oldest == fonts_.end() || font->second.used < oldest->second.used)) oldest = font;
            if (oldest == fonts_.end()) return false;
            Drop(oldest);
        }
        Pictures& font = fonts_[context];
        if (!font.used) font.used = ++uses_;
        if (font.pictures.emplace(picture.key, std::move(picture.pixels)).second)
        {
            font.bytes += size;
            SetBytes(bytes_ + size);
        }
        return true;
    }

    // With the lock.
    void Drop(Fonts::iterator font)
    {
        SetBytes(bytes_ - font->second.bytes);
        fonts_.erase(font);
    }

    // With the lock.
    void SetBytes(size_t bytes)
    {
        bytes_ = bytes;
        g_report.aheadBytes.store(bytes, std::memory_order_relaxed);
    }

    // The game thread's alone.
    std::map<FontFile, bool> files_;                // whether a font file's glyphs are without programs
    std::map<FontAsked, Face> faces_;               // judged since the game last added a font file
    std::unordered_map<HDC, FontMade> unjudged_;    // made since then, of faces that no drawing has judged yet
    const ProcessEndingFn processEnding_ = FindProcessEnding();

    // Both threads', under the lock.
    std::mutex lock_;
    std::condition_variable wake_;
    std::deque<FontMade> waiting_;
    HDC drawing_ = nullptr;     // the font being drawn; nullptr once the game deleted it or added a font file
    Fonts fonts_;
    size_t bytes_ = 0;
    uint64_t uses_ = 0;
    bool busy_ = false, stop_ = false;

    std::atomic<ULONGLONG> gameDrew_{ 0 };
    std::array<std::atomic<uint64_t>, CharacterCount / CharactersPerWord> shown_{};   // one bit per character above ASCII
    std::thread thread_{ &DrawAhead::Run, this };   // last: it uses the rest
};

// ---- Ours in the game's place. Game thread only, the reports excepted. -----------------------------------------------

// Made by Hook, deleted by Unhook; without them our functions only pass the call on. Not static objects: the module
// deletes its fonts when the process ends, after our destructors.
inline PixelStore* g_kept;
inline DrawAhead* g_ahead;

// 987E0, the first virtual of a font object.
inline bool CreateGameFont(char* font, const char* name, int tall, int weight, int blur, int scanlines, int flags)
{
    const bool created = g_create(font, name, tall, weight, blur, scanlines, flags);
    if (created && g_ahead) g_ahead->Made(font);
    return created;
}

// 98E60. The caller (DF00, the only one) hands in a cleared picture.
inline void DrawCharacter(const char* font, wchar_t character, int wide, int tall, std::byte* rgba)
{
    HDC context;
    memcpy(&context, font + FontContext, sizeof context);
    if (!g_kept || !context || wide <= 0 || tall <= 0 || wide > LargestSide || tall > LargestSide) return g_draw(font, character, wide, tall, rgba);

    const uint64_t key = PictureKey(wide, tall, character);
    if (const std::vector<std::byte>* pixels = g_kept->Find(context, key))
    {
        memcpy(rgba, pixels->data(), pixels->size());
        g_report.repeated.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::vector<std::byte> pixels;
    if (g_ahead) pixels = g_ahead->Take(context, key, character);
    if (!pixels.empty())
    {
        memcpy(rgba, pixels.data(), pixels.size());
        g_report.taken.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
        g_draw(font, character, wide, tall, rgba);
        if (g_ahead) g_ahead->GameThreadDrew(context);
        g_report.drawn.fetch_add(1, std::memory_order_relaxed);
        pixels.assign(rgba, rgba + static_cast<size_t>(wide) * static_cast<size_t>(tall) * 4);
        if (IsBlank(pixels)) return;   // that one is asked for again
    }
    g_kept->Keep(context, key, std::move(pixels));
    g_report.bytes.store(g_kept->Bytes(), std::memory_order_relaxed);
}

inline BOOL WINAPI DeleteFontContext(HDC context)
{
    if (g_kept) g_kept->DropFont(context);
    if (g_ahead) g_ahead->Gone(context);
    return g_deleteDc(context);
}

inline bool AddFontFile(AddFontFileFn add, void* owner, const char* fontName, const char* file)
{
    const bool added = add(owner, fontName, file);
    if (g_kept) g_kept->DropAll();
    if (g_ahead) g_ahead->FontFilesChanged();
    return added;
}
inline bool SurfaceAddFontFile(void* surface, const char* fontName, const char* file) { return AddFontFile(g_surfaceAddFile, surface, fontName, file); }
inline bool LocalizeAddFontFile(void* localize, const char* fontName, const char* file) { return AddFontFile(g_localizeAddFile, localize, fontName, file); }

// ---- The patch: pointers only -------------------------------------------------------------------------------------------

constexpr FunctionSite CreateSite = { 0x987E0, 0x307, 0x9336C9F4026CBD3B };   // makes a font's context and selects its font
constexpr FunctionSite DrawSite = { 0x98E60, 0x3D1, 0xA62EB428BD35052B };
constexpr FunctionSite SurfaceAddFileSite = { 0x10F90, 0x18D, 0xEBF7495A86FEEDCF };
constexpr FunctionSite ReliedOn[] = {
    CreateSite,
    DrawSite,
    SurfaceAddFileSite,
    { 0xDF00, 0xAB4, 0x697F015BEDEB928A },    // the one caller of 98E60
    { 0x97320, 0x174, 0x8191147655C9507B },   // finds or makes a font object
    { 0x98790, 0x4E, 0x2F3F2F035A01757F },    // deletes context and font, with the module's one call of DeleteDC
};
constexpr FunctionSite LocalizeAddFileSite = { 0x12310, 0x79, 0xDFE218D1E00D0253 };
// What only the pictures drawn ahead rely on: how DF00 comes to their size.
constexpr FunctionSite HeightSite = { 0x99250, 0x5, 0x9477C02D4FB9AE32 };     // one byte of the font object
constexpr FunctionSite WidthSite = { 0x98B25, 0x335, 0xAD90ADA383799834 };    // the width cache, after the five entry bytes that glyphlookup.h rewrites

// In virtual tables; the first three are a font object's.
constexpr size_t RvaCreateSlot = 0xF9FB0, RvaDrawSlot = 0xF9FB8, RvaHeightSlot = 0xF9FE0, RvaSurfaceAddFileSlot = 0xD76E0, RvaLocalizeAddFileSlot = 0x661F8;
constexpr size_t RvaDeleteDcImport = 0xD6080;

struct PointerPatch
{
    unsigned char* slot;
    const void* original;
    const void* replacement;

    Restore Apply() const { return RestoreCode(slot, &original, &replacement, sizeof original); }
    Restore Undo() const { return RestoreCode(slot, &replacement, &original, sizeof original); }
};
constexpr size_t MaxPatches = 5;
inline PointerPatch g_patches[MaxPatches];
inline size_t g_patchCount;

inline bool SlotHolds(const unsigned char* slot, const unsigned char* function) { return !memcmp(slot, &function, sizeof function); }

// nullptr: the known builds, not patched yet.
inline const char* CheckSite(const unsigned char* surface, const unsigned char* vgui)
{
    for (const FunctionSite& site : ReliedOn)
        if (!MatchesBuild(surface, site)) return "the font code differs from the known build";
    if (!MatchesBuild(vgui, LocalizeAddFileSite)) return "vgui2.dll differs from the known build";
    if (!SlotHolds(surface + RvaDrawSlot, surface + DrawSite.rva) || !SlotHolds(surface + RvaSurfaceAddFileSlot, surface + SurfaceAddFileSite.rva)
        || !SlotHolds(vgui + RvaLocalizeAddFileSlot, vgui + LocalizeAddFileSite.rva))
        return "the font functions are already redirected";
    return nullptr;
}

// nullptr: fonts can be drawn ahead too. Kept pixels alone do not need this.
inline const char* CheckAheadSite(const unsigned char* surface)
{
    if (!MatchesBuild(surface, HeightSite) || !MatchesBuild(surface, WidthSite) || !SlotHolds(surface + RvaHeightSlot, surface + HeightSite.rva))
        return "the code that sizes a character's picture differs from the known build";
    if (!SlotHolds(surface + RvaCreateSlot, surface + CreateSite.rva)) return "the function that makes a font is already redirected";
    return nullptr;
}

template <class Function>
PointerPatch Redirect(unsigned char* slot, Function& original, Function replacement)
{
    memcpy(&original, slot, sizeof original);
    return { slot, reinterpret_cast<const void*>(original), reinterpret_cast<const void*>(replacement) };
}

// Game thread. Every pointer is tried; the first failure is returned.
inline const char* Unhook()   // nullptr when restored
{
    const char* why = nullptr;
    for (size_t i = 0; i < g_patchCount; i++)
        if (const char* patchWhy = RestoreWhy(g_patches[i].Undo(), "a font function was redirected by another module since"); !why) why = patchWhy;
    g_patchCount = 0;
    delete std::exchange(g_ahead, nullptr);
    delete std::exchange(g_kept, nullptr);
    return why;
}

// Game thread, after CheckSite. With `drawAhead`, the fonts made from here on are drawn ahead; when CheckAheadSite objects to
// that, nothing is patched and its reason is returned.
inline const char* Hook(unsigned char* surface, unsigned char* vgui, bool drawAhead)   // nullptr when patched
{
    if (drawAhead)
        if (const char* why = CheckAheadSite(surface)) return why;
    g_kept = new PixelStore;
    // What drops goes in before what keeps, and that before what draws ahead.
    g_patches[0] = Redirect(surface + RvaDeleteDcImport, g_deleteDc, &DeleteFontContext);
    g_patches[1] = Redirect(surface + RvaSurfaceAddFileSlot, g_surfaceAddFile, &SurfaceAddFontFile);
    g_patches[2] = Redirect(vgui + RvaLocalizeAddFileSlot, g_localizeAddFile, &LocalizeAddFontFile);
    g_patches[3] = Redirect(surface + RvaDrawSlot, g_draw, &DrawCharacter);
    g_patchCount = 4;
    if (drawAhead)
    {
        g_patches[g_patchCount++] = Redirect(surface + RvaCreateSlot, g_create, &CreateGameFont);
        g_ahead = new DrawAhead;
    }
    for (size_t i = 0; i < g_patchCount; i++)
    {
        if (g_patches[i].Apply() == Restore::Done) continue;
        while (i-- > 0) g_patches[i].Undo();
        g_patchCount = 0;
        delete std::exchange(g_ahead, nullptr);
        delete std::exchange(g_kept, nullptr);
        return "a page could not be unprotected";
    }
    return nullptr;
}
}
