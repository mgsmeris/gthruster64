// The functions on entities and vectors that scripts call most, in compiled Lua (jit_entity_calls).
//
// A call to a C function ends a trace and is stitched, so a loop over entities left compiled code several times for each
// of them. The functions below do nothing a script could see but return a value. The VM records a call to one as a call to
// its ask function here (lj_ffrecord.c, recff_gmod_objectcall) and returns the same value: new vectors and strings are
// made by the VM as the shipped pushes make them. An ask function answers "shipped" (AskShipped, no string, no structure)
// whenever the shipped function does more than that: an argument that is no entity or the NULL entity (its errors), a
// class with its own table function, a CLuaObject that is not an ordinary one of this Lua session (its warnings), or a
// position whose calculation can run Lua. The interpreter then makes the call. The call counters of the functions, which
// client.dll only ever sets to 0 and counts up, do not move.
//
// Compiled code calls an ask function while the Lua stack is not in order: nothing here may reach Lua.
//
// Known() reads the code of a function and of all it goes through each time a trace is recorded, so another build and a
// function or method somebody patched leave the calls as they were. The only patches it accepts are the module's own of
// the argument readers, of Vector.__index (luac_calls.h), of the class name (entsfind.h) and of an entity's position (bones.h).
#pragma once
#include "luavm.h"
#include "luac_calls.h"
#include "entsfind.h"
#include "bones.h"

namespace luac::compiled
{
constexpr int AskShipped = GMOD_ASK_SHIPPED;
constexpr int TypeVector = 10;
constexpr size_t RvaIsValid = 0x11D5B0, RvaGetTable = 0x11BE00, RvaGetPos = 0x119930, RvaGetClass = 0x1139E0, RvaEntIndex = 0x110600;
constexpr size_t RvaDistToSqr = 0x14FC00, RvaDistance = 0x14FDA0, RvaLength = 0x1503B0, RvaLengthSqr = 0x150340, RvaDot = 0x14FF20;
constexpr size_t RvaAdd = 0x150D20, RvaSub = 0x151430, RvaMul = 0x151380, RvaDiv = 0x151020, RvaNegate = 0x1515C0;

constexpr size_t RvaWorld = 0x953CF0;             // the world entity, which is not valid to Lua
constexpr size_t RvaLuaTable = 0x173480;          // C_BaseEntity +5E8: the CLuaObject of the entity's table
constexpr size_t RvaInMainThread = 0x63E808;      // import: ThreadInMainThread
constexpr size_t SlotLuaTable = 0x5E8, EntLuaTable = 0x948;

constexpr size_t RvaAbsOrigin = 0x1B3E40, SlotAbsOrigin = 0x48;      // C_BaseEntity::GetAbsOrigin; brings a dirty one up to date
constexpr size_t EntParent = 0x20C;                                  // handle of the entity this one moves with
constexpr size_t EntPositionHook = 0x920;                            // CLuaObject: the script's CalcAbsolutePosition
constexpr unsigned DirtyPosition = 0x800;                            // in EntFlags
constexpr size_t RvaClassName = 0x1B4010;                            // C_BaseEntity::GetClassname
constexpr size_t EntNetworkable = 0x10, SlotIndex = 0x48, RvaIndex = 0x1BE460;   // IClientNetworkable::entindex
constexpr size_t RvaSquareRoot = 0x89CB18;                           // pointer: float (*)(float)
constexpr size_t IfaceMetatables = 0x1B8;                            // CLuaInterface: the CLuaObjects of the metatables, by type

inline const unsigned char* g_module;   // client.dll of the functions the VM was told about

// ---- What compiled code asks: GmodAskInt, GmodAskString, GmodAskNumber and GmodAskStruct (lj_gmodapi.h) ----

inline bool IsEntity(const void* block) { return At<unsigned char>(block, BlockType) == TypeEntity; }
inline void* EntityIn(const void* block) { return args::EntityOf(g_module, At<const unsigned*>(block, 0)); }

// A shipped CLuaObject of this Lua session with a value of the type.
inline bool Ordinary(const void* object, int type)
{
    return object && At<const void*>(object, 0) == g_module + entsgetall::RvaObjVt && At<int>(object, ObjGen) == At<int>(g_module, entsgetall::RvaGen) &&
        At<int>(object, ObjType) == type;
}

inline int IsValid(const void* block, const void*)
{
    if (!IsEntity(block)) return AskShipped;
    const void* entity = EntityIn(block);
    return entity && entity != At<const void*>(g_module, RvaWorld);
}
inline int TableReference(const void* block, const void*)
{
    if (!IsEntity(block)) return AskShipped;
    void* entity = EntityIn(block);
    if (!entity || Slot(entity, SlotLuaTable) != g_module + RvaLuaTable || !At<bool (*)()>(g_module, RvaInMainThread)()) return AskShipped;
    const void* table = At<const void*>(entity, EntLuaTable);
    return Ordinary(table, TypeTable) ? At<int>(table, ObjRef) : AskShipped;   // -1 without a reference: shipped too
}
inline int EntIndex(const void* block, const void*)
{
    if (!IsEntity(block)) return AskShipped;
    const void* entity = EntityIn(block);
    if (!entity) return 0;
    const char* networkable = static_cast<const char*>(entity) + EntNetworkable;
    return Slot(networkable, SlotIndex) == g_module + RvaIndex ? reinterpret_cast<int (*)(const void*)>(Slot(networkable, SlotIndex))(networkable) : AskShipped;
}
inline const char* ClassName(const void* block, const void*)
{
    void* entity = IsEntity(block) ? EntityIn(block) : nullptr;
    if (!entity) return nullptr;
    const char* name = reinterpret_cast<const char* (*)(void*)>(const_cast<unsigned char*>(g_module) + RvaClassName)(entity);
    if (!strcmp(name, "prop_vehicle_jeep_old")) return "prop_vehicle_jeep";
    return strncmp(name, "ai_", 3) ? name : name + 3;
}

// The metatable as CLuaInterface::PushMetaTable finds it.
inline int NewVector(GmodStruct* made, __m128 x, __m128 y, __m128 z)
{
    const void* iface = At<const void*>(g_module, entsgetall::RvaGLua);
    const void* metatable = At<const void*>(iface, IfaceMetatables + TypeVector * sizeof(void*));
    if (!Ordinary(metatable, TypeTable)) return 0;
    _mm_store_ss(&made->value[0], x);
    _mm_store_ss(&made->value[1], y);
    _mm_store_ss(&made->value[2], z);
    made->type = TypeVector;
    made->metatable = At<int>(metatable, ObjRef);
    return 1;
}
inline __m128 Component(const void* vector, int axis) { return _mm_load_ss(static_cast<const float*>(vector) + axis); }

// A position that is out of date is worked out by the shipped function, as in the shipped call. Not if the entity has a
// parent, whose bones may have to be set up for it, or if a script takes part in it (174B30): both can run Lua.
inline int Position(GmodStruct* made, const void* block, const void*)
{
    void* entity = IsEntity(block) ? EntityIn(block) : nullptr;
    if (!entity || Slot(entity, SlotAbsOrigin) != g_module + RvaAbsOrigin) return 0;
    if (At<unsigned>(entity, entsgetall::EntFlags) & DirtyPosition)
    {
        const char* hook = static_cast<const char*>(entity) + EntPositionHook;
        if (args::EntityOf(g_module, &At<unsigned>(entity, EntParent)) || Ordinary(hook, LUA_TFUNCTION) ||
            At<int>(hook, ObjGen) != At<int>(g_module, entsgetall::RvaGen)) return 0;
    }
    const float* origin = reinterpret_cast<const float* (*)(void*)>(Slot(entity, SlotAbsOrigin))(entity);
    return NewVector(made, Component(origin, 0), Component(origin, 1), Component(origin, 2));
}

// The vector functions: the shipped instructions in the shipped order, so the same bits.
inline __m128 Square(__m128 v) { return _mm_mul_ss(v, v); }
inline double Widened(__m128 v) { return _mm_cvtsd_f64(_mm_cvtss_sd(_mm_setzero_pd(), v)); }
inline __m128 SquareRoot(__m128 v) { return _mm_set_ss(At<float (*)(float)>(g_module, RvaSquareRoot)(_mm_cvtss_f32(v))); }

inline __m128 SquaredDistance(const void* a, const void* b)
{
    const __m128 x = _mm_sub_ss(Component(a, 0), Component(b, 0)), y = _mm_sub_ss(Component(a, 1), Component(b, 1)), z = _mm_sub_ss(Component(a, 2), Component(b, 2));
    return _mm_add_ss(_mm_add_ss(Square(y), Square(x)), Square(z));
}
inline __m128 SquaredLength(const void* a)
{
    return _mm_add_ss(_mm_add_ss(Square(Component(a, 0)), Square(Component(a, 1))), Square(Component(a, 2)));
}
inline double DistToSqr(const void* a, const void* b) { return Widened(SquaredDistance(a, b)); }
inline double Distance(const void* a, const void* b) { return Widened(SquareRoot(SquaredDistance(a, b))); }
inline double LengthSqr(const void* a, const void*) { return Widened(SquaredLength(a)); }
inline double Length(const void* a, const void*) { return Widened(SquareRoot(SquaredLength(a))); }
inline double Dot(const void* a, const void* b)
{
    const __m128 x = _mm_mul_ss(Component(b, 0), Component(a, 0)), y = _mm_mul_ss(Component(b, 1), Component(a, 1)), z = _mm_mul_ss(Component(b, 2), Component(a, 2));
    return Widened(_mm_add_ss(_mm_add_ss(y, x), z));
}

template <__m128 (*Apply)(__m128, __m128)> int PerAxis(GmodStruct* made, __m128 left, const void* right)
{
    return NewVector(made, Apply(left, Component(right, 0)), Apply(left, Component(right, 1)), Apply(left, Component(right, 2)));
}
template <__m128 (*Apply)(__m128, __m128)> int PerAxis(GmodStruct* made, const void* left, const void* right)
{
    return NewVector(made, Apply(Component(left, 0), Component(right, 0)), Apply(Component(left, 1), Component(right, 1)), Apply(Component(left, 2), Component(right, 2)));
}
inline __m128 Plus(__m128 a, __m128 b) { return _mm_add_ss(a, b); }
inline __m128 Minus(__m128 a, __m128 b) { return _mm_sub_ss(a, b); }
inline __m128 Times(__m128 a, __m128 b) { return _mm_mul_ss(a, b); }
inline __m128 Over(__m128 a, __m128 b) { return _mm_div_ss(a, b); }
inline __m128 Narrowed(const void* number) { return _mm_cvtsd_ss(_mm_setzero_ps(), _mm_load_sd(static_cast<const double*>(number))); }

inline int Add(GmodStruct* made, const void* a, const void* b) { return PerAxis<Plus>(made, b, a); }
inline int Subtract(GmodStruct* made, const void* a, const void* b) { return PerAxis<Minus>(made, a, b); }
inline int Multiply(GmodStruct* made, const void* a, const void* b) { return PerAxis<Times>(made, b, a); }
inline int MultiplyByNumber(GmodStruct* made, const void* a, const void* number) { return PerAxis<Times>(made, Narrowed(number), a); }
inline int MultiplyNumber(GmodStruct* made, const void* number, const void* b) { return PerAxis<Times>(made, Narrowed(number), b); }
inline int Divide(GmodStruct* made, const void* a, const void* b) { return PerAxis<Over>(made, a, b); }
inline int DivideByNumber(GmodStruct* made, const void* a, const void* number) { return PerAxis<Times>(made, _mm_div_ss(_mm_set_ss(1.0f), Narrowed(number)), a); }
inline int Negate(GmodStruct* made, const void* a, const void*)
{
    const __m128 sign = _mm_set_ss(-0.0f);
    return NewVector(made, _mm_xor_ps(Component(a, 0), sign), _mm_xor_ps(Component(a, 1), sign), _mm_xor_ps(Component(a, 2), sign));
}

// ---- Which functions these are ----

// What a function goes through besides its own code.
enum Needs : unsigned { Nothing = 0, AnEntity = 1, ItsTable = 2, ItsPosition = 4, ItsClass = 8, Vectors = 16, MakesVector = 32, Scales = 64, Divides = 128, Indexes = 256 };

struct Function
{
    size_t rva, len;
    uint64_t hash;
    unsigned needs;
    int kind, value, args[2];
    void (*ask)();
};
template <class F> void (*Ask(F* f))() { return reinterpret_cast<void (*)()>(f); }

// A function with several entries takes other types of arguments: the first entry they fit is used.
inline const Function Functions[] = {
    { RvaIsValid, 0xC6, 0x3642ce3ca7778f27ull, AnEntity, GMOD_OC_BOOLEAN, 0, { GMOD_ARG_OBJECT }, Ask(&IsValid) },
    { RvaGetTable, 0x99, 0xf730a97c3389a2f3ull, AnEntity | ItsTable, GMOD_OC_TABLE, 0, { GMOD_ARG_OBJECT }, Ask(&TableReference) },
    { RvaGetPos, 0xB3, 0x8574cbc1a2136141ull, AnEntity | ItsPosition | MakesVector, GMOD_OC_STRUCT, 0, { GMOD_ARG_OBJECT }, Ask(&Position) },
    { RvaGetClass, 0xFE, 0xc80d443c4afdb856ull, AnEntity | ItsClass, GMOD_OC_STRING, 0, { GMOD_ARG_OBJECT }, Ask(&ClassName) },
    { RvaEntIndex, 0xC8, 0x3a4ad7e3917aa96dull, AnEntity, GMOD_OC_INTEGER, 0, { GMOD_ARG_OBJECT }, Ask(&EntIndex) },
    // Is<class> of the metatables: a fixed answer, whatever the argument.
    { 0x11D010, 0x36, 0x9aa061fa9aee282full, Nothing, GMOD_OC_CONST, 0 }, { 0x145C30, 0x36, 0x9446372628aef180ull, Nothing, GMOD_OC_CONST, 1 },   // IsPlayer
    { 0x11CE90, 0x36, 0xfe47a7feb180a494ull, Nothing, GMOD_OC_CONST, 0 }, { 0x10AE10, 0x36, 0x994a2f5d50bc8b52ull, Nothing, GMOD_OC_CONST, 1 },   // IsNPC
    { 0x11D680, 0x36, 0x70dfb2f4db80eb7bull, Nothing, GMOD_OC_CONST, 0 }, { 0x151ED0, 0x36, 0x4dfe4e78888e40ceull, Nothing, GMOD_OC_CONST, 1 },   // IsVehicle
    { 0x11D6C0, 0x36, 0x69fe788a18a21d27ull, Nothing, GMOD_OC_CONST, 0 }, { 0x153250, 0x36, 0xbbe3e197089e8eceull, Nothing, GMOD_OC_CONST, 1 },   // IsWeapon
    { 0x11CED0, 0x36, 0xec5cc87f35e828a7ull, Nothing, GMOD_OC_CONST, 0 }, { 0x13B1D0, 0x36, 0x450e1acde0b6cba3ull, Nothing, GMOD_OC_CONST, 1 },   // IsNextBot
    { index::RvaVector, index::RvaVectorLen, 0x5515f5fa27b944eaull, Vectors | Indexes, GMOD_OC_INDEX, 0, { GMOD_ARG_STRUCT }, nullptr },
    { RvaDistToSqr, 0x8F, 0xfaa998194a97c049ull, Vectors, GMOD_OC_NUMBER, 0, { GMOD_ARG_STRUCT, GMOD_ARG_STRUCT }, Ask(&DistToSqr) },
    { RvaDistance, 0x99, 0x5018440baa2a8858ull, Vectors, GMOD_OC_NUMBER, 0, { GMOD_ARG_STRUCT, GMOD_ARG_STRUCT }, Ask(&Distance) },
    { RvaLength, 0x74, 0x426b7fa443d4e488ull, Vectors, GMOD_OC_NUMBER, 0, { GMOD_ARG_STRUCT }, Ask(&Length) },
    { RvaLengthSqr, 0x6A, 0xfabe0af017a81811ull, Vectors, GMOD_OC_NUMBER, 0, { GMOD_ARG_STRUCT }, Ask(&LengthSqr) },
    { RvaDot, 0x83, 0x8928618b3b78ee83ull, Vectors, GMOD_OC_NUMBER, 0, { GMOD_ARG_STRUCT, GMOD_ARG_STRUCT }, Ask(&Dot) },
    { RvaAdd, 0xED, 0xf016ddf7317bc486ull, Vectors | MakesVector, GMOD_OC_STRUCT, 0, { GMOD_ARG_STRUCT, GMOD_ARG_STRUCT }, Ask(&Add) },
    { RvaSub, 0xED, 0xcc86e9769c7031e7ull, Vectors | MakesVector, GMOD_OC_STRUCT, 0, { GMOD_ARG_STRUCT, GMOD_ARG_STRUCT }, Ask(&Subtract) },
    { RvaMul, 0x2C, 0x7dcdf33f55f5830dull, Vectors | MakesVector | Scales, GMOD_OC_STRUCT, 0, { GMOD_ARG_STRUCT, GMOD_ARG_STRUCT }, Ask(&Multiply) },
    { RvaMul, 0x2C, 0x7dcdf33f55f5830dull, Vectors | MakesVector | Scales, GMOD_OC_STRUCT, 0, { GMOD_ARG_STRUCT, GMOD_ARG_NUMBER }, Ask(&MultiplyByNumber) },
    { RvaMul, 0x2C, 0x7dcdf33f55f5830dull, Vectors | MakesVector | Scales, GMOD_OC_STRUCT, 0, { GMOD_ARG_NUMBER, GMOD_ARG_STRUCT }, Ask(&MultiplyNumber) },
    { RvaDiv, 0x2C, 0x9e76ef1a08ce625cull, Vectors | MakesVector | Divides, GMOD_OC_STRUCT, 0, { GMOD_ARG_STRUCT, GMOD_ARG_STRUCT }, Ask(&Divide) },
    { RvaDiv, 0x2C, 0x9e76ef1a08ce625cull, Vectors | MakesVector | Divides, GMOD_OC_STRUCT, 0, { GMOD_ARG_STRUCT, GMOD_ARG_NUMBER }, Ask(&DivideByNumber) },
    { RvaNegate, 0xD2, 0x18eccc01b4a2689bull, Vectors | MakesVector, GMOD_OC_STRUCT, 0, { GMOD_ARG_STRUCT }, Ask(&Negate) },
};

struct Shared { size_t rva, len; uint64_t hash; unsigned neededBy; };
inline const Shared SharedCode[] = {
    { 0x204660, 0x08, 0x150817be03b8c5fdull, AnEntity },                                 // reads RvaWorld
    { RvaIndex, 0x04, 0x1ccb8ef6ff03b6b8ull, AnEntity },
    { RvaLuaTable, 0x85, 0xf702064a123ac147ull, ItsTable },
    { entsgetall::RvaObjPush, 0x63, 0x0524126f45b387baull, ItsTable | MakesVector },
    { entsgetall::RvaObjType, 0x4F, 0x974d2133cb4b232bull, ItsTable | MakesVector | ItsPosition },
    { 0xB1060, 0x15, 0x9923f968cd6d0f84ull, ItsTable },                                  // CLuaObject::IsTable
    { RvaAbsOrigin, 0x31, 0x7872f00e8dd98497ull, ItsPosition },
    { 0x174B30, 0x4C, 0x7cb336c0b7a20cbdull, ItsPosition },                              // the script's part in it, up to the test for one
    { 0x14F880, 0x22, 0x611d82bf9d9306cfull, ItsPosition },                              // pushes a new vector, through the next
    { 0x10AF20, 0x71, 0xf5f0e02dcd0f2db9ull, ItsPosition },
    { 0xA02F0, 0x3B, 0x1dbb45900c2cc881ull, ItsClass },                                  // a networked string by its index
    { 0x151180, 0x1FF, 0x49e58e888a5d8c2full, Scales },
    { 0x150E10, 0x20B, 0x9b64e414e379ef22ull, Divides },
    { index::RvaVectorKey, index::RvaVectorKeyLen, 0x20b2602b351c0125ull, Indexes },
};
inline const ObjSlot ObjectSlots[] = { { 0x18, entsgetall::RvaObjType }, { 0x108, entsgetall::RvaObjPush }, { 0x118, 0xB1060 } };
// Besides those of luac_calls.h.
inline const IfaceSlot InterfaceSlots[] = {
    { 0x040, 0x10920, 0x9, 0xa4dbd98f3d126159ull },   // SetMetaTable
    { 0x088, 0xE8D0, 0xB, 0xc216d8cd980d4facull },    // NewUserdata
    { 0x0F8, 0xEA60, 0xC, 0x283b2a9471dd293cull },    // PushBool
    { 0x1A0, 0xEBC0, 0x33, 0x22f1c65ab86c46b1ull },   // PushMetaTable
};

// Whether the function at rva is the shipped one, or the module's own rewrite of it is the only patch.
inline bool ShippedOrOurs(size_t rva, const unsigned char* cl)
{
    for (const Site& s : Sites)
        if (s.rva == rva) return s.at ? !memcmp(s.at, s.hooked, sizeof s.hooked) : Known(s, cl);
    return false;
}
// The same for C_BaseEntity::GetClassname, which entsfind.h rewrites: behind our jump, and with the instructions that were
// moved away from under it, the function has to be the shipped one.
inline bool ClassNameShippedOrOurs(const unsigned char* cl)
{
    using namespace entsfind;
    const unsigned char* entry = cl + ClassNameSite.rva;
    if (!entsfind::g_classNamePatch.Installed()) return enginepatch::MatchesBuild(cl, ClassNameSite);
    unsigned char jump[enginepatch::AbsoluteJumpSize];
    enginepatch::WriteAbsoluteJump(jump, reinterpret_cast<const void*>(&entsfind::ClassName));
    if (entry[0] != 0xE9 || memcmp(entry + 5 + At<int>(entry, 1), jump, sizeof jump)) return false;
    unsigned char code[0xEF];
    static_assert(sizeof code == ClassNameSite.size);
    memcpy(code, entry, sizeof code);
    memcpy(code, reinterpret_cast<const void*>(entsfind::g_shippedClassName), entsfind::ClassNameMoved);
    return Fnv(code, sizeof code) == ClassNameSite.hash;
}
// The same for C_BaseEntity::CalcAbsolutePosition: bones.h puts a jump behind its first tests. On the game thread the jump's stub runs
// the instructions it replaced and goes on.
inline bool PositionShippedOrOurs(const unsigned char* cl)
{
    constexpr size_t Patched = bones::RvaPositionPatch - bones::ResolvePosition.rva;
    unsigned char code[bones::ResolvePosition.size];
    memcpy(code, cl + bones::ResolvePosition.rva, sizeof code);
    if (!memcmp(code + Patched, bones::g_positionJump, sizeof bones::g_positionJump)) memcpy(code + Patched, bones::PositionCode, sizeof bones::PositionCode);
    return enginepatch::Fnv1a(code, sizeof code) == bones::ResolvePosition.hash;
}
inline bool Known(const Function& function, const unsigned char* cl, const unsigned char* lua)
{
    if (function.needs & Indexes ? !ShippedOrOurs(function.rva, cl) : Fnv(cl + function.rva, function.len) != function.hash) return false;
    for (const Shared& s : SharedCode)
        if (s.neededBy & function.needs && Fnv(cl + s.rva, s.len) != s.hash) return false;
    auto object = reinterpret_cast<const unsigned char* const*>(cl + entsgetall::RvaObjVt);
    for (const ObjSlot& s : ObjectSlots)
        if (object[s.slot / 8] != cl + s.rva) return false;
    auto iface = reinterpret_cast<const unsigned char* const*>(lua + entsgetall::RvaIfaceVt);
    const auto slotKnown = [&](const IfaceSlot& s) { return iface[s.slot / 8] == lua + s.rva && Fnv(lua + s.rva, s.len) == s.hash; };
    for (const IfaceSlot& s : IfaceSlots)
        if (!slotKnown(s)) return false;
    for (const IfaceSlot& s : InterfaceSlots)
        if (!slotKnown(s)) return false;
    if (function.needs & ItsPosition && !PositionShippedOrOurs(cl)) return false;
    if (function.needs & ItsClass && !ClassNameShippedOrOurs(cl)) return false;
    if (function.needs & AnEntity && !ShippedOrOurs(args::RvaEntity, cl)) return false;
    return !(function.needs & (Vectors | MakesVector)) ||
        (ShippedOrOurs(args::RvaTyped, cl) && At<int>(cl, index::RvaVectorMeta + args::MetaType) == TypeVector);
}

inline bool Fits(lua_State* L, const Function& function)
{
    for (int i = 0; i < 2; i++)
        if (const int type = lua_type(L, i + 1); function.args[i] == GMOD_ARG_NUMBER ? type != LUA_TNUMBER : function.args[i] != GMOD_ARG_NONE && type != LUA_TUSERDATA)
            return false;
    return true;
}

// GmodObjectCallFn (lj_gmodapi.h): the thread that records a trace asks whether the C function f, called on thread L, is one of these.
inline int ObjectCall(lua_State* L, lua_CFunction f, GmodObjectCall* call)
{
    const auto cl = reinterpret_cast<unsigned char*>(luavm::g_on ? GetModuleHandleW(L"client.dll") : nullptr);
    if (!cl) return 0;
    const Function* function = nullptr;
    for (const Function& known : Functions)
        if (reinterpret_cast<unsigned char*>(f) == cl + known.rva && Fits(L, known)) { function = &known; break; }
    if (!function) return 0;
    const auto lua = reinterpret_cast<unsigned char*>(luavm::g_mod);
    unsigned char* iface = At<unsigned char*>(L, luavm::StateIface);
    if (!iface || At<const void*>(iface, 0) != lua + entsgetall::RvaIfaceVt || !Known(*function, cl, lua)) return 0;
    g_module = cl;
    call->kind = function->kind;
    call->value = function->value;
    call->args[0] = function->args[0];
    call->args[1] = function->args[1];
    call->structtype = TypeVector;
    call->ask = function->ask;
    call->iface = &At<void*>(cl, entsgetall::RvaGLua);
    call->base = iface;
    call->state = &State(iface);
    return 1;
}
}
