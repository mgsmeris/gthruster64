// The GameDepot object compared with the stock one (main slot 116). The stock object cannot run its Refresh slot without Steam, so its
// list is built by the stock function that Refresh calls first (RVA 51D0); everything after that is the slot code of both DLLs.
// cfg/mountdepots.txt of the game folder is read, never written: the file exists, so neither Refresh writes it.

struct DepotView {
    char* object;

    template <class R, class... A>
    R call(int slot, A... args) const { return reinterpret_cast<R (*)(void*, A...)>((*reinterpret_cast<void***>(object))[slot])(object, args...); }

    std::vector<char*> nodes() const {
        char** head = *reinterpret_cast<char***>(object + 8);
        std::vector<char*> result;
        for (char** at = reinterpret_cast<char**>(head[0]); at != head; at = reinterpret_cast<char**>(at[0])) result.push_back(reinterpret_cast<char*>(at));
        return result;
    }
};

// The text of every field of a node that the callers read, the extra folders included.
std::string depotNodeText(const char* node) {
    const char* payload = node + 0x10;
    std::string text = std::to_string(*reinterpret_cast<const uint32_t*>(payload)) + "|" + *reinterpret_cast<const std::string*>(payload + 8) + "|" +
                       *reinterpret_cast<const std::string*>(payload + 0x28) + "|pak01=" + std::to_string(payload[0x49]) + "|fallback=" + std::to_string(payload[0x4c]);
    const char* const extrasHead = *reinterpret_cast<const char* const*>(payload + 0x50);
    for (const char* at = *reinterpret_cast<const char* const*>(extrasHead); at != extrasHead; at = *reinterpret_cast<const char* const*>(at))
        text += "|+" + *reinterpret_cast<const std::string*>(at + 0x10);
    return text;
}

std::string depotMountedFlags(const DepotView& view) {
    std::string flags;
    for (const char* node : view.nodes()) flags += node[0x10 + 0x48] ? '1' : '0';
    return flags;
}

void compareGameDepot(const SubsystemContext& context) {
    section("GameDepot compared with the stock object");
    const DepotView stock{context.stockApi.callMain<char*>(slot::GetGameDepotSystem)};
    const DepotView ours{context.oursApi.callMain<char*>(slot::GetGameDepotSystem)};

    constexpr size_t kBuildDepotTableRva = 0x51D0;
    reinterpret_cast<void (*)(void*)>(reinterpret_cast<char*>(context.stock.handle) + kBuildDepotTableRva)(stock.object + 8);
    ours.call<void>(1);

    const std::vector<char*> stockNodes = stock.nodes();
    const std::vector<char*> oursNodes = ours.nodes();
    expectEqual(oursNodes.size(), stockNodes.size(), "the depot list has as many entries as the stock one");
    expectEqual(reinterpret_cast<size_t*>(ours.object + 8)[1], reinterpret_cast<size_t*>(stock.object + 8)[1], "the list's element count");
    for (size_t index = 0; index < std::min(stockNodes.size(), oursNodes.size()); ++index)
        expectText(depotNodeText(oursNodes[index]), depotNodeText(stockNodes[index]), "depot entry " + std::to_string(index));
    printf("  %zu depots\n", oursNodes.size());

    // Steam is not running here: nothing is owned or installed, in both objects.
    for (size_t index = 0; index < std::min(stockNodes.size(), oursNodes.size()); ++index)
        expect(oursNodes[index][0x10 + 0x4a] == 0 && oursNodes[index][0x10 + 0x4b] == 0, "no depot is owned or installed without Steam");

    // The mounted flags after Refresh come from cfg/mountdepots.txt: the keys with a value other than zero.
    const std::string selectionText = context.stockApi.readAll("cfg/mountdepots.txt", "DEFAULT_WRITE_PATH");
    std::set<std::string> selected;
    const std::regex keyValue("\"([^\"]+)\"\\s+\"([^\"]*)\"");
    for (std::sregex_iterator entry(selectionText.begin(), selectionText.end(), keyValue), end; entry != end; ++entry)
        if (std::atoi((*entry)[2].str().c_str()) != 0) selected.insert((*entry)[1].str());
    std::string expected;
    for (const char* node : stockNodes) expected += selected.count(*reinterpret_cast<const std::string*>(node + 0x10 + 0x28)) ? '1' : '0';
    expectText(depotMountedFlags(ours), expected, "the mounted flags come from cfg/mountdepots.txt");

    // SetMounted (slot 3) and MarkMounted (slot 4), and the change counter, on identical states.
    for (const DepotView* view : {&stock, &ours})
        for (const char* node : view->nodes()) view->call<void>(3, *reinterpret_cast<const uint32_t*>(node + 0x10), false);
    expectEqual(ours.call<int>(6), stock.call<int>(6), "the change count after deselecting everything");
    expectText(depotMountedFlags(ours), depotMountedFlags(stock), "the flags after deselecting everything");
    for (const DepotView* view : {&stock, &ours}) {
        view->call<void>(3, uint32_t{440}, true);
        view->call<void>(3, uint32_t{440}, true);
        view->call<void>(3, uint32_t{999999}, true);
    }
    expectEqual(ours.call<int>(6), stock.call<int>(6), "selecting an app id counts once, an unknown id not at all");
    expectText(depotMountedFlags(ours), depotMountedFlags(stock), "the flags after SetMounted");
    for (const char* name : {"tf", "cstrike", "hl2", "TF", "left4dead2", "", "nonexistent", "hl2 "}) {
        const std::string argument = name;
        for (const DepotView* view : {&stock, &ours}) view->call<void>(4, &argument);
        expectText(depotMountedFlags(ours), depotMountedFlags(stock), std::string("MarkMounted \"") + name + "\"");
    }
    expectEqual(ours.call<int>(6), stock.call<int>(6), "MarkMounted does not count as a change");
    expect(ours.call<void*>(5) == ours.object + 8 && stock.call<void*>(5) == stock.object + 8, "slot 5 returns the list embedded at +8");
}
