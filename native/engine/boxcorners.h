// The corners of static props with box collision, kept per thread. A prop's OBBMins and OBBMaxs (engine.dll 225250, 225190) compute the
// corner and answer with a reference into a ring of 128 vectors that all threads share (D9B420, handed out by 221290). A bone pass
// reaches it from its workers: the ground traces of IK ask every box prop they come near for both corners. A thread that is held up
// between the question and its use can find the corner overwritten by 128 questions of the others, and more threads make that likelier.
//
// The rewrite hands out vectors from a ring of the same length that belongs to the calling thread. An entry then lives at least as long
// as it did, and only its own thread writes it. Nothing else names the shared ring, and both callers write all three numbers.
#pragma once
#include <cstdint>
#include "detour.h"

namespace boxcorners
{
using enginepatch::FunctionSite;

constexpr FunctionSite NextVector = { 0x221290, 1039, 0x5CCDDD66F172626Bull };
constexpr FunctionSite Corners[] = { { 0x225190, 175, 0xE6EFF49221C77E45ull }, { 0x225250, 175, 0x0B1332DD4AE682B5ull } };

constexpr uint32_t RingLength = 128;
struct Ring
{
    uint32_t last;
    float vectors[RingLength][3];
};
inline thread_local Ring t_ring;

inline enginepatch::Replacement g_nextVector;

inline float* TakeVector()
{
    Ring& ring = t_ring;
    ring.last = (ring.last + 1) % RingLength;
    return ring.vectors[ring.last];
}

// Game thread, between frames. nullptr when installed, else why not.
inline const char* Install(unsigned char* engine)
{
    for (const FunctionSite& corner : Corners)
        if (!enginepatch::MatchesBuild(engine, corner)) return "the box corners of props differ from the known build";
    return g_nextVector.Install(engine, NextVector, reinterpret_cast<const void*>(&TakeVector));
}

inline const char* Remove() { return g_nextVector.Remove(); }
}
