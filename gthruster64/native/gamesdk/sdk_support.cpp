// What the SDK sources compiled into this DLL (tier1 KeyValues, utlbuffer, strtools) expect from the rest of the
// engine's tier libraries and that this DLL does not take from anywhere else. Built with the SDK include paths.
#include "game_memory.h"

#include <windows.h>

#include "tier0/threadtools.h"
#include "tier1/convar.h"

// The SDK header declares the delete helper that the engine's memory override provides.
void __global_delete(void* block, size_t) { g64sdk::freeGameMemory(block); }

// A ConVarRef is only used by KeyValues' developer-level dump helper. The DLLs built on these sources register their own
// console variables and never look one up by reference, so the reference never resolves.
ConVarRef::ConVarRef(const char*) : m_pConVar(nullptr), m_pConVarState(nullptr) {}
bool ConVarRef::IsValid() const { return m_pConVar != nullptr; }

namespace {

// CThreadFastMutex::Lock, taken from the SDK's tier0/threadtools.cpp. tier0.dll of the x64 game exports a variant with a
// 64-bit thread id, so the SDK's declaration cannot be imported; the only mutex of this kind is the one inside the
// KeyValues growable string table, which this DLL never switches on.
void lockFastMutex(volatile uint32* ownerId, int* depth, uint32 threadId, unsigned spinSleepTime) {
    if (*ownerId != threadId) {
        while (InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(ownerId), static_cast<LONG>(threadId), 0) != 0) {
            if (spinSleepTime == 0) YieldProcessor();
            else Sleep(spinSleepTime);
        }
    }
    ++*depth;
}

}   // namespace

extern "C" void g64sdk_fastMutexLock(CThreadFastMutex* mutex, uint32 threadId, unsigned spinSleepTime) {
    struct Members {   // the layout of CThreadFastMutex in the SDK header
        volatile uint32 ownerId;
        int depth;
    };
    Members& members = *reinterpret_cast<Members*>(mutex);
    lockFastMutex(&members.ownerId, &members.depth, threadId, spinSleepTime);
}

extern "C" {
// The import-table slot the compiled SDK code calls through.
extern void (*const g64sdk_fastMutexLockImport)(CThreadFastMutex*, uint32, unsigned);
void (*const g64sdk_fastMutexLockImport)(CThreadFastMutex*, uint32, unsigned) = &g64sdk_fastMutexLock;
}
#pragma comment(linker, "/alternatename:__imp_?Lock@CThreadFastMutex@@AECAXII@Z=g64sdk_fastMutexLockImport")
