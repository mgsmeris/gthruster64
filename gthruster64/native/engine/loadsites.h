// The calls inside the engine's long load loops where a frame may be drawn (switch load_frames).
// engine.dll of the December 2026 build (sha256 f65f5e99...52a1d); docs/engine-load.md section 1 has the map.
//
// Each is a call made once per item of a loop that runs for seconds with no log line, import or
// virtual function the module already hooks. A frame is drawn in front of the call, between two items:
// nothing of the item that follows has started and nothing is held by the loop at that point.
//
//   static prop lighting    224EDD: CStaticPropMgr::PrecacheLighting (224CA0). The second loop, per prop, from the last to
//                           the first, begins with BeginLock on the model cache (slot 0xD0 of MDLCache004 at engine DBD258);
//                           EndLock closes the item. The tick is in front of BeginLock, so no lock is held. 5.8 to 6.4 s on
//                           rp_paralake_city_v6, the longest step of the load.
//   collision displacements 18DEB8: CollisionBSPData_LoadDispInfo (the function at 18D970, called at 18D4A3), the call that builds
//                           one displacement's collision tree (183EB0), once per displacement. 0.9 s.
//   cubemap textures        11F281 and 11F324: Mod_LoadCubemapSamples (11F0B0), the material system's FindTexture (slot 0x278)
//                           for the sample's .hdr and plain texture, once per sample. 0.6 to 1.0 s.
#pragma once
#include "ticksite.h"

namespace loadsites
{
using ticksite::CallSite;
using ticksite::Kind;

inline constexpr CallSite Sites[] = {
    { "static prop lighting",     0x224EDD, Kind::VirtualCall, 0xD0,  0,        { 0x224CA0, 0x329, 0x0191264dd0e9e712ull } },
    { "collision displacements",  0x18DEB8, Kind::Call,        0,     0x183EB0, { 0x18D970, 0xB83, 0x0752f780cd35add6ull } },
    { "cubemap texture (hdr)",    0x11F281, Kind::VirtualCall, 0x278, 0,        { 0x11F0B0, 0x4A8, 0xe885d47d19da302eull } },
    { "cubemap texture",          0x11F324, Kind::VirtualCall, 0x278, 0,        { 0x11F0B0, 0x4A8, 0xe885d47d19da302eull } },
};
inline constexpr size_t SiteCount = sizeof Sites / sizeof Sites[0];
}
