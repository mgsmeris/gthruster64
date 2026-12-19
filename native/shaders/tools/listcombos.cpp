// Prints the shaders the build has to compile: one line per (program, stage, combo) with only
// the bits the stage reads, so that the combo tables in the C++ stay the single source of truth.
// Line: <program id> <hlsl file> <stage v|p> <combo key> <define>=<value> ...
#include <cstdio>
#include <set>
#include "../shader_support.h"

int main()
{
    for (const g64::ProgramInfo& program : g64::Programs())
    {
        for (g64::Stage stage : { g64::Stage::Vertex, g64::Stage::Pixel })
        {
            const uint64_t mask = g64::StageMask(program.axes, stage);
            std::set<uint64_t> seen;
            g64::ForEachCombo(program, [&](uint64_t key) {
                const uint64_t stageKey = key & mask;
                if (!seen.insert(stageKey).second)
                    return;
                std::printf("%u %s %c %llu", unsigned(program.program), program.hlslFile,
                            stage == g64::Stage::Vertex ? 'v' : 'p', static_cast<unsigned long long>(stageKey));
                g64::ComboPacker combo(program.axes, stageKey);
                unsigned shift = 0;
                for (size_t i = 0; i < program.axes.size(); i++)
                {
                    const uint64_t axisMask = ((uint64_t(1) << program.axes[i].bits) - 1) << shift;
                    if (mask & axisMask)
                        std::printf(" %s=%u", program.axes[i].define, combo.Get(i));
                    shift += program.axes[i].bits;
                }
                std::printf("\n");
            });
        }
    }
    return 0;
}
