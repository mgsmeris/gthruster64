// For the tests: where a crash happened, as module and offset for each function on the stack, then the process ends with code 3.
#pragma once
#include <windows.h>

#include <cstdio>
#include <cstring>

inline LONG WINAPI printCrash(EXCEPTION_POINTERS* info) {
    const auto module = [](DWORD64 address) {
        HMODULE base = nullptr;
        char path[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(address), &base)) GetModuleFileNameA(base, path, MAX_PATH);
        const char* leaf = strrchr(path, '\\');
        std::printf("    %s+0x%llX\n", leaf ? leaf + 1 : path, static_cast<unsigned long long>(address - reinterpret_cast<DWORD64>(base)));
    };
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    std::printf("  exception %08lX, address %llX, at:\n", record.ExceptionCode, record.NumberParameters > 1 ? static_cast<unsigned long long>(record.ExceptionInformation[1]) : 0ull);
    CONTEXT context = *info->ContextRecord;
    for (int depth = 0; depth < 24 && context.Rip; ++depth) {
        module(context.Rip);
        DWORD64 base = 0, frame = 0;
        void* handler = nullptr;
        if (RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(context.Rip, &base, nullptr)) {
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler, &frame, nullptr);
        } else {
            context.Rip = *reinterpret_cast<DWORD64*>(context.Rsp);
            context.Rsp += 8;
        }
    }
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_EXECUTE_HANDLER;
}
