#include "game_depot_table.h"

namespace g64fs {

std::span<const DepotRecord> depotRecords() {
    static const std::vector<DepotRecord> records = {
        {220, "Half-Life 2 & Episodes", "hl2", true, true, true, {"episodic", "ep2", "lostcoast"}},
        {240, "Counter-Strike: Source", "cstrike", true, true, true, {}},
        {440, "Team Fortress 2", "tf", true, true, false, {}},
        {300, "Day of Defeat: Source", "dod", false, true, false, {}},
        {320, "Half-Life 2: Deathmatch", "hl2mp", false, true, false, {}},
        {280, "Half-Life: Source", "hl1", false, true, false, {}},
        {360, "Half-Life Deathmatch: Source", "hl1mp", false, true, false, {"hl1"}},
        {22208, "Zeno Clash (Model Pack)", "zeno_clash", false, false, false, {}},
        {400, "Portal", "portal", false, true, false, {}},
        {17530, "D.I.P.R.I.P.", "diprip", false, false, false, {}},
        {17500, "Zombie Panic! Source", "zps", false, false, false, {"vpks"}},
        {17570, "Pirates, Vikings and Knights II", "pvkii", false, false, false, {}},
        {17580, "Dystopia", "dystopia", false, false, false, {}},
        {17700, "Insurgency (Source Mod)", "insurgency", false, false, false, {}},
        {222880, "Insurgency (Standalone)", "insurgency", false, false, false, {}},
        {17510, "Age of Chivalry", "ageofchivalry", false, false, false, {}},
        {550, "Left 4 Dead 2", "left4dead2", false, true, false, {"left4dead2_dlc1", "left4dead2_dlc2", "left4dead2_dlc3", "update"}},
        {500, "Left 4 Dead", "left4dead", false, true, false, {"left4dead_dlc3"}},
        {620, "Portal 2", "portal2", false, true, false, {"portal2_dlc1", "portal2_dlc2"}},
        {630, "Alien Swarm", "swarm", false, true, false, {}},
        {17710, "Nuclear Dawn", "nucleardawn", false, true, false, {}},
        {70000, "Dino D-Day", "dinodday", false, true, false, {}},
        {4465480, "Counter-Strike: GO", "csgo", false, true, false, {}},
        {225600, "Blade Symphony", "berimbau", false, true, false, {}},
        {251110, "INFRA", "infra", false, true, false, {}},
        {265630, "Fistful of Frags", "fof", false, true, false, {}},
        {221910, "The Stanley Parable", "thestanleyparable", false, false, false, {}},
        {1224600, "G String Game", "gstringv2", false, true, false, {}},
        {1786950, "Klaus Veen's Treason", "treason", false, true, false, {}},
        {1012110, "Military Conflict: Vietnam", "vietnam", false, true, false, {"gmod"}},
        {362890, "Black Mesa", "bms", false, true, false, {}},
    };
    return records;
}

}   // namespace g64fs
