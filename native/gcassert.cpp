// Collector stress tests, and stitched traces whose machine code goes away, on a VM built with LuaJIT's own assertions (build-gcassert.cmd):
// object colours, barriers, list links and leaks are checked at every step by the VM itself.
// The programs are those of vmdiff.exe (gcstab.h, stitchtest.h) that need no stock lua_shared.dll.
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "obj/luajit-assert/src/lua.hpp"
#include "gcstab.h"
#include "gcworkertest.h"
#include "stitchtest.h"
#include "manytargetstest.h"

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    return gcstab::AssertTests() + gcworkertest::Test(60000) + gcworkertest::TwoStates(100) + stitchtest::Test() + manytargets::Test() ? 1 : 0;
}
