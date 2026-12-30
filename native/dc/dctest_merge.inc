// Virtual models merged on name numbers against the merge on the names themselves (reference_merge.h):
//  - headers made up at random, with every kind of name the numbers could get wrong: twice in one header, in several headers, in
//    another case, empty, without an end, and with the flag that lets a later sequence take an earlier one's place; includes that
//    form cycles, that are missing, and that are loaded, and merged themselves, in the middle of the merge that names them;
//  - every model of the game's packs that includes others;
//  - our DLL with a tree of made-up models on disk, loaded from the root and from the leaves;
//  - the time to build the virtual models of many player models;
// and the material names of the headers on their way to the material system.

namespace merge {

using namespace g64dc;

// A .mdl of the tables a merge reads, and nothing else.
struct MadeSequence { std::string name; uint32_t flags; int activity; };
struct MadeBone { std::string name; int parent; };
struct MadeAttachment { std::string name; int bone; };
struct MadePose { std::string name; float start, end; };
struct MadeModel {
    std::vector<MadeSequence> sequences;
    std::vector<std::string> animations;
    std::vector<MadeBone> bones;
    std::vector<MadeAttachment> attachments;
    std::vector<MadePose> poses;
    std::vector<std::string> nodes, includes, textures, textureDirectories;
};

const std::string kUnterminated = "\x01unterminated";   // stands for a name that runs to the end of the file

class ModelWriter {
public:
    explicit ModelWriter(const MadeModel& model) : bytes_(hdr::Size, 0) {
        put(hdr::Id, static_cast<int32_t>(kStudioId));
        put(hdr::Version, kStudioVersion);
        const size_t sequences = table(hdr::NumLocalSeq, hdr::LocalSeqIndex, model.sequences.size(), stride::LocalSeq);
        const size_t animations = table(hdr::NumLocalAnim, hdr::LocalAnimIndex, model.animations.size(), stride::LocalAnim);
        const size_t bones = table(hdr::NumBones, hdr::BoneIndex, model.bones.size(), stride::Bone);
        const size_t attachments = table(hdr::NumLocalAttachments, hdr::LocalAttachmentIndex, model.attachments.size(), stride::Attachment);
        const size_t poses = table(hdr::NumLocalPoseParams, hdr::LocalPoseParamIndex, model.poses.size(), stride::PoseParam);
        const size_t nodes = table(hdr::NumLocalNodes, hdr::LocalNodeNameIndex, model.nodes.size(), sizeof(int32_t));
        const size_t includes = table(hdr::NumIncludeModels, hdr::IncludeModelIndex, model.includes.size(), stride::IncludeModel);
        const size_t textures = table(hdr::NumTextures, hdr::TextureIndex, model.textures.size(), stride::Texture);
        const size_t directories = table(hdr::NumCdTextures, hdr::CdTextureIndex, model.textureDirectories.size(), sizeof(int32_t));
        for (size_t i = 0; i < model.sequences.size(); ++i) {
            const size_t at = sequences + i * stride::LocalSeq;
            name(at, 4, model.sequences[i].name);
            put(at + 12, static_cast<int32_t>(model.sequences[i].flags));
            put(at + 16, model.sequences[i].activity);
        }
        for (size_t i = 0; i < model.animations.size(); ++i) name(animations + i * stride::LocalAnim, 4, model.animations[i]);
        for (size_t i = 0; i < model.bones.size(); ++i) {
            name(bones + i * stride::Bone, 0, model.bones[i].name);
            put(bones + i * stride::Bone + 4, model.bones[i].parent);
        }
        for (size_t i = 0; i < model.attachments.size(); ++i) {
            name(attachments + i * stride::Attachment, 0, model.attachments[i].name);
            put(attachments + i * stride::Attachment + 8, model.attachments[i].bone);
        }
        for (size_t i = 0; i < model.poses.size(); ++i) {
            const size_t at = poses + i * stride::PoseParam;
            name(at, 0, model.poses[i].name);
            std::memcpy(bytes_.data() + at + 8, &model.poses[i].start, 4);
            std::memcpy(bytes_.data() + at + 12, &model.poses[i].end, 4);
        }
        for (size_t i = 0; i < model.includes.size(); ++i) name(includes + i * stride::IncludeModel, 4, model.includes[i]);
        for (size_t i = 0; i < model.textures.size(); ++i) name(textures + i * stride::Texture, 0, model.textures[i]);
        for (size_t i = 0; i < model.nodes.size(); ++i) put(nodes + i * 4, text(model.nodes[i]));
        for (size_t i = 0; i < model.textureDirectories.size(); ++i) put(directories + i * 4, text(model.textureDirectories[i]));
        while (bytes_.size() % 4) bytes_.push_back(0);
        // The empty studiohdr2_t the loader would append, so that the unterminated names can stand behind it.
        put(hdr::Studiohdr2Index, static_cast<int32_t>(bytes_.size()));
        bytes_.resize(bytes_.size() + hdr2::Size, 0);
        for (const auto& [entryAt, field] : unterminated_) put(entryAt + field, static_cast<int32_t>(bytes_.size() - entryAt));
        if (!unterminated_.empty()) bytes_.insert(bytes_.end(), {'r', 'u', 'n', 's'});
        put(hdr::Length, static_cast<int32_t>(bytes_.size()));
    }
    std::vector<uint8_t> take() { return std::move(bytes_); }

private:
    void put(size_t at, int32_t value) { std::memcpy(bytes_.data() + at, &value, sizeof value); }
    size_t table(size_t countField, size_t indexField, size_t count, size_t entrySize) {
        const size_t start = bytes_.size();
        bytes_.resize(start + count * entrySize, 0);
        put(countField, static_cast<int32_t>(count));
        put(indexField, static_cast<int32_t>(start));
        return start;
    }
    int32_t text(const std::string& string) {
        const size_t start = bytes_.size();
        bytes_.insert(bytes_.end(), string.begin(), string.end());
        bytes_.push_back(0);
        return static_cast<int32_t>(start);
    }
    // A name stored as an offset from its own entry.
    void name(size_t entryAt, size_t field, const std::string& string) {
        if (string == kUnterminated) unterminated_.emplace_back(entryAt, field);
        else put(entryAt + field, text(string) - static_cast<int32_t>(entryAt));
    }

    std::vector<uint8_t> bytes_;
    std::vector<std::pair<size_t, size_t>> unterminated_;
};

std::vector<uint8_t> headerImage(const std::vector<uint8_t>& file, MdlHandle handle) {
    std::vector<uint8_t> image = file;
    if (buildStudioHeaderImage(image, handle) != HeaderError::None) image.clear();
    return image;
}

// Everything a virtualmodel_t image holds, with the addresses left out: each vector's size and elements, the groups' vectors included.
std::vector<uint8_t> flattened(const void* image) {
    std::vector<uint8_t> flat;
    const auto add = [&flat](const void* bytes, size_t size) {
        if (size) flat.insert(flat.end(), static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + size);
    };
    const auto addVector = [&add](const uint8_t* at, size_t elementSize) {
        UtlVectorImage vector;
        std::memcpy(&vector, at, sizeof vector);
        const int32_t sizes[] = {vector.size, vector.allocationCount, vector.elements == vector.elementsCopy};
        add(sizes, sizeof sizes);
        add(vector.elements, static_cast<size_t>(vector.size) * elementSize);
        return vector;
    };
    if (!image) return flat;
    const auto* model = static_cast<const uint8_t*>(image);
    addVector(model + virtualmodel::Sequences, virtualmodel::SequenceStride);
    for (const size_t field : {virtualmodel::Anims, virtualmodel::Attachments, virtualmodel::Poses, virtualmodel::Nodes, virtualmodel::IkLocks})
        addVector(model + field, virtualmodel::GenericStride);
    addVector(model + virtualmodel::AutoplaySequences, virtualmodel::AutoplayStride);
    UtlVectorImage groups;
    std::memcpy(&groups, model + virtualmodel::Groups, sizeof groups);
    add(&groups.size, sizeof groups.size);
    for (int i = 0; i < groups.size; ++i) {
        const uint8_t* group = static_cast<const uint8_t*>(groups.elements) + static_cast<size_t>(i) * virtualmodel::GroupStride;
        add(group, sizeof(uint64_t));
        for (size_t at = sizeof(uint64_t); at < virtualmodel::GroupStride; at += virtualmodel::VectorSize) addVector(group + at, sizeof(int32_t));
    }
    return flat;
}

// The model cache as far as a merge sees it, over header images in memory: a header is "loaded" when it is first asked for, and with
// it the virtual model of a header with includes, which is how one merge comes to run inside another.
class Loader {
public:
    enum class How { Numbers, Names };

    Loader(How how, const std::map<std::string, std::vector<uint8_t>>& files) : how_(how), files_(files) {
        for (const auto& [name, file] : files) handles_.emplace(name, static_cast<MdlHandle>(handles_.size() + 1));
    }

    void load(const std::string& name) {
        const auto file = files_.find(name);
        if (file == files_.end() || loaded_.count(name)) return;
        Loaded& model = loaded_[name];
        const MdlHandle handle = handles_.at(name);
        model.header = headerImage(file->second, handle);
        if (model.header.empty() || ByteView(model.header.data(), model.header.size()).i32(hdr::NumIncludeModels) <= 0) return;
        deepest_ = std::max(deepest_, ++depth_);
        const auto resolve = [this](const char* include) { return resolved(include); };
        if (how_ == How::Names) {
            model.byNames = reference::ReferenceModel::build(handle, model.header.data(), model.header.size(), resolve);
        } else {
            if (scratch_.size() < static_cast<size_t>(depth_)) scratch_.push_back(std::make_unique<MergeScratch>());
            MergeScratch& scratch = *scratch_[static_cast<size_t>(depth_) - 1];
            model.byNumbers = VirtualModel::build(resolved(name), scratch, resolve);
        }
        --depth_;
    }
    void unload(const std::string& name) { loaded_.erase(name); }

    // The merged image, the list of includes and the header, which the merge writes to.
    std::vector<uint8_t> result(const std::string& name) const {
        const auto found = loaded_.find(name);
        if (found == loaded_.end()) return {};
        const Loaded& model = found->second;
        std::vector<uint8_t> all = flattened(how_ == How::Names ? (model.byNames ? model.byNames->image() : nullptr) : (model.byNumbers ? model.byNumbers->image() : nullptr));
        static const std::vector<MdlHandle> none;
        const std::vector<MdlHandle>& includes = model.byNames ? model.byNames->includes() : model.byNumbers ? model.byNumbers->includes() : none;
        for (const MdlHandle include : includes) all.insert(all.end(), {static_cast<uint8_t>(include), static_cast<uint8_t>(include >> 8)});
        all.insert(all.end(), model.header.begin(), model.header.end());
        return all;
    }
    int deepest() const { return deepest_; }

private:
    struct Loaded {
        std::vector<uint8_t> header;
        std::unique_ptr<const HeaderNames> names;
        std::unique_ptr<VirtualModel> byNumbers;
        std::unique_ptr<reference::ReferenceModel> byNames;
    };

    IncludedModel resolved(const std::string& name) {
        load(name);
        const auto found = loaded_.find(name);
        if (found == loaded_.end() || found->second.header.empty()) return {};
        Loaded& model = found->second;
        if (how_ == How::Numbers && !model.names) model.names = std::make_unique<const HeaderNames>(numberNames(model.header.data(), model.header.size(), ids_));
        return {handles_.at(name), model.header.data(), model.header.size(), model.names.get()};
    }

    const How how_;
    const std::map<std::string, std::vector<uint8_t>>& files_;
    std::map<std::string, MdlHandle> handles_;
    std::map<std::string, Loaded> loaded_;   // its elements stay in place while others are added
    NameIds ids_;
    std::vector<std::unique_ptr<MergeScratch>> scratch_;
    int depth_ = 0, deepest_ = 0;
};

MadeModel randomModel(std::mt19937& random, int models) {
    const auto below = [&random](int limit) { return static_cast<int>(random() % static_cast<unsigned>(limit)); };
    const auto anyName = [&]() -> std::string {
        static const char* const kNames[] = {"idle", "Idle", "IDLE", "walk", "Walk_all", "walk_ALL", "run", "", "_a", "[a", "\xC4rm", "\xE4rm", "jump@", "jump`"};
        const int pick = below(static_cast<int>(std::size(kNames)) + 8);
        if (pick < static_cast<int>(std::size(kNames))) return kNames[pick];
        return pick % 8 == 0 ? kUnterminated : "name" + std::to_string(below(12));
    };
    MadeModel model;
    for (int i = below(14); i > 0; --i) model.sequences.push_back({anyName(), (below(3) ? 0u : 0x0800u) | (below(4) ? 0u : 0x0008u), below(50)});
    for (int i = below(14); i > 0; --i) model.animations.push_back(anyName());
    for (int i = below(8), count = 0; count < i; ++count) model.bones.push_back({anyName(), count - 1});
    for (int i = below(4); i > 0; --i) model.attachments.push_back({anyName(), below(8)});
    for (int i = below(4); i > 0; --i) model.poses.push_back({anyName(), static_cast<float>(-below(90)), static_cast<float>(below(90))});
    for (int i = below(3); i > 0; --i) model.nodes.push_back("node" + std::to_string(below(4)));
    // "m<models>" does not exist.
    for (int i = below(4); i > 0; --i) model.includes.push_back("m" + std::to_string(below(models + 1)));
    return model;
}

void compareMadeUpModels() {
    constexpr int kModels = 7, kTrees = 3000;
    std::mt19937 random(20261226);
    int compared = 0, differing = 0, nested = 0;
    for (int tree = 0; tree < kTrees; ++tree) {
        std::map<std::string, std::vector<uint8_t>> files;
        for (int i = 0; i < kModels; ++i) files["m" + std::to_string(i)] = ModelWriter(randomModel(random, kModels)).take();
        Loader numbers(Loader::How::Numbers, files), names(Loader::How::Names, files);
        std::vector<std::string> order;
        for (const auto& [name, file] : files) order.push_back(name);
        std::shuffle(order.begin(), order.end(), random);
        for (const std::string& name : order) {
            numbers.load(name);
            names.load(name);
        }
        // Loaded again with everything else in memory, and the numbers given out long ago.
        for (const std::string& name : {order[0], order[1]})
            for (Loader* loader : {&numbers, &names}) {
                loader->unload(name);
                loader->load(name);
            }
        nested += names.deepest() >= 3;
        for (const std::string& name : order) {
            ++compared;
            differing += numbers.result(name) != names.result(name);
        }
    }
    std::printf("  %d made-up models in %d trees, %d of them merged three deep or more\n", compared, kTrees, nested);
    expect(differing == 0, "a merge on numbers gives the bytes of a merge on names, headers included (%d of %d differ)", differing, compared);
    expect(nested > 100, "merges ran inside merges (%d trees)", nested);
}

// The numbers and the slots on their own. That a scratch's epoch comes round after 2^32 merges is not tried here.
void checkNameSlots() {
    NameIds ids;
    expect(ids.idOf("Idle") == ids.idOf("iDLE") && ids.idOf("[") != ids.idOf("{") && ids.idOf("\xC4") != ids.idOf("\xE4") && ids.idOf("") == ids.idOf(""),
           "names are equal without regard to ASCII case and to nothing else");
    std::vector<uint32_t> numbers;
    for (int i = 0; i < 20000; ++i) numbers.push_back(ids.idOf(("Name" + std::to_string(i)).c_str()));
    int moved = 0;
    for (int i = 0; i < 20000; ++i) moved += ids.idOf(("nAME" + std::to_string(i)).c_str()) != numbers[static_cast<size_t>(i)];
    expect(moved == 0 && std::set<uint32_t>(numbers.begin(), numbers.end()).size() == numbers.size(), "numbers stay while the table grows (%d moved)", moved);
    NameSlots slots;
    slots.startOver();
    slots.enter(5, 1);
    slots.enter(5, 2);
    expect(slots.find(5) == 1 && slots.find(4) == NameSlots::kAbsent && slots.find(1000) == NameSlots::kAbsent, "the first index of a name stays, others are absent");
    slots.startOver();
    expect(slots.find(5) == NameSlots::kAbsent, "a new merge starts with no names");
}

// The headers of `name` and of all it includes, at any depth.
void collectFiles(FileSystemHost& files, const std::string& name, std::map<std::string, std::vector<uint8_t>>& found) {
    if (found.count(name)) return;
    std::vector<uint8_t> file = files.readFile(name.c_str());
    if (headerImage(file, 1).empty()) return;
    const std::vector<uint8_t>& kept = found[name] = std::move(file);
    const ByteView view(kept.data(), kept.size());
    for (int i = 0; i < view.i32(hdr::NumIncludeModels); ++i) {
        const size_t entry = static_cast<size_t>(view.i32(hdr::IncludeModelIndex)) + static_cast<size_t>(i) * stride::IncludeModel;
        const size_t text = entry + static_cast<size_t>(view.i32(entry + field::IncludeModelName));
        if (!view.contains(entry, stride::IncludeModel) || !view.contains(text, 1)) continue;
        const char* include = reinterpret_cast<const char*>(kept.data()) + text;
        collectFiles(files, std::string(include, strnlen(include, kept.size() - text)), found);
    }
}

void compareGameModels(FileSystemHost& files) {
    std::set<std::string> names;
    for (const char* vpk : {"garrysmod\\garrysmod_dir.vpk", "sourceengine\\content_hl2_dir.vpk", "sourceengine\\hl2_misc_dir.vpk", "sourceengine\\content_cstrike_dir.vpk"})
        for (const std::string& name : listModels(std::string(kGameDir) + "\\" + vpk)) names.insert(name);
    std::map<std::string, std::vector<uint8_t>> found;
    std::vector<std::string> roots;
    for (const std::string& name : names) {
        const std::vector<uint8_t> file = files.readFile(name.c_str());
        if (ByteView(file.data(), file.size()).i32(hdr::NumIncludeModels) <= 0) continue;
        collectFiles(files, name, found);
        if (found.count(name)) roots.push_back(name);
    }
    Loader numbers(Loader::How::Numbers, found), byNames(Loader::How::Names, found);
    double milliseconds[2] = {};
    int differing = 0, at = 0;
    for (Loader* loader : {&numbers, &byNames}) {
        const auto started = std::chrono::steady_clock::now();
        for (const std::string& name : roots) loader->load(name);
        milliseconds[at++] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    }
    for (const auto& [name, file] : found) differing += numbers.result(name) != byNames.result(name);
    std::printf("  %zu of the game's %zu models include others: %.1f ms to merge them on names, %.1f ms on numbers (reading the headers' images included)\n", roots.size(),
                names.size(), milliseconds[1], milliseconds[0]);
    expect(!roots.empty() && differing == 0, "the game's models merge to the same bytes (%d of %zu differ)", differing, found.size());
}

// What a mount with a hundred player models costs: each has a header of its own and includes the same animations.
void timePlayerModels(FileSystemHost& files) {
    constexpr int kPlayers = 100;
    const std::string player = "models/player/kleiner.mdl";
    std::map<std::string, std::vector<uint8_t>> found;
    collectFiles(files, player, found);
    if (!found.count(player)) { expect(false, "%s is in the game's packs", player.c_str()); return; }
    std::vector<std::string> players;
    for (int i = 0; i < kPlayers; ++i) {
        players.push_back("player" + std::to_string(i));
        found[players.back()] = found[player];
    }
    double milliseconds[2] = {};
    std::vector<uint8_t> last[2];
    for (const Loader::How how : {Loader::How::Names, Loader::How::Numbers}) {
        const int at = how == Loader::How::Numbers;
        Loader loader(how, found);
        const auto started = std::chrono::steady_clock::now();
        for (const std::string& name : players) loader.load(name);
        milliseconds[at] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        last[at] = loader.result(players.back());
    }
    std::printf("  %d player models over %zu headers: %.2f ms on names, %.2f ms on numbers (%.1f times faster)\n", kPlayers, found.size() - kPlayers, milliseconds[0], milliseconds[1],
                milliseconds[0] / milliseconds[1]);
    expect(last[0] == last[1] && milliseconds[1] < milliseconds[0], "the player models merge to the same bytes, in less time");
}

// ---------------------------------------------------------------------------------------------
// Our DLL with models on disk.

class ModelFolder {
public:
    ModelFolder(const Options& options, StockSetup& stock, const char* directory) : root_(options.scratch / directory) {
        std::error_code error;
        fs::remove_all(root_, error);
        fs::create_directories(root_ / "models" / "g64test");
        conform::vcall<void>(stock.files.object(), conform::M_AddSearchPath, root_.string().c_str(), "GAME", 0);
    }
    void write(const std::string& name, const MadeModel& model) const { writeBytes(name, ModelWriter(model).take()); }
    void writeBytes(const std::string& name, const std::vector<uint8_t>& bytes) const {
        std::ofstream(root_ / name, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    void remove(const std::string& name) const { fs::remove(root_ / name); }

private:
    fs::path root_;
};

std::string made(const char* name) { return std::string("models/g64test/") + name + ".mdl"; }

void testTreeOnDisk(const Options& options, StockSetup& stock, const ModelFolder& folder, int& counter) {
    // root includes near and side, near includes far, far includes deep: every level has names of the root's.
    std::map<std::string, MadeModel> tree;
    tree[made("root")] = {{{"Idle", 0, 1}, {"walk", 0x0800, 2}, {"own", 8, 3}, {"idle", 0, 4}}, {"a_idle", "a_walk"}, {{"pelvis", -1}, {"spine", 0}, {"Spine", 1}},
                          {{"eyes", 1}}, {{"yaw", -10, 10}}, {"stand"}, {made("near"), made("side"), made("late")}, {}, {}};
    tree[made("near")] = {{{"IDLE", 0, 11}, {"near", 8, 12}, {"walk", 0, 13}}, {"A_Idle", "a_near", "a_near"}, {{"SPINE", -1}, {"hand", 0}}, {{"hand", 0}}, {{"yaw", -30, 5}}, {"run"},
                          {made("far")}, {}, {}};
    tree[made("far")] = {{{"near", 0x0800, 21}, {"far", 0, 22}, {"own", 0, 23}}, {"a_far", "A_WALK"}, {{"pelvis", -1}, {"spine", 0}, {"spine", 0}}, {}, {}, {}, {made("deep")}, {}, {}};
    tree[made("deep")] = {{{"FAR", 0, 31}, {"deep", 8, 32}, {"Idle", 0, 33}}, {"a_deep", "a_far"}, {{"hand", -1}}, {}, {{"YAW", -5, 60}}, {"stand", "deep"}, {}, {}, {}};
    tree[made("side")] = {{{"deep", 0, 41}, {"side", 0, 42}}, {"a_side", "a_deep"}, {{"spine", -1}}, {}, {}, {}, {}, {}, {}};
    const MadeModel late = {{{"side", 0x0800, 51}, {"late", 8, 52}}, {"a_late"}, {{"pelvis", -1}}, {}, {}, {}, {made("far")}, {}, {}};
    for (const auto& [name, model] : tree) folder.write(name, model);
    folder.remove(made("late"));
    const std::vector<std::string> order = {made("root"), made("near"), made("far"), made("deep"), made("side"), made("late")};

    // The reference works on the same files with the DLL's handles; models it has no file for are the error model.
    const std::vector<uint8_t> errorFile = stock.files.readFile("models/error.mdl");
    const auto expected = [&](const std::vector<std::string>& loadOrder, bool lateExists) {
        std::map<std::string, std::vector<uint8_t>> images;
        std::map<std::string, std::unique_ptr<reference::ReferenceModel>> models;
        const auto handleOf = [&](const std::string& name) { return static_cast<MdlHandle>(std::find(order.begin(), order.end(), name) - order.begin()); };
        std::function<IncludedModel(const std::string&)> load = [&](const std::string& name) -> IncludedModel {
            if (!images.count(name)) {
                const bool missing = name == made("late") && !lateExists;
                std::vector<uint8_t>& image = images[name];
                image = headerImage(missing ? errorFile : ModelWriter(name == made("late") ? late : tree.at(name)).take(), handleOf(name));
                if (ByteView(image.data(), image.size()).i32(hdr::NumIncludeModels) > 0)
                    models[name] = reference::ReferenceModel::build(handleOf(name), image.data(), image.size(), [&](const char* include) { return load(include); });
            }
            return {handleOf(name), images[name].data(), images[name].size(), nullptr};
        };
        for (const std::string& name : loadOrder) load(name);
        return flattened(models.at(made("root"))->image());
    };

    const std::vector<std::string> fromRoot = {made("root")}, fromLeaves = {made("deep"), made("far"), made("side"), made("near"), made("late"), made("root")};
    for (const char* mode : {"", "0"}) {
        std::vector<uint8_t> images[2];
        int at = 0;
        for (const std::vector<std::string>& loadOrder : {fromRoot, fromLeaves}) {
            stock.world.setExtensions(nullptr, nullptr);
            OurImage ours;
            if (!bringUp(options, counter, ours, mode)) { expect(false, "our DLL did not come up for the tree on disk"); return; }
            std::vector<MdlHandle> handles;
            for (const std::string& name : order) handles.push_back(conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, name.c_str()));
            for (const std::string& name : loadOrder)
                conform::vcall<void*>(ours.mdl(), mdl::GetStudioHdr, handles[static_cast<size_t>(std::find(order.begin(), order.end(), name) - order.begin())]);
            images[at] = flattened(conform::vcall<void*>(ours.mdl(), mdl::GetVirtualModel, handles[0]));
            expect(!images[at].empty() && images[at] == expected(loadOrder, false), "a tree of four levels loaded from the %s has the reference's bytes (mode '%s')",
                   at ? "leaves" : "root", mode);
            expect(conform::vcall<bool>(ours.mdl(), mdl::IsErrorModel, handles[5]), "the include without a file is the error model");

            // The file comes with a mount: the include is refreshed as the engine does it, and the model is merged again.
            folder.write(made("late"), late);
            conform::vcall<void>(ours.mdl(), mdl::ResetErrorModelStatus, handles[5]);
            conform::vcall<void*>(ours.mdl(), mdl::GetStudioHdr, handles[5]);
            conform::vcall<void>(ours.mdl(), mdl::FlushHandle, handles[0], static_cast<int>(kFlushVirtualModel));
            expect(flattened(conform::vcall<void*>(ours.mdl(), mdl::GetVirtualModel, handles[0])) == expected(loadOrder, true) &&
                       !conform::vcall<bool>(ours.mdl(), mdl::IsErrorModel, handles[5]),
                   "after its file came the include is merged as the model it is");
            folder.remove(made("late"));
            ours.image.shutdownAndDisconnect();
            ++at;
        }
        expect(images[0] == images[1], "the order in which the tree is loaded does not show in the merged model");
    }
}

// The names of many models go to the material system one after the other, on a worker, and stop with the cache.
void testMaterialQueue(const Options& options, StockSetup& stock, const ModelFolder& folder, int& counter) {
    constexpr int kModels = 60, kTextures = 8, kDirectories = 4;
    std::vector<std::string> models, wanted;
    for (int i = 0; i < kModels; ++i) {
        MadeModel model;
        for (int t = 0; t < kTextures; ++t) model.textures.push_back("skin" + std::to_string(i) + "_" + std::to_string(t));
        for (int d = 0; d < kDirectories; ++d) model.textureDirectories.push_back("models/g64test/d" + std::to_string(d) + "/");
        for (const std::string& texture : model.textures)
            for (const std::string& directory : model.textureDirectories) wanted.push_back(directory + texture);
        models.push_back(made(("skinned" + std::to_string(i)).c_str()));
        folder.write(models.back(), model);
    }
    const auto loadAll = [&](OurImage& ours) {
        for (const std::string& name : models)
            conform::vcall<void*>(ours.mdl(), mdl::GetStudioHdr, conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, name.c_str()));
    };
    for (const char* mode : {"", "0"}) {
        FakeMaterialExt materialExt;
        stock.world.setExtensions(nullptr, &materialExt);
        OurImage ours;
        if (!bringUp(options, counter, ours, mode)) { expect(false, "our DLL did not come up for the material names"); return; }
        loadAll(ours);
        if (!*mode) materialExt.waitFor(wanted.size());
        expect(materialExt.asked() == wanted, "every name is asked for once, in the order of the models (mode '%s': %zu of %zu)", mode, materialExt.asked().size(), wanted.size());
        expect(materialExt.mostAtOnce() == 1 && materialExt.onOtherThreads(GetCurrentThreadId()) == (*mode ? 0 : wanted.size()),
               "one call at a time, %s", *mode ? "on the game thread without the job core" : "none on the game thread");
        ours.image.shutdownAndDisconnect();
    }
    {
        FakeMaterialExt materialExt;
        materialExt.holdFor = 100;   // the first call: long enough for the queue to fill and the shutdown to begin
        stock.world.setExtensions(nullptr, &materialExt);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up for the shutdown"); return; }
        loadAll(ours);
        g64dc::ext::DcStats stats;
        ours.extension->GetStats(&stats);
        ours.image.shutdownAndDisconnect();
        const size_t atShutdown = materialExt.asked().size();
        Sleep(50);
        std::printf("  shutdown with %llu names queued: %zu were asked for\n", static_cast<unsigned long long>(stats.materialsPrefetched), atShutdown);
        expect(stats.materialsPrefetched == wanted.size() && atShutdown < wanted.size() / 2, "a shutdown drops the names nobody has asked for yet");
        expect(materialExt.asked().size() == atShutdown && materialExt.mostAtOnce() <= 1, "no name is asked for after the shutdown returned");
    }
    stock.world.setExtensions(nullptr, nullptr);
}

void test(const Options& options, StockSetup& stock, int& counter) {
    section("virtual models merged on name numbers, compared with the merge on names");
    checkNameSlots();
    compareMadeUpModels();
    compareGameModels(stock.files);
    timePlayerModels(stock.files);
    const ModelFolder folder(options, stock, "made_models");
    testTreeOnDisk(options, stock, folder, counter);
    section("material names on their way to the material system");
    testMaterialQueue(options, stock, folder, counter);
    _putenv_s("G64_DC_MODE", "");
}

}   // namespace merge
