// What the cache frees and what it keeps, and files that are not what their header says:
//  - the last reference of a model: the stock DLL and ours are asked the same before the release and after the next FindMDL of the
//    name, for a model with all its files and for a name whose files come between the two;
//  - the error model's file, which is read for every model that has none;
//  - a .phy the stock loader refuses (cut inside its header, a solid count out of range, a header of another size, a solid of
//    another version) on both DLLs, and one whose solid runs past the end of the file on ours alone: the stock DLL hands that one to
//    the physics module;
//  - a .ani that ends inside a block its header names;
//  - two models that include each other, the collision sets of both asked for before either is there.

namespace lifetime {

using namespace g64dc;

const char* const kSource = "models/props_c17/oildrum001.mdl";   // a game model with all its files and no includes
const char* const kSideFiles[] = {".mdl", ".vvd", ".dx90.vtx", ".phy"};

std::string baseOf(const std::string& model) { return model.substr(0, model.size() - 4); }

int checksumOf(const void* header) { return header ? ByteView(header, hdr::Size).i32(hdr::Checksum) : 0; }

void put32(std::vector<uint8_t>& bytes, size_t at, int32_t value) { std::memcpy(bytes.data() + at, &value, sizeof value); }

// A game model's files under another name. False when the game lacks one of them.
bool copyModel(StockSetup& stock, const merge::ModelFolder& folder, const std::string& from, const std::string& to) {
    for (const char* extension : kSideFiles) {
        const std::vector<uint8_t> bytes = stock.files.readFile((baseOf(from) + extension).c_str());
        if (bytes.empty()) return false;
        folder.writeBytes(baseOf(to) + extension, bytes);
    }
    return true;
}

void removeModel(const merge::ModelFolder& folder, const std::string& name) {
    for (const char* extension : kSideFiles) folder.remove(baseOf(name) + extension);
}

// ---------------------------------------------------------------------------------------------
// The last reference

// What a cache says of one model.
struct Answers {
    int checksum = 0;   // of the header it gave, 0 for none
    bool mesh = false, collide = false;
    bool loaded[kDataTypeCount] = {};
    bool error = false, userData = false;
    int refs = 0;
    bool operator==(const Answers&) const = default;
};

// With `load` the model's data is asked for first, in the order of the rule scene.
Answers ask(void* cache, MdlHandle h, bool load) {
    Answers answers;
    if (load) {
        answers.checksum = checksumOf(conform::vcall<void*>(cache, mdl::GetStudioHdr, h));
        conform::vcall<void*>(cache, mdl::GetHardwareData, h);
        conform::vcall<void*>(cache, mdl::GetVertexData, h);
        conform::vcall<void>(cache, mdl::FinishPendingLoads);
        answers.mesh = conform::vcall<void*>(cache, mdl::GetHardwareData, h) != nullptr;
        answers.collide = conform::vcall<void*>(cache, mdl::GetVCollide, h) != nullptr;
        conform::vcall<void>(cache, mdl::FinishPendingLoads);
    }
    for (int type = 0; type < kDataTypeCount; ++type) answers.loaded[type] = conform::vcall<bool>(cache, mdl::IsDataLoaded, h, type);
    answers.error = conform::vcall<bool>(cache, mdl::IsErrorModel, h);
    answers.userData = conform::vcall<void*>(cache, mdl::GetUserData, h) != nullptr;
    answers.refs = conform::vcall<int>(cache, mdl::GetRef, h);
    return answers;
}

// One name through two lives: found and loaded, released, found again, loaded again. Nothing is asked of the handle between the
// release and the next FindMDL: the stock cache has freed it by then.
struct Lives {
    Answers first, found, second;
    int released = -1;                                      // what Release answered
    int meshUnloads = 0, collisionUnloads = 0;              // by the release
    bool operator==(const Lives&) const = default;
};

Lives live(void* cache, const std::string& name, const std::function<void()>& between) {
    static int marker;
    Lives lives;
    MdlHandle h = conform::vcall<MdlHandle>(cache, mdl::FindMDL, name.c_str());
    conform::vcall<void>(cache, mdl::SetUserData, h, static_cast<void*>(&marker));
    lives.first = ask(cache, h, true);
    const int meshUnloads = g_unloadModelCalls, collisionUnloads = g_vcollideUnloads;
    lives.released = conform::vcall<int>(cache, mdl::Release, h);
    lives.meshUnloads = g_unloadModelCalls - meshUnloads;
    lives.collisionUnloads = g_vcollideUnloads - collisionUnloads;
    between();
    h = conform::vcall<MdlHandle>(cache, mdl::FindMDL, name.c_str());
    lives.found = ask(cache, h, false);
    lives.second = ask(cache, h, true);
    return lives;
}

void testRelease(const Options& options, StockSetup& stock, const merge::ModelFolder& folder, int& counter) {
    const std::string kept = merge::made("lifetime_kept"), late = merge::made("lifetime_late");
    const std::vector<uint8_t> source = stock.files.readFile(kSource), errorFile = stock.files.readFile("models/error.mdl");
    if (!copyModel(stock, folder, kSource, kept) || errorFile.empty()) { expect(false, "%s and the error model are in the game's packs", kSource); return; }
    const int sourceChecksum = checksumOf(source.data()), errorChecksum = checksumOf(errorFile.data());
    const auto nothing = [] {};
    const auto arrive = [&] { copyModel(stock, folder, kSource, late); };

    CacheInstance stockImage;
    if (!stockImage.load(stockCopy(options, counter++)) || !stockImage.connectAndInit()) { expect(false, "a stock image for the release: %s", stockImage.error().c_str()); return; }
    const Lives stockKept = live(stockImage.mdl(), kept, nothing);
    const Lives stockLate = live(stockImage.mdl(), late, arrive);
    stockImage.shutdownAndDisconnect();
    removeModel(folder, late);
    expect(stockKept.released == 0 && stockKept.second.checksum == sourceChecksum && stockLate.first.error && !stockLate.second.error,
           "the stock DLL frees a model with its last reference and reads the file that came meanwhile");

    for (const char* mode : {"", "0"}) {
        const char* how = *mode ? "synchronous" : "asynchronous";
        stock.world.setExtensions(nullptr, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, mode)) { expect(false, "our DLL did not come up for the release"); return; }
        const Lives oursKept = live(ours.mdl(), kept, nothing);
        const Lives oursLate = live(ours.mdl(), late, arrive);
        ours.image.shutdownAndDisconnect();
        removeModel(folder, late);
        expect(oursKept == stockKept, "a model released to zero and found again answers as in the stock DLL (%s)", how);
        expect(oursLate == stockLate, "a name without a file, released and found again after its files came, answers as in the stock DLL (%s)", how);

        // What the comparison stands for, said of ours alone.
        const bool anyLoaded = std::any_of(std::begin(oursKept.found.loaded), std::end(oursKept.found.loaded), [](bool loaded) { return loaded; });
        expect(oursKept.first.mesh && oursKept.first.collide && oursKept.released == 0 && oursKept.meshUnloads == 1 && oursKept.collisionUnloads == 1,
               "the last release gives the mesh back to the renderer and the collision set to the physics module (%s: %d, %d)", how, oursKept.meshUnloads,
               oursKept.collisionUnloads);
        expect(!anyLoaded && !oursKept.found.error && !oursKept.found.userData && oursKept.found.refs == 1,
               "the next FindMDL of the name finds nothing loaded, no user data and one reference (%s)", how);
        expect(oursKept.second.checksum == sourceChecksum && oursKept.second.mesh && oursKept.second.collide, "the model is read again in its second life (%s)", how);
        expect(oursLate.first.error && oursLate.first.checksum == errorChecksum && !oursLate.found.error && !oursLate.second.error &&
                   oursLate.second.checksum == sourceChecksum && oursLate.second.collide,
               "an error model that was released is the model of its file once the file is there (%s)", how);
    }
}

// ---------------------------------------------------------------------------------------------
// The error model's file

void testErrorFile(const Options& options, StockSetup& stock, const merge::ModelFolder& folder, int& counter) {
    const std::vector<uint8_t> game = stock.files.readFile("models/error.mdl"), other = stock.files.readFile(kSource);
    const int gameChecksum = checksumOf(game.data()), otherChecksum = checksumOf(other.data());
    if (game.empty() || other.empty() || gameChecksum == otherChecksum) { expect(false, "the error model and %s are two models", kSource); return; }
    for (const char* mode : {"", "0"}) {
        stock.world.setExtensions(nullptr, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, mode)) { expect(false, "our DLL did not come up for the error model"); return; }
        const auto standIn = [&](const char* name) {
            const MdlHandle h = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, merge::made(name).c_str());
            const void* header = conform::vcall<void*>(ours.mdl(), mdl::GetStudioHdr, h);
            return conform::vcall<bool>(ours.mdl(), mdl::IsErrorModel, h) ? checksumOf(header) : 0;
        };
        // A mount brings another error model, a later one takes it away: a folder in front of the game's packs does the same.
        const int before = standIn("lifetime_gone_a");
        folder.writeBytes("models/error.mdl", other);
        const int during = standIn("lifetime_gone_b");
        folder.remove("models/error.mdl");
        const int after = standIn("lifetime_gone_c");
        expect(before == gameChecksum && during == otherChecksum && after == gameChecksum,
               "each model without a file gets the error model as its file is then (mode '%s': %08x %08x %08x)", mode, static_cast<unsigned>(before),
               static_cast<unsigned>(during), static_cast<unsigned>(after));
        ours.image.shutdownAndDisconnect();
    }
}

// ---------------------------------------------------------------------------------------------
// Collision files

struct CollisionAnswer {
    bool set = false, loaded = false;
    int loads = 0;   // calls of the physics module's loader
    bool operator==(const CollisionAnswer&) const = default;
};

CollisionAnswer collisionOf(void* cache, const std::string& name) {
    CollisionAnswer answer;
    const int loads = g_vcollideLoads;
    const MdlHandle h = conform::vcall<MdlHandle>(cache, mdl::FindMDL, name.c_str());
    conform::vcall<void*>(cache, mdl::GetStudioHdr, h);
    answer.set = conform::vcall<void*>(cache, mdl::GetVCollide, h) != nullptr;
    conform::vcall<void>(cache, mdl::FinishPendingLoads);
    answer.loaded = conform::vcall<bool>(cache, mdl::IsDataLoaded, h, static_cast<int>(DataType::VCollide));
    answer.loads = g_vcollideLoads - loads;
    return answer;
}

void testCollisionFiles(const Options& options, StockSetup& stock, const merge::ModelFolder& folder, int& counter) {
    const std::vector<uint8_t> whole = stock.files.readFile((baseOf(kSource) + ".phy").c_str());
    const size_t firstSolid = phy::Size;
    if (whole.size() <= firstSolid + phy::SolidVersion + 2 || ByteView(whole.data(), whole.size()).u32(firstSolid + phy::SolidBytes) != phy::kSolidId) {
        expect(false, "the .phy of %s starts with a solid of today's kind", kSource);
        return;
    }
    struct Variant {
        const char* name;
        const char* what;
        bool onStock;   // the stock loader refuses it before the physics module sees it, or loads it
        std::vector<uint8_t> bytes;
    };
    std::vector<Variant> variants;
    const auto add = [&](const char* name, const char* what, bool onStock, const std::function<void(std::vector<uint8_t>&)>& change) {
        variants.push_back({name, what, onStock, whole});
        change(variants.back().bytes);
    };
    add("lifetime_phy_whole", "as the game ships it", true, [](std::vector<uint8_t>&) {});
    add("lifetime_phy_short", "cut inside its header", true, [](std::vector<uint8_t>& bytes) { bytes.resize(phy::Size - 4); });
    add("lifetime_phy_none", "naming no solid", true, [](std::vector<uint8_t>& bytes) { put32(bytes, phy::SolidCount, 0); });
    add("lifetime_phy_many", "naming more solids than a file may", true, [](std::vector<uint8_t>& bytes) { put32(bytes, phy::SolidCount, phy::kMaxSolids + 1); });
    add("lifetime_phy_header", "with a header of another size", true, [](std::vector<uint8_t>& bytes) { put32(bytes, phy::HeaderSize, static_cast<int32_t>(phy::Size) + 4); });
    add("lifetime_phy_version", "with a solid of another version", true, [=](std::vector<uint8_t>& bytes) { bytes[firstSolid + phy::SolidVersion] ^= 1; });
    add("lifetime_phy_cut", "cut inside its first solid", false, [=](std::vector<uint8_t>& bytes) { bytes.resize(firstSolid + phy::SolidVersion + 2); });
    add("lifetime_phy_long", "with a solid longer than the file", false, [=](std::vector<uint8_t>& bytes) { put32(bytes, firstSolid, static_cast<int32_t>(bytes.size())); });
    for (const Variant& variant : variants) {
        const std::string name = merge::made(variant.name);
        if (!copyModel(stock, folder, kSource, name)) { expect(false, "%s has its files in the game's packs", kSource); return; }
        folder.writeBytes(baseOf(name) + ".phy", variant.bytes);
    }

    std::vector<CollisionAnswer> stockAnswers;
    {
        CacheInstance stockImage;
        if (!stockImage.load(stockCopy(options, counter++)) || !stockImage.connectAndInit()) { expect(false, "a stock image for the collision files: %s", stockImage.error().c_str()); return; }
        for (const Variant& variant : variants) stockAnswers.push_back(variant.onStock ? collisionOf(stockImage.mdl(), merge::made(variant.name)) : CollisionAnswer{});
        stockImage.shutdownAndDisconnect();
    }
    for (const char* mode : {"", "0"}) {
        stock.world.setExtensions(nullptr, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, mode)) { expect(false, "our DLL did not come up for the collision files"); return; }
        for (size_t i = 0; i < variants.size(); ++i) {
            const Variant& variant = variants[i];
            const CollisionAnswer answer = collisionOf(ours.mdl(), merge::made(variant.name));
            if (variant.onStock)
                expect(answer == stockAnswers[i], "a .phy %s answers as in the stock DLL (mode '%s': set %d/%d, loaded %d/%d, loader calls %d/%d)", variant.what, mode, answer.set,
                       stockAnswers[i].set, answer.loaded, stockAnswers[i].loaded, answer.loads, stockAnswers[i].loads);
            if (i == 0) expect(answer.set && answer.loads == 1, "the file as the game ships it loads (mode '%s')", mode);
            else expect(!answer.set && answer.loaded && answer.loads == 0, "a .phy %s gives no set and never reaches the physics module (mode '%s')", variant.what, mode);
        }
        ours.image.shutdownAndDisconnect();
    }
}

// ---------------------------------------------------------------------------------------------
// A cut animation file

void testCutAnimationFile(const Options& options, StockSetup& stock, const merge::ModelFolder& folder, int& counter) {
    // A game model with animation blocks, under two names: one reads a copy of its .ani, the other a copy that ends in the middle of
    // the last block. The header names the file of its blocks, so each copy of the header is given the name of its own.
    const std::string wholeFile = "models/g64test/w.ani", cutFile = "models/g64test/c.ani";
    std::vector<uint8_t> model, animations;
    int blocks = 0, lastStart = 0, lastEnd = 0;
    size_t nameAt = 0;
    for (const char* name : {"models/humans/male_shared.mdl", "models/player/m_anm.mdl", "models/alyx_animations.mdl", "models/combine_soldier_anims.mdl", "models/zombie/classic.mdl",
                             "models/humans/female_shared.mdl"}) {
        std::vector<uint8_t> file = stock.files.readFile(name);
        const ByteView view(file.data(), file.size());
        const int count = view.i32(hdr::NumAnimBlocks);
        const size_t second = static_cast<size_t>(view.i32(hdr::AnimBlockIndex)) + stride::AnimBlock;   // block 0 is the model's own file
        const size_t last = static_cast<size_t>(view.i32(hdr::AnimBlockIndex)) + static_cast<size_t>(count - 1) * stride::AnimBlock;
        const size_t text = static_cast<size_t>(view.i32(hdr::AnimBlockNameIndex));
        if (count < 3 || !view.contains(last, stride::AnimBlock) || !view.contains(text, wholeFile.size() + 1)) continue;
        const char* blockFile = reinterpret_cast<const char*>(file.data()) + text;
        const size_t length = strnlen(blockFile, file.size() - text);
        if (length < wholeFile.size() || length == file.size() - text) continue;   // the copy's name goes where the game's is
        std::vector<uint8_t> blockBytes = stock.files.readFile(std::string(blockFile, length).c_str());
        const int start = view.i32(last + field::AnimBlockDataStart), end = view.i32(last + field::AnimBlockDataEnd);
        if (start <= 0 || end - start < 2 || blockBytes.size() < static_cast<size_t>(end) || view.i32(second + field::AnimBlockDataEnd) > start) continue;
        model = std::move(file);
        animations = std::move(blockBytes);
        blocks = count;
        lastStart = start;
        lastEnd = end;
        nameAt = text;
        break;
    }
    if (model.empty()) { expect(false, "a game model with three animation blocks or more was found"); return; }
    const auto reading = [&](const std::string& blockFile) {
        std::vector<uint8_t> copy = model;
        std::memcpy(copy.data() + nameAt, blockFile.c_str(), blockFile.size() + 1);
        return copy;
    };
    folder.writeBytes(merge::made("lifetime_ani_whole"), reading(wholeFile));
    folder.writeBytes(merge::made("lifetime_ani_cut"), reading(cutFile));
    folder.writeBytes(wholeFile, animations);
    animations.resize(static_cast<size_t>(lastStart + (lastEnd - lastStart) / 2));
    folder.writeBytes(cutFile, animations);

    for (const char* mode : {"", "0"}) {
        stock.world.setExtensions(nullptr, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, mode)) { expect(false, "our DLL did not come up for the animation file"); return; }
        const auto block = [&](const char* name, int index) {
            const MdlHandle h = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, merge::made(name).c_str());
            conform::vcall<void*>(ours.mdl(), mdl::GetStudioHdr, h);
            conform::vcall<void*>(ours.mdl(), mdl::GetAnimBlock, h, index);
            conform::vcall<void>(ours.mdl(), mdl::FinishPendingLoads);
            return conform::vcall<void*>(ours.mdl(), mdl::GetAnimBlock, h, index) != nullptr;
        };
        const uint64_t failedBefore = builds::statsOf(ours).jobsFailed;
        const bool wholeLast = block("lifetime_ani_whole", blocks - 1), cutFirst = block("lifetime_ani_cut", 1), cutLast = block("lifetime_ani_cut", blocks - 1);
        expect(wholeLast && cutFirst && !cutLast, "a block its file ends inside of is refused; the blocks before it, and the block of a whole file, load (mode '%s': %d %d %d)", mode,
               wholeLast, cutFirst, cutLast);
        expect(builds::statsOf(ours).jobsFailed == failedBefore + 1, "the cut block is the one load that failed (mode '%s')", mode);
        ours.image.shutdownAndDisconnect();
    }
}

// ---------------------------------------------------------------------------------------------
// Models that include each other

void testRing(const Options& options, StockSetup& stock, const merge::ModelFolder& folder, int& counter) {
    // Neither walk over the included models may wait for the other's: one of the two reads its own file, the other shares that set.
    const std::string first = merge::made("lifetime_ring_a"), second = merge::made("lifetime_ring_b");
    merge::MadeModel a, b;
    a.sequences = {{"idle", 0, 1}};
    a.bones = {{"root", -1}};
    a.includes = {second};
    b.sequences = {{"walk", 0, 2}};
    b.bones = {{"root", -1}};
    b.includes = {first};
    folder.write(first, a);
    folder.write(second, b);
    folder.writeBytes(baseOf(second) + ".phy", stock.files.readFile((baseOf(kSource) + ".phy").c_str()));

    for (const char* mode : {"", "0"}) {
        stock.world.setExtensions(nullptr, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, mode)) { expect(false, "our DLL did not come up for the ring of includes"); return; }
        const MdlHandle ha = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, first.c_str()), hb = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, second.c_str());
        const bool merged = conform::vcall<void*>(ours.mdl(), mdl::GetVirtualModel, ha) && conform::vcall<void*>(ours.mdl(), mdl::GetVirtualModel, hb);
        // Both sets are asked for without waiting, as a burst of new models asks, then one with a wait.
        conform::vcall<void*>(ours.mdl(), mdl::GetVCollideEx, ha, false, 1.0f);
        conform::vcall<void*>(ours.mdl(), mdl::GetVCollideEx, hb, false, 1.0f);
        const auto* setA = static_cast<const VCollideImage*>(conform::vcall<void*>(ours.mdl(), mdl::GetVCollideEx, ha, true, 1.0f));
        conform::vcall<void>(ours.mdl(), mdl::FinishPendingLoads);
        const auto* setB = static_cast<const VCollideImage*>(conform::vcall<void*>(ours.mdl(), mdl::GetVCollideEx, hb, true, 1.0f));
        const builds::DcStats stats = builds::statsOf(ours);
        expect(merged && setA && setB && setA->solids == setB->solids && stats.pending[static_cast<int>(DataType::VCollide)] == 0,
               "two models that include each other get one collision set, and no walk is left waiting (mode '%s': %d %d %d, %llu pending)", mode, merged, setA != nullptr,
               setB != nullptr, static_cast<unsigned long long>(stats.pending[static_cast<int>(DataType::VCollide)]));
        expect(conform::vcall<bool>(ours.mdl(), mdl::IsDataLoaded, hb, static_cast<int>(DataType::VCollide)) &&
                   !conform::vcall<bool>(ours.mdl(), mdl::IsDataLoaded, ha, static_cast<int>(DataType::VCollide)),
               "the set is the one model's that has the file; the other shares it (mode '%s')", mode);
        ours.image.shutdownAndDisconnect();
    }
}

void test(const Options& options, StockSetup& stock, int& counter) {
    section("our datacache.dll: the last reference, the error model's file, damaged files, models that include each other");
    const merge::ModelFolder folder(options, stock, "made_lifetime");
    testRelease(options, stock, folder, counter);
    testErrorFile(options, stock, folder, counter);
    testCollisionFiles(options, stock, folder, counter);
    testCutAnimationFile(options, stock, folder, counter);
    testRing(options, stock, folder, counter);
    stock.world.setExtensions(nullptr, nullptr);
    _putenv_s("G64_DC_MODE", "");
}

}   // namespace lifetime
