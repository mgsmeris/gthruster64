// Offline test of engine/predictioncopy.h: predictioncopytest.exe
// The field tables of the installed client.dll, copied between two buffers by the shipped function and by the rewrite.
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "predictioncopy.h"

using namespace predictioncopy;

static int g_failures;
static void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

static unsigned char* g_module;   // client.dll

template <class T> static void Poke(size_t rva, T value) { enginepatch::WriteCode(g_module + rva, &value, sizeof value); }

// ---- the tables of the known build --------------------------------------------------------------

struct KnownTable
{
    size_t rva;
    const char* className;
};
constexpr KnownTable Tables[] = {
    { 0x868498, "C_GMOD_Player" }, { 0x868AD8, "CWeaponSWEP" }, { 0x8695B8, "CWeaponPhysGun" }, { 0x87B2C0, "CBaseViewModel" },
    { 0x87AF88, "CBaseGrenade" }, { 0x895380, "C_BaseHLPlayer" }, { 0x895150, "CBaseHLCombatWeapon" }, { 0x892CD0, "CWeaponCrossbow_HL1" },
    { 0x892FC0, "CWeaponGauss" }, { 0x87C0D0, "C_BaseAnimating" }, { 0x88F830, "CSpriteTrail" }, { 0x87E1A8, "C_BaseFlex" },
};
constexpr size_t RvaPackOffsets = 0x1B27F0;     // C_BaseEntity: works out the packed offsets of a table
constexpr size_t RvaValidateChains = 0x2BC970;
constexpr size_t RvaWatchedField = 0xA336C8;   // a console variable (pwatchvar)
constexpr size_t EntityBytes = 0x8000;

static FieldTable* TableAt(size_t rva) { return reinterpret_cast<FieldTable*>(g_module + rva); }

template <class Visit>
static void ForEachField(FieldTable* table, Visit visit)
{
    for (; table; table = table->base)
    {
        const auto below = [&](const auto& self, FieldTable& of) -> void {
            for (int i = 0; i < of.count; i++)
            {
                visit(of.fields[i]);
                if (of.fields[i].type == Embedded) self(self, *of.fields[i].embedded);
            }
        };
        below(below, *table);
    }
}

// ---- the object with the script's variables -----------------------------------------------------

// One with nothing in it: the copy asks for its first and its last place, which are the same, and clears the target.
struct EmptyVariables
{
    const void* const* functions;
    int cleared;
};
struct Place
{
    void* object;
    int index;
};
static Place* PlaceOf(EmptyVariables* self, Place* place)
{
    *place = { self, 0 };
    return place;
}
static void Clear(EmptyVariables* self) { self->cleared++; }
static const void* g_variableFunctions[16];

// ---- one entity ---------------------------------------------------------------------------------

struct Side
{
    std::vector<char> bytes = std::vector<char>(EntityBytes);
    EmptyVariables variables = { g_variableFunctions, 0 };
};

static void Fill(Side& side, FieldTable* table, int layout, std::mt19937& random)
{
    for (char& byte : side.bytes) byte = static_cast<char>(random());
    // Embedded tables are gone over as part of the table that holds them.
    const auto fill = [&](const auto& self, const FieldTable& of, size_t base) -> void {
        for (int i = 0; i < of.count; i++)
        {
            const TypeDescription& field = of.fields[i];
            const size_t at = base + field.offset[layout];
            if (field.type == Embedded) self(self, *field.embedded, at);
            else if (field.type == ScriptVariables) At<EmptyVariables*>(side.bytes.data(), at) = &side.variables;
            else if (field.type == String) side.bytes[at + random() % (std::max<int>)(1, field.elements)] = 0;
        }
    };
    for (; table; table = table->base) fill(fill, *table, 0);
}

static Copier CopierFor(int choice, Side& target, int targetLayout, const Side& source, int sourceLayout)
{
    Copier copier = {};
    copier.choice = choice;
    copier.target = target.bytes.data();
    copier.source = source.bytes.data();
    copier.targetLayout = targetLayout;
    copier.sourceLayout = sourceLayout;
    copier.copies = true;
    return copier;
}

static std::vector<int> Marks(FieldTable* table)
{
    std::vector<int> marks;
    ForEachField(table, [&](const TypeDescription& field) { marks.push_back(field.overriddenIn); });
    return marks;
}

static TransferFn* Shipped() { return reinterpret_cast<TransferFn*>(g_module + TransferSite.rva); }

static bool SameCopies(FieldTable* table, std::mt19937& random)
{
    for (int round = 0; round < 40; round++)
        for (int choice : { AllFields, NotNetworkedOnly, NetworkedOnly })
            for (int targetLayout : { 0, 1 })
                for (int sourceLayout : { 0, 1 })
                {
                    Side source, shipped, ours;
                    Fill(source, table, sourceLayout, random);
                    Fill(shipped, table, targetLayout, random);
                    ours.bytes = shipped.bytes;
                    ForEachField(table, [&](TypeDescription& field) { field.overriddenIn = 0; });
                    const auto pointVariables = [&](Side& side) {
                        for (size_t at = 0; at + sizeof(void*) <= EntityBytes; at += sizeof(void*))
                            if (At<void*>(side.bytes.data(), at) == &shipped.variables) At<void*>(side.bytes.data(), at) = &side.variables;
                    };
                    pointVariables(ours);
                    const int walk = At<int>(g_module, RvaWalkNumber);

                    Copier copier = CopierFor(choice, shipped, targetLayout, source, sourceLayout);
                    const int shippedResult = g_shippedTransfer(&copier, "test", 1, table);
                    const std::vector<int> shippedMarks = Marks(table);
                    const int shippedWalk = At<int>(g_module, RvaWalkNumber);

                    At<int>(g_module, RvaWalkNumber) = walk;
                    ForEachField(table, [&](TypeDescription& field) { field.overriddenIn = 0; });
                    Copier second = CopierFor(choice, ours, targetLayout, source, sourceLayout);
                    const int ourResult = Shipped()(&second, "test", 1, table);
                    const bool sameState = ourResult == shippedResult && Marks(table) == shippedMarks && At<int>(g_module, RvaWalkNumber) == shippedWalk &&
                                           ours.variables.cleared == shipped.variables.cleared && second.target == copier.target + (ours.bytes.data() - shipped.bytes.data()) &&
                                           second.source == copier.source;
                    for (size_t at = 0; at + sizeof(void*) <= EntityBytes; at += sizeof(void*))
                        if (At<void*>(ours.bytes.data(), at) == &ours.variables) At<void*>(ours.bytes.data(), at) = &shipped.variables;
                    if (!sameState || ours.bytes != shipped.bytes) return false;
                }
    return true;
}

// What the shipped function does more than copy stays its own.
static bool LeavesOthersAlone(FieldTable* table, char* watchedEntity)
{
    std::mt19937 random(9);
    Side source, target;
    Fill(source, table, 0, random);
    Fill(target, table, 1, random);
    g_lists.clear();
    constexpr int Entity = 7;
    const auto transfer = [&](void (*change)(Copier&)) {
        Copier copier = CopierFor(AllFields, target, 1, source, 0);
        change(copier);
        Shipped()(&copier, "test", Entity, table);
        return copier.differences;
    };
    const int differences = transfer([](Copier& copier) { copier.compares = true, copier.copies = false; });
    transfer([](Copier& copier) { copier.describes = true; });
    At<int>(watchedEntity, VariableInteger) = Entity;
    transfer([](Copier&) {});
    At<int>(watchedEntity, VariableInteger) = -1;
    return differences > 0 && g_lists.empty();
}

static double Nanoseconds(FieldTable* table, TransferFn* transfer, bool emptyCaches)
{
    static std::vector<char> other(96 << 20);
    static volatile char sink;
    std::mt19937 random(5);
    Side source, target;
    Fill(source, table, 0, random);
    Fill(target, table, 1, random);
    std::vector<double> times;
    for (int round = 0; round < (emptyCaches ? 25 : 2000); round++)
    {
        if (emptyCaches)
            for (size_t i = 0; i < other.size(); i += 64) sink = other[i]++;
        Copier copier = CopierFor(AllFields, target, 1, source, 0);
        const auto start = std::chrono::steady_clock::now();
        transfer(&copier, "test", 1, table);
        times.push_back(std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count());
    }
    std::nth_element(times.begin(), times.begin() + times.size() / 2, times.end());
    return times[times.size() / 2];
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::wstring game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";
    SetDllDirectoryW((game + L"bin\\win64").c_str());
    g_module = reinterpret_cast<unsigned char*>(LoadLibraryW((game + L"garrysmod\\bin\\win64\\client.dll").c_str()));
    Check(g_module != nullptr, "client.dll loaded");
    if (!g_module) return 1;

    for (int slot : { 0x58, 0x60 }) g_variableFunctions[slot / 8] = reinterpret_cast<const void*>(&PlaceOf);
    g_variableFunctions[0x50 / 8] = reinterpret_cast<const void*>(&Clear);
    static char watchedEntity[0x80];
    At<int>(watchedEntity, VariableInteger) = -1;
    Poke(RvaWatchedEntity, static_cast<const void*>(watchedEntity));

    bool known = true;
    for (const KnownTable& table : Tables) known &= !strcmp(TableAt(table.rva)->className, table.className);
    Check(known, "the tables are where they were");
    if (!known) return 1;
    std::map<int, int> types;
    int behindPointers = 0;
    for (const KnownTable& table : Tables)
    {
        if (!TableAt(table.rva)->packedOffsetsComputed) reinterpret_cast<void (*)(void*, FieldTable*)>(g_module + RvaPackOffsets)(nullptr, TableAt(table.rva));
        if (!TableAt(table.rva)->chainsValidated) reinterpret_cast<void (*)(FieldTable*)>(g_module + RvaValidateChains)(TableAt(table.rva));
        ForEachField(TableAt(table.rva), [&](const TypeDescription& field) {
            types[field.type]++;
            behindPointers += field.type == Embedded && (field.flags & BehindPointer);
        });
    }
    printf("  INFO  fields by type:");
    for (const auto& [type, count] : types) printf(" %d:%d", type, count);
    printf(", %d tables behind pointers\n", behindPointers);

    const double before[] = { Nanoseconds(TableAt(Tables[0].rva), Shipped(), false), Nanoseconds(TableAt(Tables[0].rva), Shipped(), true) };
    const char* why = Install(g_module);
    Check(!why, why ? why : "installed over the known build");
    if (why) return 1;
    std::mt19937 random(1);
    for (const KnownTable& table : Tables)
    {
        Check(SameCopies(TableAt(table.rva), random), table.className);
        const CopyList& list = g_lists[{ TableAt(table.rva), AllFields, 1, 0 }];
        int fields = 0;
        ForEachField(TableAt(table.rva), [&](const TypeDescription&) { fields++; });
        uint32_t bytes = 0;
        for (const Step& step : list.steps) bytes += step.bytes;
        printf("  INFO  %d fields, %zu steps, %u bytes in runs, packed size %d%s\n", fields, list.steps.size(), bytes, TableAt(table.rva)->packedSize, list.shippedOnly ? ", left to the shipped function" : "");
    }
    // The name of the watched field comes from a second variable, which is empty here.
    static char watchedField[0x80];
    Poke(RvaWatchedField, static_cast<const void*>(watchedField));
    Check(LeavesOthersAlone(TableAt(Tables[9].rva), watchedEntity), "comparing, describing and a watched entity stay with the shipped function");
    const double after[] = { Nanoseconds(TableAt(Tables[0].rva), Shipped(), false), Nanoseconds(TableAt(Tables[0].rva), Shipped(), true) };
    printf("  INFO  a player saved: %.0f to %.0f ns warm, %.0f to %.0f ns with empty caches\n", before[0], after[0], before[1], after[1]);

    Check(Install(g_module) != nullptr, "not installed twice");
    Check(!Remove() && enginepatch::MatchesBuild(g_module, TransferSite) && g_lists.empty(), "removal restores the function");
    const auto last = At<unsigned char>(g_module, WalkFieldsSite.rva + 0x100);
    Poke(WalkFieldsSite.rva + 0x100, static_cast<unsigned char>(last ^ 1));
    Check(Install(g_module) != nullptr && enginepatch::MatchesBuild(g_module, TransferSite), "a changed walk is refused");
    Poke(WalkFieldsSite.rva + 0x100, last);
    puts(g_failures ? "FAILED" : "all passed");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failures ? 1 : 0);   // client.dll's exit code expects the engine
}
