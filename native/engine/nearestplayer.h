// Where a player's model looks (client.dll 362170): the eyes of the first other player within 128 units and in front of it, or
// a point 512 units ahead. Every player that thinks asks every slot of the server for that, and each slot cost up to eight
// virtual calls, so 26 players on a server for 128 took a quarter of a millisecond.
//
// The same search, reading the fields of a C_GMOD_Player where its virtual functions only return them. An object of any other
// class still gets every call of the shipped function, in its order. A position that has to be worked out first is worked out by
// the game's own function at the same place in the order: the other player's, then the searching one's. No list of players is
// kept between two searches, because Lua runs between them.
#pragma once
#include "detour.h"

namespace nearestplayer
{
using enginepatch::At;
using enginepatch::FunctionSite;
using enginepatch::Method;

constexpr FunctionSite LookAtNearest = { 0x362170, 0x256, 0x15fdbe272d7f6322ull };
constexpr FunctionSite Inlined[] = {
    { 0x2E8680, 0x3D, 0xe43840ef248836a8ull }, { 0x20DA90, 0x23, 0xd2824b2d27aef811ull },   // a player by index, an entity by index
    { 0x57FC0, 0x4, 0xcc8f62da6a2da724ull }, { 0x589C0, 0x3, 0xa3703b1a918cfbebull },       // C_GMOD_Player: the entity, is it a player,
    { 0x1BE460, 0x4, 0x1ccb8ef6ff03b6b8ull }, { 0x1B3E40, 0x31, 0x7872f00e8dd98497ull },    // its index, its position
    { 0x42D980, 0x65, 0x074d94db7cba3a8aull },                                              // called: the direction of an angle
};

constexpr size_t RvaPlayerFunctions = 0x650BF0, RvaPlayerNetworkFunctions = 0x6519C8;   // C_GMOD_Player's tables
constexpr size_t RvaGlobalVars = 0x8818F8, RvaEntityList = 0x881F70;
constexpr size_t RvaAngleDirection = 0x42D980, RvaPosition = 0x1B3E40;
constexpr size_t RvaNormalize = 0x89CB00, RvaSquareRoot = 0x89CB18;   // pointers
constexpr size_t GlobalVarsMaxClients = 0x1C;

constexpr int LastEntity = 0x3FFF;
constexpr size_t ListEntrySize = 0x20, ListEntryObject = 0x08;

constexpr size_t SlotEntity = 0x38, SlotPosition = 0x48, SlotIsPlayer = 0x420, SlotEyePosition = 0x468, SlotEyeAngles = 0x470;
constexpr size_t SlotLookTargetChanged = 0xBE8;
constexpr size_t SlotIndex = 0x48;   // of the network interface

constexpr size_t Networkable = 0x10, Thinkable = 0x18;   // the interfaces in a player
constexpr size_t EntityIndex = 0x88, EntityFlags = 0x1F8, AbsolutePosition = 0x31C;
constexpr size_t HasFixedPosition = 0x980, FixedPosition = 0x984;
constexpr size_t LookTarget = 0x3630;
constexpr uint32_t PositionOutdated = 1 << 11;

struct Vector
{
    float x, y, z;
};

constexpr float Reach = 128, PointAhead = 512;
// Squares of the distance on which every square root agrees. Between them the game's own decides.
constexpr float SurelyInside = 16300, SurelyOutside = 16400;
static_assert(SurelyInside < Reach * Reach && Reach * Reach < SurelyOutside);

inline unsigned char* g_client;

inline bool IsKnownPlayer(const char* object) { return At<const unsigned char*>(object, 0) == g_client + RvaPlayerFunctions; }

inline char* PlayerAt(int index)
{
    if (index > LastEntity) return nullptr;
    char* const object = At<char*>(At<const char*>(g_client, RvaEntityList), index * ListEntrySize + ListEntryObject);
    if (!object || IsKnownPlayer(object)) return object;
    char* const entity = Method<char*(char*)>(object, SlotEntity)(object);
    if (!entity) return nullptr;
    const auto isPlayer = [entity] { return Method<bool(char*)>(entity, SlotIsPlayer)(entity); };
    return isPlayer() && isPlayer() ? entity : nullptr;   // the shipped search asks twice
}

inline int IndexOf(char* player)
{
    if (IsKnownPlayer(player)) return At<int>(player, EntityIndex);
    char* const networkable = player + Networkable;
    return Method<int(char*)>(networkable, SlotIndex)(networkable);
}

inline Vector PositionOf(char* player)
{
    using PositionFn = const Vector*(char*);
    if (!IsKnownPlayer(player)) return *Method<PositionFn>(player, SlotPosition)(player);
    if (At<uint8_t>(player, HasFixedPosition)) return At<Vector>(player, FixedPosition);
    if (At<uint32_t>(player, EntityFlags) & PositionOutdated) return *reinterpret_cast<PositionFn*>(g_client + RvaPosition)(player);
    return At<Vector>(player, AbsolutePosition);
}

// The eyes of the first player near `self` on the side `direction` points to. False: there is none.
inline bool FindTarget(char* self, const Vector& direction, Vector& target)
{
    for (int index = 1; index <= At<int>(At<const char*>(g_client, RvaGlobalVars), GlobalVarsMaxClients); index++)
    {
        char* const other = PlayerAt(index);
        if (!other) continue;
        const int otherIndex = IndexOf(other);
        if (otherIndex == IndexOf(self)) continue;

        const Vector theirs = PositionOf(other);
        Vector ours = PositionOf(self);
        Vector way = { theirs.x - ours.x, theirs.y - ours.y, theirs.z - ours.z };
        const float square = (way.y * way.y + way.x * way.x) + way.z * way.z;
        if (square > SurelyOutside) continue;
        if (!(square < SurelyInside) && At<float (*)(float)>(g_client, RvaSquareRoot)(square) > Reach) continue;

        At<float (*)(Vector*)>(g_client, RvaNormalize)(&way);
        const float ahead = (way.x * direction.x + way.y * direction.y) + way.z * direction.z;
        if (!(ahead >= 0)) continue;
        target = *Method<const Vector*(char*, Vector*)>(other, SlotEyePosition)(other, &ours);
        return true;
    }
    return false;
}

// Called with the player's thinking interface.
inline void Look(char* thinkable)
{
    char* const self = thinkable - Thinkable;
    Vector direction = {};
    const void* const eyeAngles = Method<const void*(char*)>(self, SlotEyeAngles)(self);
    reinterpret_cast<void (*)(const void*, Vector*)>(g_client + RvaAngleDirection)(eyeAngles, &direction);

    Vector target;
    if (!FindTarget(self, direction, target))
    {
        const Vector position = PositionOf(self);
        target = { direction.x * PointAhead + position.x, direction.y * PointAhead + position.y, direction.z * PointAhead + position.z };
    }
    At<Vector>(self, LookTarget) = target;
    Method<void(char*)>(self, SlotLookTargetChanged)(self);
}

inline enginepatch::Replacement g_patch;

inline const char* Install(unsigned char* client)
{
    for (const FunctionSite& site : Inlined)
        if (!enginepatch::MatchesBuild(client, site)) return "a function it calls differs from the known build";
    const struct { size_t table, slot, function; } methods[] = {
        { RvaPlayerFunctions, SlotEntity, 0x57FC0 }, { RvaPlayerFunctions, SlotIsPlayer, 0x589C0 }, { RvaPlayerFunctions, SlotPosition, RvaPosition },
        { RvaPlayerNetworkFunctions, SlotIndex, 0x1BE460 },
    };
    for (const auto& method : methods)
        if (At<const unsigned char*>(client, method.table + method.slot) != client + method.function) return "C_GMOD_Player differs from the known build";
    g_client = client;
    return g_patch.Install(client, LookAtNearest, reinterpret_cast<const void*>(&Look));
}
}
