// Why LuaJIT does not compile GMod's Lua: a read-only look at the JIT's own state.
//
// Large RP server captures spend ~27% of the frame in the bytecode interpreter and almost
// nothing in compiled traces, although the module raised the JIT's limits. GMod's
// lua_shared.dll has LuaJIT's trace error messages stripped and jit.attach disabled, so
// the reasons are read straight from jit_State (lua_shared, LuaJIT 2.1.0-beta3, GC64),
// all offsets from global_State (L+10h), each confirmed in the binary:
//   +424h sizetrace, +418h trace array, +420h freetrace   (trace flush, rva 239D0)
//   +8F8h param[15]                                         (jit.opt.start, rva 3A910)
//   +9B8h penalty[64] {pc, u16 val, u16 reason}, 16 bytes   (trace flush clears 400h there)
//   +338h flags, bit 0 = JIT on                             (luaJIT_setmode)
// The penalty cache is where LuaJIT counts failed attempts per bytecode position, with
// the abort reason (TraceError); past a limit it blacklists the position for good.
// GCproto is 68h bytes and its bytecode follows it (luaJIT_setmode: pc - 68h).
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace jitstat
{
constexpr size_t OffFlags = 0x338, OffTrace = 0x418, OffFreeTrace = 0x420, OffSizeTrace = 0x424,
                 OffParam = 0x8F8, OffPenalty = 0x9B8;
constexpr int PenaltySlots = 64, ParamHotloop = 6, ParamMaxmcode = 14;   // order: maxtrace .. sizemcode, maxmcode
// GCproto (GC64): gct +9 (7 = proto), sizebc +0Ch, flags +3Dh, chunkname +40h,
// firstline +48h, numline +4Ch, lineinfo +50h; bytecode at +68h.
constexpr size_t ProtoSize = 0x68;
constexpr uint8_t GctProto = 7, GctStr = 4;

struct Penalty { uint64_t pc; uint16_t val, reason; uint32_t pad; };
static_assert(sizeof(Penalty) == 16, "penalty slot");

struct Where { char chunk[96]; int line; int op; bool ok; };

// The function a bytecode position belongs to, found by walking back to its header.
inline const unsigned char* ProtoOf(const unsigned char* pc)
{
    for (int i = 0; i < 65536; i++)
    {
        const unsigned char* bc = pc - 4 * static_cast<size_t>(i);
        const unsigned char* pt = bc - ProtoSize;
        if (pt[9] != GctProto) continue;
        uint32_t sizebc = *reinterpret_cast<const uint32_t*>(pt + 0x0C);
        if (static_cast<uint32_t>(i) >= sizebc || sizebc > (1u << 24)) continue;
        auto name = *reinterpret_cast<const unsigned char* const*>(pt + 0x40);
        if (!name || name[9] != GctStr) continue;
        return pt;
    }
    return nullptr;
}

// Game thread. Resolves chunk name and line of a bytecode position; never throws.
inline Where Locate(uint64_t pcAddr)
{
    Where w{};
    __try
    {
        auto pc = reinterpret_cast<const unsigned char*>(pcAddr);
        w.op = pc[0];
        const unsigned char* pt = ProtoOf(pc);
        if (!pt) return w;
        size_t idx = static_cast<size_t>(pc - (pt + ProtoSize)) / 4;
        int first = *reinterpret_cast<const int*>(pt + 0x48);
        uint32_t numline = *reinterpret_cast<const uint32_t*>(pt + 0x4C);
        auto li = *reinterpret_cast<const unsigned char* const*>(pt + 0x50);
        w.line = first;
        if (li && idx > 0)
        {
            size_t k = idx - 1;
            w.line = first + (numline < 256 ? li[k] : numline < 65536 ? reinterpret_cast<const uint16_t*>(li)[k]
                                                                      : static_cast<int>(reinterpret_cast<const uint32_t*>(li)[k]));
        }
        auto name = *reinterpret_cast<const unsigned char* const*>(pt + 0x40);
        uint32_t len = *reinterpret_cast<const uint32_t*>(name + 0x10);
        const char* s = reinterpret_cast<const char*>(name + 0x18);
        if (len && (s[0] == '=' || s[0] == '@')) { s++; len--; }   // chunk name prefix
        if (len > sizeof w.chunk - 1) { s += len - (sizeof w.chunk - 1); len = sizeof w.chunk - 1; }   // keep the tail (file name)
        memcpy(w.chunk, s, len); w.chunk[len] = 0;
        w.ok = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { w.ok = false; }
    return w;
}

struct State { bool ok, on; uint32_t sizetrace, freetrace, alive; int hotloop, maxtrace, maxmcode; Penalty pen[PenaltySlots]; };

// Game thread (the JIT only runs there).
inline State Read(const unsigned char* g)
{
    State s{};
    if (!g) return s;
    __try
    {
        s.on = (*reinterpret_cast<const uint32_t*>(g + OffFlags) & 1) != 0;
        s.sizetrace = *reinterpret_cast<const uint32_t*>(g + OffSizeTrace);
        s.freetrace = *reinterpret_cast<const uint32_t*>(g + OffFreeTrace);
        s.hotloop = *reinterpret_cast<const int*>(g + OffParam + 4 * ParamHotloop);
        s.maxtrace = *reinterpret_cast<const int*>(g + OffParam);                    // param 0
        s.maxmcode = *reinterpret_cast<const int*>(g + OffParam + 4 * ParamMaxmcode);
        auto tr = *reinterpret_cast<const uint64_t* const*>(g + OffTrace);
        if (tr && s.sizetrace < (1u << 20))
            for (uint32_t i = 1; i < s.sizetrace; i++) if (tr[i]) s.alive++;
        memcpy(s.pen, g + OffPenalty, sizeof s.pen);
        s.ok = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { s.ok = false; }
    return s;
}

// Distinct penalised positions seen since the last report (sampled once a second).
struct Seen { uint64_t pc; uint16_t val, reason; };
constexpr int MaxSeen = 1024;
inline Seen g_seen[MaxSeen];
inline int g_nSeen;

inline void Sample(const State& s)
{
    for (const Penalty& p : s.pen)
    {
        if (!p.pc) continue;
        int i = 0;
        while (i < g_nSeen && !(g_seen[i].pc == p.pc && g_seen[i].reason == p.reason)) i++;
        if (i == g_nSeen) { if (g_nSeen == MaxSeen) continue; g_nSeen++; g_seen[i] = { p.pc, 0, p.reason }; }
        if (p.val > g_seen[i].val) g_seen[i].val = p.val;
    }
}
// Names from LuaJIT's lj_traceerr.h / lj_bc.h (v2.1 branch; matches beta3 in the self-test:
// a pairs loop aborts with 7 NYIBC at a FORL). Only 0-88 (up to JMP) are named; from 89 on
// are the function headers (FUNCF, FUNCV, ...), logged by number.
inline const char* const ReasonName[] = {
    "error/hook during recording", "trace too short", "trace too long", "trace too deep", "too many snapshots",
    "blacklisted", "retry recording", "NYI bytecode", "leaving loop in root trace", "inner loop in root trace",
    "loop unroll limit", "bad argument type", "JIT disabled for function", "call unroll limit", "down-recursion",
    "NYI FastFunc variant", "NYI return to lower frame", "store with nil/NaN key", "missing metamethod",
    "looping index lookup", "NYI mixed sparse/dense table", "symbol not in cache", "NYI C type conversion",
    "NYI C function type", "guard would always fail", "too many PHIs", "persistent type instability",
    "mcode alloc failed", "machine code too long", "hit mcode limit", "too many spill slots",
    "inconsistent register allocation", "NYI IR instruction", "NYI PHI shuffling", "NYI register coalescing" };
inline const char* const OpName[] = {
    "ISLT","ISGE","ISLE","ISGT","ISEQV","ISNEV","ISEQS","ISNES","ISEQN","ISNEN","ISEQP","ISNEP","ISTC","ISFC","IST","ISF",
    "ISTYPE","ISNUM","MOV","NOT","UNM","LEN","ADDVN","SUBVN","MULVN","DIVVN","MODVN","ADDNV","SUBNV","MULNV","DIVNV","MODNV",
    "ADDVV","SUBVV","MULVV","DIVVV","MODVV","POW","CAT","KSTR","KCDATA","KSHORT","KNUM","KPRI","KNIL","UGET","USETV","USETS",
    "USETN","USETP","UCLO","FNEW","TNEW","TDUP","GGET","GSET","TGETV","TGETS","TGETB","TGETR","TSETV","TSETS","TSETB","TSETM",
    "TSETR","CALLM","CALL","CALLMT","CALLT","ITERC","ITERN","VARG","ISNEXT","RETM","RET","RET0","RET1","FORI","JFORI","FORL",
    "IFORL","JFORL","ITERL","IITERL","JITERL","LOOP","ILOOP","JLOOP","JMP" };
inline const char* Reason(unsigned r) { return r < sizeof ReasonName / sizeof *ReasonName ? ReasonName[r] : "?"; }
inline const char* Op(int op) { return op >= 0 && op < static_cast<int>(sizeof OpName / sizeof *OpName) ? OpName[op] : "func header"; }
}
