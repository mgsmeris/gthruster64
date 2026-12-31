// Offline test of engine/sequencerate.h and engine/posenames.h: sequencetest.exe
// Made-up models, alone and as part of a merged model, asked by the installed client.dll's own functions and by the rewritten ones.
#include <windows.h>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "posenames.h"
#include "sequencerate.h"

using enginepatch::At;

static int g_failures;
static void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

static unsigned char* g_module;   // client.dll

template <class T> static void Poke(size_t rva, T value) { enginepatch::WriteCode(g_module + rva, &value, sizeof value); }

constexpr int Sequences = 64, Animations = 200, Parameters = 12;
constexpr int SequencesAt = 0x200, SequenceBytes = 0xD4, BlendsAt = 0x4000, AnimationsAt = 0x5000, AnimationBytes = 0x64, ParametersAt = 0xA800, ParameterBytes = 20, NamesAt = 0xB000;
constexpr int SharedGroupBytes = 0xE8;
static const char* const Names[Parameters] = { "body_pitch", "body_yaw", "spine_yaw", "head_pitch", "head_yaw", "aim_yaw", "aim_pitch", "Move_Yaw", "move_x", "move_y", "vehicle_steer", "breathing" };

// One model file in memory, its CStudioHdr, and a merged list that has the same file as its only part, in another order.
struct TestModel
{
    std::vector<char> file = std::vector<char>(0xC000);
    alignas(void*) char model[0x200] = {}, merged[0x200] = {};
    alignas(void*) char shared[0x100] = {}, group[SharedGroupBytes] = {};
    const char* files[1] = {};
    int loads = 1;
    struct { int flags, activity, group, index; } sharedSequences[Sequences];
    struct { int group, index; } sharedAnimations[Animations], sharedParameters[Parameters];
    int animationOf[Animations], parameterOf[Parameters];

    explicit TestModel(std::mt19937& random)
    {
        const auto put = [this](size_t at, auto value) { memcpy(&file[at], &value, sizeof value); };
        put(0x08, static_cast<int>(random()));
        put(0xB4, Animations); put(0xB8, AnimationsAt);
        put(0xBC, Sequences); put(0xC0, SequencesAt);
        put(0x12C, Parameters); put(0x130, ParametersAt);
        for (int i = 0; i < Animations; i++)
        {
            put(AnimationsAt + i * AnimationBytes + 8, 10.0f + static_cast<float>(random() % 300) / 7);
            put(AnimationsAt + i * AnimationBytes + 0x10, static_cast<int>(random() % 4 ? 2 + random() % 90 : random() % 2));
        }
        int blends = BlendsAt;
        for (int i = 0; i < Sequences; i++)
        {
            const int at = SequencesAt + i * SequenceBytes;
            const int size[2] = { i % 3 ? 1 : 1 + static_cast<int>(random() % 5), i % 3 ? 1 : 1 + static_cast<int>(random() % 4) };
            put(at + 0x3C, blends - at);
            for (int k = 0; k < size[0] * size[1]; k++, blends += 2) put(blends, static_cast<short>(random() % (i % 2 ? Animations : 4)));
            for (int axis = 0; axis < 2; axis++)
            {
                put(at + 0x44 + 4 * axis, size[axis]);
                const bool hasParameter = size[axis] > 1 || random() % 8 == 0;   // now and then one for a single animation
                put(at + 0x4C + 4 * axis, hasParameter ? static_cast<int>(random() % Parameters) : -1);
                put(at + 0x54 + 4 * axis, -1.0f);
                put(at + 0x5C + 4 * axis, 1.0f);
            }
        }
        for (int i = 0; i < Parameters; i++)
        {
            const int at = ParametersAt + i * ParameterBytes, name = NamesAt + 32 * i;
            put(at, name - at);
            put(at + 8, -1.0f);
            put(at + 12, 1.0f);
            put(at + 16, i % 4 ? 0.0f : 2.0f);   // some go round
            strcpy_s(&file[name], 32, Names[i]);
        }

        At<const char*>(model, 0) = At<const char*>(merged, 0) = file.data();
        At<const char*>(merged, 8) = shared;
        files[0] = file.data();
        At<const char**>(merged, 0x10) = files;
        At<int>(merged, 0x20) = 1;
        At<int>(merged, 0x30) = loads;
        At<int*>(merged, 0x38) = &loads;
        const auto shuffled = [&random](int* order, int count) {
            for (int i = 0; i < count; i++) order[i] = i;
            std::shuffle(order, order + count, random);
        };
        shuffled(animationOf, Animations);
        shuffled(parameterOf, Parameters);
        for (int i = 0; i < Sequences; i++) sharedSequences[i] = { 0, 0, 0, i };
        for (int i = 0; i < Animations; i++) sharedAnimations[animationOf[i]] = { 0, i };
        for (int i = 0; i < Parameters; i++) sharedParameters[parameterOf[i]] = { 0, i };
        At<void*>(shared, 0x10) = sharedSequences; At<int>(shared, 0x20) = Sequences;
        At<void*>(shared, 0x30) = sharedAnimations; At<int>(shared, 0x40) = Animations;
        At<void*>(shared, 0x70) = sharedParameters; At<int>(shared, 0x80) = Parameters;
        At<void*>(shared, 0x90) = group; At<int>(shared, 0xA0) = 1;
        At<int*>(group, 0x68) = animationOf; At<int>(group, 0x78) = Animations;
        At<int*>(group, 0xA8) = parameterOf; At<int>(group, 0xB8) = Parameters;
    }
    TestModel(const TestModel&) = delete;
    TestModel& operator=(const TestModel&) = delete;

    const char* Description(int sequence) const { return file.data() + SequencesAt + std::clamp(sequence, 0, Sequences - 1) * SequenceBytes; }
};

template <class Work>
static double Nanoseconds(int count, const Work& work)
{
    double best = 1e30;
    for (int round = 0; round < 15; round++)
    {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < count; i++) work(i);
        best = (std::min)(best, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / count);
    }
    return best;
}

// ---- the rate -----------------------------------------------------------------------------------

using RateFn = float(const void* model, const char* description, int sequence, const float* parameters);

static void TestRate(TestModel& model, std::mt19937& random)
{
    puts("rate of a sequence");
    RateFn* const rate = reinterpret_cast<RateFn*>(g_module + sequencerate::RateSite.rva);
    struct Question { const char* model; int sequence; float parameters[24]; };
    std::vector<Question> questions(60000);
    for (Question& question : questions)
    {
        question.model = random() % 2 ? model.model : model.merged;
        question.sequence = static_cast<int>(random() % (Sequences + 4)) - 2;
        for (float& value : question.parameters)
        {
            constexpr float Ends[] = { -1, 0, 1, 1.5f, -2 };
            value = random() % 3 ? static_cast<float>(random() % 2001) / 1000 - 1 : Ends[random() % 5];
        }
    }
    const auto ask = [&](const Question& question, bool parameters) {
        return std::bit_cast<uint32_t>(rate(question.model, model.Description(question.sequence), question.sequence, parameters ? question.parameters : nullptr));
    };
    std::vector<uint32_t> shipped;
    int distinct = 0;
    for (const Question& question : questions)
        for (bool parameters : { true, false })
        {
            shipped.push_back(ask(question, parameters));
            distinct += shipped.back() != shipped[shipped.size() > 1 ? shipped.size() - 2 : 0];
        }
    static volatile float sink;
    const auto time = [&](const char* of, int step, int first) {
        return Nanoseconds(20000, [&, of](int i) { const int s = (first + i * step) % 63; sink = rate(of, model.Description(s), s, questions[i % 512].parameters); });
    };
    const double before[] = { time(model.merged, 3, 1), time(model.merged, 3, 0) };
    const char* const why = sequencerate::Install(g_module);
    Check(!why, why ? why : "installed over the known build");
    size_t at = 0;
    bool same = true;
    for (const Question& question : questions)
        for (bool parameters : { true, false }) same &= ask(question, parameters) == shipped[at++];
    Check(same && distinct > 50000, "bit for bit the shipped rates, with one animation and with a grid, alone and merged");
    Check(rate(nullptr, nullptr, 0, nullptr) == 0, "no model, no rate");
    printf("  INFO  one animation %.0f to %.0f ns, a grid %.0f to %.0f ns\n", before[0], time(model.merged, 3, 1), before[1], time(model.merged, 3, 0));
    Check(sequencerate::Install(g_module) != nullptr, "not installed twice");
    Check(!sequencerate::g_patch.Remove() && enginepatch::MatchesBuild(g_module, sequencerate::RateSite), "removal restores the function");
}

// ---- names --------------------------------------------------------------------------------------

static void TestNames(TestModel& model, TestModel& other, std::mt19937& random)
{
    puts("pose parameters by name");
    using posenames::SearchFn;
    SearchFn* const search = reinterpret_cast<SearchFn*>(g_module + posenames::SearchSite.rva);
    const auto asModel = [](const char* at) { return reinterpret_cast<const posenames::Model*>(at); };
    static volatile int sink;
    const auto time = [&] { return Nanoseconds(20000, [&](int i) { sink = search(nullptr, asModel(model.merged), Names[8 + i % 2]); }); };
    const double before = time();
    const char* const why = posenames::Install(g_module);
    Check(!why, why ? why : "installed over the known build");
    if (why) return;

    char text[4][32] = {};   // a script's strings: the same address holds another name later
    bool same = true;
    int found = 0;
    const auto differs = [&](const char* of, const char* name) {
        const int index = search(nullptr, asModel(of), name);
        found += index >= 0;
        return index != posenames::g_shippedSearch(nullptr, asModel(of), name);
    };
    for (int i = 0; i < 200000; i++)
    {
        TestModel& asked = random() % 2 ? model : other;
        const char* name = Names[random() % Parameters];
        if (random() % 2)
        {
            char* const own = text[random() % 4];
            if (random() % 3 == 0) strcpy_s(own, 32, random() % 5 ? Names[random() % Parameters] : "no_such_name");
            if (random() % 8 == 0) _strupr_s(own, 32);
            name = own;
        }
        same &= !differs(random() % 2 ? asked.model : asked.merged, name);
    }
    Check(same && found > 100000, "the shipped numbers, with names in changing places and in capitals");

    // Another file at the same address: other names, fewer of them.
    for (const char* name : Names) search(nullptr, asModel(model.model), name);
    std::swap_ranges(&model.file[NamesAt], &model.file[NamesAt + 32], &model.file[NamesAt + 32 * 9]);
    At<int>(model.file.data(), 0x12C) = Parameters - 3;
    same = true;
    for (const char* name : Names) same &= !differs(model.model, name);
    Check(same, "a list that has changed behind the same address is searched again");
    std::swap_ranges(&model.file[NamesAt], &model.file[NamesAt + 32], &model.file[NamesAt + 32 * 9]);
    At<int>(model.file.data(), 0x12C) = Parameters;
    Check(search(nullptr, nullptr, "move_x") == posenames::g_shippedSearch(nullptr, nullptr, "move_x"), "no model");

    printf("  INFO  the ninth and tenth name of twelve: %.0f to %.0f ns\n", before, time());
    Check(posenames::Install(g_module) != nullptr, "not installed twice");
    Check(!posenames::g_patch.Remove() && enginepatch::MatchesBuild(g_module, posenames::SearchSite), "removal restores the function");
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::wstring game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";
    SetDllDirectoryW((game + L"bin\\win64").c_str());
    g_module = reinterpret_cast<unsigned char*>(LoadLibraryW((game + L"garrysmod\\bin\\win64\\client.dll").c_str()));
    Check(g_module != nullptr, "client.dll loaded");
    if (!g_module) return 1;
    std::mt19937 random(3);
    const auto model = std::make_unique<TestModel>(random), other = std::make_unique<TestModel>(random);
    TestRate(*model, random);
    TestNames(*model, *other, random);
    puts(g_failures ? "FAILED" : "all passed");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failures ? 1 : 0);   // client.dll's exit code expects the engine
}
