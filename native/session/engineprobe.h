// What the session recorder reads from engine.dll and client.dll: network totals, whether the menu is open, players, entities, the
// player's place. Read on the game thread between frames, through the engine's public interfaces and a few fields; every method and
// field is checked against the known build (Dec 2026) first. What does not match, or cannot be read later, is left out by itself and told
// to whoever records (Source, sources.h); the rest goes on.
//
// One write: the engine's handler for entity updates (engine.dll rva 218260: it takes the client state and the message, reads no other
// register, and returns a bool) is counted and timed through its slot in CClientState's message table. It is called once per message,
// at once, with the same two arguments, and its result is handed back.
#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include "../engine/patch.h"
#include "recorder.h"

namespace session
{
class EngineProbe
{
public:
    // `refuse`: why nothing comes from a source; null: it is in place. `updating` is called right before (true) and after (false) the
    // engine applies an entity update. Both on the game thread.
    using RefuseFn = void (*)(Source source, const char* reason);
    using UpdatingFn = void (*)(bool begins);
    EngineProbe(RefuseFn refuse, UpdatingFn updating) : refuse_(refuse) { updating_ = updating; }

    static constexpr Source Sources[] = { Source::Network, Source::EntityUpdates, Source::EntityCounts, Source::Place, Source::TickRate, Source::MenuState };

    // Game thread, every frame.
    void Totals(FrameTotals& out)
    {
        if (!resolved_ && ++asked_ % AskEveryFrames == 1) Resolve();
        if (!resolved_) return;
        if (!Try([&] { ReadNetwork(out); })) { channelTable_ = nullptr; refuse_(Source::Network, ReadingFailed); }
        if (!Try([&] { out.menuOpen = vgui_ && Method<bool (*)(void*)>(vgui_, SlotMenuVisible)(vgui_); })) { vgui_ = nullptr; refuse_(Source::MenuState, ReadingFailed); }
        if (!Try([&] { CountEntities(); })) 
        {
            entities_ = nullptr;
            placeWanted_ = false;
            refuse_(Source::EntityCounts, ReadingFailed);
            refuse_(Source::Place, ReadingFailed);
        }
        out.entityPackets = packets_; out.entityUpdates = updates_;
    }
    // Game thread, once a second.
    void Around(Surroundings& out)
    {
        if (!resolved_) return;
        if (!Try([&] { ReadConnection(out); })) { channelTable_ = nullptr; refuse_(Source::Network, ReadingFailed); }
        if (!Try([&] { ReadClock(out); })) { globals_ = nullptr; refuse_(Source::TickRate, ReadingFailed); }
        if (!Try([&] { ReadPlace(out); })) { placeWanted_ = false; refuse_(Source::Place, ReadingFailed); }
        out.players = counted_.players; out.entities = counted_.entities; out.npcs = counted_.npcs; out.props = counted_.props;
        beginCount_ = true;
    }
    // Game thread: the engine's own handler back in its slot.
    void Remove()
    {
        if (!updatesSlot_ || *updatesSlot_ != reinterpret_cast<void*>(&CountUpdates)) return;
        void* const stock = reinterpret_cast<void*>(stockUpdates_);
        enginepatch::WriteCode(updatesSlot_, &stock, sizeof stock);
        updatesSlot_ = nullptr;
    }

private:
    static constexpr uint32_t AskEveryFrames = 64;
    static constexpr char ReadingFailed[] = "reading it from the game failed", OtherBuild[] = "engine.dll or client.dll differs from the known build";
    // False when it read where nothing is.
    template <typename Fn> static bool Try(const Fn& read)
    {
        __try { read(); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    // engine.dll
    static constexpr int SlotLocalPlayer = 12, SlotMaxClients = 21, SlotNetChannel = 72;            // VEngineClient015
    static constexpr int SlotMenuVisible = 2;                                                       // VEngineVGui001
    static constexpr enginepatch::FunctionSite MenuVisible{ 0x24AAE0, 0x2C, 0x67332F3F50C34092 };
    static constexpr size_t RvaNetChannelTable = 0x3E99C0;                                          // CNetChan's
    static constexpr int SlotAddress = 1, SlotLoopback = 6;
    static constexpr size_t FlowSize = 0x1030, OffLatency = 0x6BC, OffTotalBytes = 0x6C8;           // CNetChan's figures per direction
    static constexpr int Outgoing = 0, Incoming = 1;
    static constexpr size_t RvaUpdatesSlot = 0x3BD588 + 23 * sizeof(void*);                         // CClientState::ProcessPacketEntities
    static constexpr enginepatch::FunctionSite ProcessUpdates{ 0x218260, 0xA4, 0x90C9A259471089BD };
    static constexpr size_t OffUpdatedEntries = 0x24;                                               // SVC_PacketEntities
    // client.dll
    static constexpr size_t RvaEntityListTable = 0x6C6960, RvaStoreGlobals = 0x20798B, RvaGlobals = 0x8818F8;
    static constexpr int SlotNetworkable = 0, SlotHighestIndex = 6;                                 // IClientEntityList
    static constexpr int SlotUnknown = 0, SlotClass = 2, SlotDormant = 8;                           // IClientNetworkable
    static constexpr int SlotAbsOrigin = 9;                                                         // IClientEntity
    static constexpr size_t OffTickInterval = 0x28;    // the game's CGlobalVarsBase: its times are doubles, unlike the SDK's
    static constexpr size_t OffClassName = 0x10;                                                    // ClientClass::m_pNetworkName

    template <typename T> static T At(const void* p, size_t offset)
    {
        T value;
        memcpy(&value, static_cast<const unsigned char*>(p) + offset, sizeof value);
        return value;
    }
    template <typename Fn> static Fn Method(const void* object, int slot) { return reinterpret_cast<Fn>(At<void**>(object, 0)[slot]); }
    // Bytes as hex pairs, "??" for any.
    static bool Has(const void* code, const char* bytes)
    {
        const auto* c = static_cast<const unsigned char*>(code);
        const auto nibble = [](char h) { return h <= '9' ? h - '0' : h - 'A' + 10; };
        for (; *bytes; bytes += 2, c++)
            if (*bytes != '?' && *c != nibble(bytes[0]) * 16 + nibble(bytes[1])) return false;
        return true;
    }
    static void* Interface(HMODULE m, const char* name)
    {
        const auto create = reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(m, "CreateInterface"));
        return create ? create(name, nullptr) : nullptr;
    }

    void Resolve()
    {
        const HMODULE engineDll = GetModuleHandleW(L"engine.dll"), clientDll = GetModuleHandleW(L"client.dll");
        if (!engineDll || !clientDll) return;
        resolved_ = true;
        auto* const engine = reinterpret_cast<unsigned char*>(engineDll);
        auto* const client = reinterpret_cast<unsigned char*>(clientDll);
        engine_ = Interface(engineDll, "VEngineClient015");
        if (engine_ && !(Has(Method<void*>(engine_, SlotLocalPlayer), "8B05????????FFC0C3") && Has(Method<void*>(engine_, SlotMaxClients), "8B05????????C3") &&
                         Has(Method<void*>(engine_, SlotNetChannel), "488B05????????C3")))
            engine_ = nullptr;
        const auto* const channelTable = reinterpret_cast<void* const*>(engine + RvaNetChannelTable);
        if (engine_ && Has(channelTable[SlotAddress], "4881C1C400000033D2E9") && Has(channelTable[SlotLoopback], "4881C1C4000000E9") &&
            Has(channelTable[10], "4863C24869D030100000F30F10840ABC060000C3") && Has(channelTable[15], "4863C24869D0301000008B840AC8060000C3"))
            channelTable_ = channelTable;
        refuse_(Source::Network, channelTable_ ? nullptr : OtherBuild);

        vgui_ = Interface(engineDll, "VEngineVGui001");
        if (vgui_ && !(Method<unsigned char*>(vgui_, SlotMenuVisible) == engine + MenuVisible.rva && enginepatch::MatchesBuild(engine, MenuVisible))) vgui_ = nullptr;
        refuse_(Source::MenuState, vgui_ ? nullptr : OtherBuild);

        void** const slot = reinterpret_cast<void**>(engine + RvaUpdatesSlot);
        void* const hook = reinterpret_cast<void*>(&CountUpdates);
        if (*slot == engine + ProcessUpdates.rva && enginepatch::MatchesBuild(engine, ProcessUpdates))
        {
            stockUpdates_ = reinterpret_cast<UpdatesFn>(*slot);
            if (enginepatch::WriteCode(slot, &hook, sizeof hook)) updatesSlot_ = slot;
        }
        refuse_(Source::EntityUpdates, updatesSlot_ ? nullptr : "the engine's handler differs from the known build, or something else is in its slot");

        entities_ = Interface(clientDll, "VClientEntityList003");
        if (entities_ && !(At<unsigned char*>(entities_, 0) == client + RvaEntityListTable && Has(Method<void*>(entities_, SlotNetworkable), "81FAFF1F0000770C") &&
                           Has(Method<void*>(entities_, SlotHighestIndex), "8B4134C3")))
            entities_ = nullptr;
        refuse_(Source::EntityCounts, entities_ ? nullptr : OtherBuild);
        placeWanted_ = engine_ && entities_;
        refuse_(Source::Place, placeWanted_ ? nullptr : OtherBuild);
        if (Has(client + RvaStoreGlobals, "48891D669F6700")) globals_ = reinterpret_cast<const unsigned char* const*>(client + RvaGlobals);
        refuse_(Source::TickRate, globals_ ? nullptr : OtherBuild);
    }
    void* Channel() const
    {
        if (!engine_ || !channelTable_) return nullptr;
        void* const channel = Method<void* (*)(void*)>(engine_, SlotNetChannel)(engine_);
        return channel && At<void* const*>(channel, 0) == channelTable_ ? channel : nullptr;
    }
    void ReadNetwork(FrameTotals& out)
    {
        // The channel counts in 32 bits and starts over with every connection.
        void* const channel = Channel();
        const uint32_t in = channel ? At<uint32_t>(channel, OffTotalBytes + Incoming * FlowSize) : 0, sent = channel ? At<uint32_t>(channel, OffTotalBytes) : 0;
        if (channel == channel_ && in >= in_) { netIn_ += in - in_; netOut_ += sent - out_; }
        channel_ = channel; in_ = in; out_ = sent;
        out.netIn = netIn_; out.netOut = netOut_;
    }
    void ReadConnection(Surroundings& out) const
    {
        if (void* const channel = Channel())
        {
            out.pingMs = uint32_t((std::max)(0.0f, At<float>(channel, OffLatency)) * 1000 + 0.5f);
            if (!Method<bool (*)(void*)>(channel, SlotLoopback)(channel))
                if (const char* const address = Method<const char* (*)(void*)>(channel, SlotAddress)(channel)) strncpy_s(out.address, address, _TRUNCATE);
        }
        if (engine_) out.maxPlayers = uint32_t(Method<int (*)(void*)>(engine_, SlotMaxClients)(engine_));
    }
    void ReadClock(Surroundings& out) const
    {
        if (const unsigned char* const globals = globals_ ? *globals_ : nullptr)
        {
            const double interval = At<double>(globals, OffTickInterval);
            if (interval > 0.001 && interval < 1) out.tickRate = uint32_t(1 / interval + 0.5);
        }
    }
    void ReadPlace(Surroundings& out)
    {
        if (placeWanted_)
            if (void* const player = Networkable(Method<int (*)(void*)>(engine_, SlotLocalPlayer)(engine_)))
            {
                // C_BaseEntity::GetAbsOrigin hands out one of two vectors: another place, when its flag is set, or the entity's own, which it
                // brings up to date first. The vector is read, the method is not called.
                const void* const entity = Method<void* (*)(void*)>(player, SlotUnknown)(player);
                const auto* const code = Method<const unsigned char*>(entity, SlotAbsOrigin);
                if (Has(code, "40534883EC2080B9????????00488BD9740D488D81????????4883C4205BC3E8????????488D83????????"))
                {
                    const bool moved = At<uint8_t>(entity, At<uint32_t>(code, 8)) != 0;
                    const size_t vector = At<uint32_t>(code, moved ? 21 : 39);
                    for (size_t axis = 0; axis < 3; axis++)
                        out.place[axis] = int32_t(std::lround(At<float>(entity, vector + axis * sizeof(float)) / PlaceSteps));
                }
                else
                {
                    placeWanted_ = false;
                    refuse_(Source::Place, OtherBuild);
                }
            }
    }

    // ---- entities: a part of the list per frame, so that no frame has them all

    struct Counts { uint32_t players = 0, entities = 0, npcs = 0, props = 0; };
    enum class Kind : uint8_t { Other, Player, Npc, Prop };
    static constexpr int IndicesPerFrame = 32;
    static constexpr float PlaceSteps = 256;

    void* Networkable(int index) const { return Method<void* (*)(void*, int)>(entities_, SlotNetworkable)(entities_, index); }
    void CountEntities()
    {
        if (!entities_) return;
        if (next_ < 0)
        {
            if (!beginCount_) return;
            beginCount_ = false;
            next_ = 0;
            counting_ = {};
        }
        const int highest = Method<int (*)(void*)>(entities_, SlotHighestIndex)(entities_);
        const int end = (std::min)(next_ + IndicesPerFrame, highest + 1);
        for (; next_ < end; next_++)
        {
            void* const networkable = Networkable(next_);
            if (!networkable || Method<bool (*)(void*)>(networkable, SlotDormant)(networkable)) continue;
            counting_.entities++;
            switch (KindOfClass(Method<const void* (*)(void*)>(networkable, SlotClass)(networkable)))
            {
            case Kind::Player: counting_.players++; break;
            case Kind::Npc: counting_.npcs++; break;
            case Kind::Prop: counting_.props++; break;
            case Kind::Other: break;
            }
        }
        if (next_ > highest) { counted_ = counting_; next_ = -1; }
    }
    Kind KindOfClass(const void* clientClass)
    {
        if (!clientClass) return Kind::Other;
        KnownClass& known = classes_[reinterpret_cast<uintptr_t>(clientClass) / 16 % std::size(classes_)];
        if (known.clientClass != clientClass)
        {
            const char* const name = At<const char*>(clientClass, OffClassName);
            const Kind kind = !name ? Kind::Other
                              : strstr(name, "Player") && !strstr(name, "Resource") ? Kind::Player
                              : !strncmp(name, "CNPC_", 5) || !strcmp(name, "CAI_BaseNPC") || strstr(name, "NextBot") ? Kind::Npc
                              : strstr(name, "Prop") ? Kind::Prop : Kind::Other;
            known = { clientClass, kind };
        }
        return known.kind;
    }
    struct KnownClass { const void* clientClass; Kind kind; };

    // ---- entity updates

    using UpdatesFn = bool (*)(void* handler, void* message);
    static bool CountUpdates(void* handler, void* message)
    {
        packets_++;
        updates_ += At<uint32_t>(message, OffUpdatedEntries);
        const Updating told;
        return stockUpdates_(handler, message);
    }
    // Ends also when the engine leaves its handler by an exception.
    struct Updating
    {
        Updating() { updating_(true); }
        ~Updating() { updating_(false); }
        Updating(const Updating&) = delete;
        Updating& operator=(const Updating&) = delete;
    };
    static inline UpdatingFn updating_ = nullptr;
    static inline UpdatesFn stockUpdates_ = nullptr;        // kept after Remove: a call may be on its way through CountUpdates
    static inline uint64_t packets_ = 0, updates_ = 0;      // game thread

    const RefuseFn refuse_;
    bool resolved_ = false, placeWanted_ = false;
    uint32_t asked_ = 0;
    void *engine_ = nullptr, *vgui_ = nullptr, *entities_ = nullptr;
    void* const* channelTable_ = nullptr;
    const unsigned char* const* globals_ = nullptr;
    void** updatesSlot_ = nullptr;
    void* channel_ = nullptr;
    uint32_t in_ = 0, out_ = 0;
    uint64_t netIn_ = 0, netOut_ = 0;
    int next_ = -1;
    bool beginCount_ = true;
    Counts counting_, counted_;
    KnownClass classes_[256] = {};
};
}
