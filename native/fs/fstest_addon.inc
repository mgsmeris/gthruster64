// The addon layer compared with the stock object (main slot 114) on the real game folder. Nothing is written to the game folder: the
// GMA mounted below lives in a temporary directory, and cfg/addonnomount.txt is only read (the save slot is not called).

// The record of slots 14, 31 and 32 and the node it becomes in the subscribed list (stock offsets, see addon.cpp).
struct AddonRecord {
    std::string name, cachePath, title, error;
    uint32_t size = 0, size2 = 0;
    uint64_t workshopId = 0;
    uint64_t field90 = 0, field98 = 0;
    uint32_t fieldA0 = 0;
    uint64_t fieldA8 = 0;
    uint32_t fieldB0 = 0;
    uint8_t flagB4 = 0, flagB5 = 0, flagB6 = 0, flagB7 = 0, flagB8 = 0;
};

struct AddonObjectView {
    void** object;

    template <class R, class... A>
    R call(int slot, A... args) const { return reinterpret_cast<R (*)(void*, A...)>((*reinterpret_cast<void***>(object))[slot])(object, args...); }

    // The list at `offset` of the object: its element count and the nodes in order.
    size_t listSize(size_t offset) const { return reinterpret_cast<size_t*>(reinterpret_cast<char*>(object) + offset)[1]; }
    std::vector<char*> nodes(size_t offset) const {
        char** head = *reinterpret_cast<char***>(reinterpret_cast<char*>(object) + offset);
        std::vector<char*> result;
        for (char** at = reinterpret_cast<char**>(head[0]); at != head; at = reinterpret_cast<char**>(at[0])) result.push_back(reinterpret_cast<char*>(at));
        return result;
    }
};

std::string addonNodeText(const char* node, size_t offset) { return *reinterpret_cast<const std::string*>(node + offset); }

void compareAddon(const SubsystemContext& context) {
    section("Addon layer compared with the stock object");
    const AddonObjectView stock{context.stockApi.callMain<void**>(slot::GetAddonSystem)};
    const AddonObjectView ours{context.oursApi.callMain<void**>(slot::GetAddonSystem)};
    const AddonObjectView* const both[] = {&stock, &ours};
    const auto same = [&](const char* what, auto&& probe) {
        const auto fromStock = probe(stock);
        const auto fromOurs = probe(ours);
        expect(fromStock == fromOurs, std::string("Addon: ") + what);
        if constexpr (std::is_same_v<std::remove_cv_t<decltype(fromStock)>, std::string>)
            if (fromStock != fromOurs) printf("    stock: %s\n    ours:  %s\n", fromStock.c_str(), fromOurs.c_str());
    };

    // The lists start empty and the plain accessors agree.
    same("the subscribed list starts empty", [](const AddonObjectView& view) { return view.listSize(0x48); });
    same("the details list starts empty", [](const AddonObjectView& view) { return view.listSize(0x58); });
    same("the mounted id list starts empty", [](const AddonObjectView& view) { return view.listSize(0x68); });
    same("slot 20 reports no pending job", [](const AddonObjectView& view) { return view.call<bool>(20); });
    same("slot 29 starts false", [](const AddonObjectView& view) { return view.call<bool>(29); });
    for (const AddonObjectView* view : both) view->call<void>(10, reinterpret_cast<void*>(0x1234));
    same("slot 11 returns what slot 10 stored", [](const AddonObjectView& view) { return view.call<void*>(11); });
    for (const AddonObjectView* view : both) view->call<void>(10, static_cast<void*>(nullptr));

    // The do-not-mount set: an id is mounted until it is switched off. Slot 3 loads cfg/addonnomount.txt on its first call.
    for (const uint64_t id : {uint64_t{0}, uint64_t{1}, uint64_t{4000}, uint64_t{123456789012}})
        same("slot 3 mounts an unknown id", [&](const AddonObjectView& view) { return view.call<bool>(3, id); });
    for (const AddonObjectView* view : both) view->call<void>(4, uint64_t{4000}, false);
    same("slot 4 switches an id off", [](const AddonObjectView& view) { return view.call<bool>(3, uint64_t{4000}); });
    same("another id stays on", [](const AddonObjectView& view) { return view.call<bool>(3, uint64_t{4001}); });
    for (const AddonObjectView* view : both) view->call<void>(4, uint64_t{4000}, true);
    same("slot 4 switches it on again", [](const AddonObjectView& view) { return view.call<bool>(3, uint64_t{4000}); });

    // Subscriptions: appended in order, an id replaces its earlier record, IsKnown follows the list.
    AddonRecord first;
    first.name = "addons/first.gma";
    first.cachePath = "cache/workshop/111.gma";
    first.title = "No info about this addon from Steam";
    first.workshopId = 111;
    first.flagB7 = 1;
    AddonRecord second = first;
    second.name = "addons/second.gma";
    second.cachePath = "cache/workshop/222.gma";
    second.title = "A title that is longer than the small string buffer of the standard string";
    second.workshopId = 222;
    for (const AddonObjectView* view : both) {
        view->call<void>(14, &first);
        view->call<void>(14, &second);
    }
    same("two subscriptions are listed", [](const AddonObjectView& view) { return view.listSize(0x48); });
    same("IsKnown finds the first id", [](const AddonObjectView& view) { return view.call<bool>(12, uint64_t{111}); });
    same("IsKnown finds the second id", [](const AddonObjectView& view) { return view.call<bool>(12, uint64_t{222}); });
    same("IsKnown does not find another id", [](const AddonObjectView& view) { return view.call<bool>(12, uint64_t{333}); });
    const auto describe = [](const AddonObjectView& view) {
        std::string text;
        for (const char* node : view.nodes(0x48))
            text += addonNodeText(node, 0x10) + "|" + addonNodeText(node, 0x30) + "|" + addonNodeText(node, 0x50) + "|" + addonNodeText(node, 0x70) + "|" +
                    std::to_string(*reinterpret_cast<const uint64_t*>(node + 0x98)) + "|" + std::to_string(static_cast<int>(node[0xc4])) + std::to_string(static_cast<int>(node[0xc5])) +
                    std::to_string(static_cast<int>(node[0xc6])) + std::to_string(static_cast<int>(node[0xc7])) + ";";
        return text;
    };
    same("the subscribed nodes carry the record fields", describe);

    first.title = "replaced";
    for (const AddonObjectView* view : both) view->call<void>(14, &first);
    same("a record with a known id replaces the old one", describe);
    same("and keeps the count", [](const AddonObjectView& view) { return view.listSize(0x48); });

    for (const AddonObjectView* view : both) view->call<void>(28);
    same("slot 28 drops the placeholder text", describe);

    AddonRecord details = first;
    details.flagB7 = 0;
    for (const AddonObjectView* view : both) view->call<void>(32, &details);
    same("slot 32 updates the flags of the subscription with the id", describe);
    details.flagB7 = 1;
    for (const AddonObjectView* view : both) view->call<void>(31, &details);
    same("slot 31 updates the flags and marks a mount pending", describe);
    same("slot 29 reports the pending mount", [](const AddonObjectView& view) { return view.call<bool>(29); });
    for (const AddonObjectView* view : both) view->call<void>(30);

    // Mount: a GMA in a temporary folder. The stock addon layer indexes it, ours mounts it as a pack; both serve its files.
    const fs::path folder = fs::temp_directory_path() / ("g64addon" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(folder);
    const std::string lua = "print('addon')\n";
    const fs::path pack = folder / "addon.gma";
    writeFile(pack, fixtures::buildGma({{"lua/autorun/g64addon_test.lua", lua}, {"materials/g64addon/a.vmt", "\"UnlitGeneric\"\n{\n}\n"}}));
    writeFile(folder / "broken.gma", "GMADnot an addon");
    const std::string packPath = pack.string();

    using Mount = bool (*)(void*, const std::string&, std::vector<std::string>*, uint64_t, void*, int);
    const auto mount = [&](const AddonObjectView& view, const std::string& path, std::vector<std::string>* result, uint64_t id, int mode) {
        return reinterpret_cast<Mount>((*reinterpret_cast<void***>(view.object))[2])(view.object, path, result, id, nullptr, mode);
    };
    const char* const probe = "lua/autorun/g64addon_test.lua";

    expect(!mount(stock, std::string(), nullptr, 0, 2) && !mount(ours, std::string(), nullptr, 0, 2), "Addon: an empty path is not mounted");
    same("a missing file is not mounted", [&](const AddonObjectView& view) { return mount(view, (folder / "missing.gma").string(), nullptr, 0, 2); });
    same("a broken pack is not mounted", [&](const AddonObjectView& view) { return mount(view, (folder / "broken.gma").string(), nullptr, 0, 2); });

    // The stock Mount waits for the Steam client when it mounts a real file, so it cannot run in this process: the checks below hold our
    // object to the behaviour recovered from the stock body (see docs/fs-rewrite.md).
    // The block is filled by the allocator of our DLL: it is left allocated, as the test executable has another heap.
    std::vector<std::string>& block = *new std::vector<std::string>();
    expect(mount(ours, packPath, &block, 0, 2), "Addon: the GMA mounts");
    expectText(context.oursApi.readAll(probe, "GAME"), lua, "Addon: a file of the mounted addon reads back");
    const auto holds = [&](const char* name) {
        for (const std::string& entry : block)
            if (entry.find(name) != std::string::npos) return true;
        return false;
    };
    expect(holds("g64addon_test.lua") && holds("a.vmt"), "Addon: the result block names the files of the addon");

    // Mounted again: mode 1 ignores it, any other mode mounts it again.
    expect(mount(ours, packPath, nullptr, 0, 1), "Addon: mode 1 ignores an addon that is mounted already and reports success");
    expect(mount(ours, packPath, nullptr, 0, 2), "Addon: mode 2 mounts it again");
    expectText(context.oursApi.readAll(probe, "GAME"), lua, "Addon: the file is still served after the second mount");

    // A workshop path carries the id of the addon, and an unmount by id removes it.
    const fs::path workshopFolder = folder / "workshop" / "content" / "4000" / "424242";
    fs::create_directories(workshopFolder);
    const fs::path workshopPack = workshopFolder / "424242_legacy.bin.gma";
    fs::copy_file(pack, workshopPack, fs::copy_options::overwrite_existing);
    expect(mount(ours, workshopPack.string(), nullptr, 0, 2), "Addon: a workshop path mounts");
    ours.call<void>(17, uint64_t{424242}, "test");
    expectText(context.oursApi.readAll(probe, "GAME"), lua, "Addon: an unmount by id leaves the other mount alone");

    // Fonts (stock 51630 and client 689F0). The client lists resource/fonts/*.ttf under "workshop" and loads only the GAME fonts
    // missing from that list, then the copies under cache/workshop/resource/fonts: an addon's font must be listed under
    // "workshop" and copied out, or Windows is asked to load a font from inside the pack. The copies go to a scratch MOD path
    // put ahead of the game folder's, so nothing is written to the game folder.
    {
        const fs::path writeRoot = folder / "mod";
        fs::create_directories(writeRoot);
        context.oursApi.addSearchPath(writeRoot.string(), "MOD", AddType::ToHead);
        const std::string font(1500, 'f'), gamemodeFont = "gamemode font";
        const fs::path fontPack = folder / "fonts.gma";
        writeFile(fontPack, fixtures::buildGma({{"resource/fonts/g64addonfont.ttf", font},
                                                {"gamemodes/g64gm/content/resource/fonts/g64gmfont.ttf", gamemodeFont},
                                                {"materials/g64fonts/a.vmt", "x"}}));
        expect(mount(ours, fontPack.string(), nullptr, 0, 2), "Addon: a pack with fonts mounts");
        const auto listed = [&](const char* pathId) {
            const std::vector<std::string> names = context.oursApi.list("resource/fonts/*.ttf", pathId);
            return std::find(names.begin(), names.end(), "g64addonfont.ttf") != names.end();
        };
        expect(listed("workshop") && listed("GAME"), "Addon: the font is listed under workshop as under GAME, so the client skips it");
        const fs::path copy = writeRoot / "cache" / "workshop" / "resource" / "fonts" / "g64addonfont.ttf";
        const fs::path gamemodeCopy = writeRoot / "cache" / "workshop" / "resource" / "fonts" / "g64gmfont.ttf";
        expect(fs::exists(copy) && fs::file_size(copy) == font.size(), "Addon: the font is copied to cache/workshop/resource/fonts");
        expect(fs::exists(gamemodeCopy) && fs::file_size(gamemodeCopy) == gamemodeFont.size(),
               "Addon: a gamemode's font is copied without its gamemodes/<name>/content/ part");
        expect(!fs::exists(writeRoot / "cache" / "workshop" / "materials"), "Addon: a file that is no font stays in the pack");
        const std::string local = context.oursApi.fullPath("cache/workshop/resource/fonts/g64addonfont.ttf", "MOD");
        expect(local.find("g64addonfont.ttf") != std::string::npos && local.find(".gma") == std::string::npos,
               "Addon: the copy's local path is a loose file Windows can load");
        // A copy of the same size is left alone: a second mount writes nothing.
        std::error_code noTime;
        const auto stamp = fs::last_write_time(copy, noTime);
        expect(mount(ours, fontPack.string(), nullptr, 0, 2) && !noTime && fs::last_write_time(copy, noTime) == stamp,
               "Addon: a copy of the same size is not written again");
        ours.call<bool>(0);
        expect(!listed("workshop"), "Addon: unmounting takes the font out of the workshop list too");
        context.oursApi.callMain<bool>(slot::RemoveSearchPath, writeRoot.string().c_str(), "MOD");
    }

    // Slot 0 forgets every mounted addon.
    ours.call<bool>(0);
    expect(!context.oursApi.exists(probe, "GAME"), "Addon: slot 0 unmounts the addons");

    closeCachedFolders();
    std::error_code ignored;
    fs::remove_all(folder, ignored);
}
