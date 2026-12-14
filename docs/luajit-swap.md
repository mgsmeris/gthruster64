# Replacing GMod's LuaJIT with LuaJIT 2.1 (in memory)

## Why
GMod's `lua_shared.dll` reports "LuaJIT 2.1.0-beta3". Its trace recorder cannot compile `pairs()`/`next` traversal: the JIT monitor shows that most penalised positions are functions built around a `pairs` loop (`table.Merge`, `table.Copy`, the notification and halo hooks). The self-test reproduces the abort ("NYI bytecode"). Since almost all addon code uses `pairs`, it runs interpreted on every server. Current LuaJIT 2.1 compiles it.

Verified in this repo (`third_party/luajit`, commit `b82d612`, built by `native/build-luajit.cmd`): the same loop becomes a loop trace plus a side trace.

## What the game sees of Lua (verified in the installed binaries, 14 Dec 2026)
- No game module imports any `lua_shared.dll` export (import tables of engine, client, server and the rest).
- The engine gets Lua through one interface, `LUASHARED003`. Its factory is at lua_shared `14450` and returns the `CLuaShared` object at `B2C10`. `LUACONVARS001` is the only other interface.
- The C++ RTTI is intact, which gives these vtables:
  - `CLuaShared`, 19 slots, vtable `8FCF8`.
  - `CLuaInterface`, 131 slots (ILuaBase included), vtable `8D8C8`.
  - `CLuaConVars`, 8 slots, vtable `8D528`.
- Game bindings receive a raw `lua_State*` and read GMod's `ILuaBase*` at `lua_State+0x78`: 1814 `mov rcx,[rcx+78h]; mov rax,[rcx]; call [rax+..]` sites in client.dll. Standard LuaJIT GC64 `lua_State` ends at `+0x5C`.
- The lexer has GMod's keyword table with `continue` added. `!=`, `&&` and `||` appear as operator strings, so GMod's syntax extensions are in the parser.
- Compiled `gmcl_`/`gmsv_` modules link against the standard `lua_*` exports of lua_shared.

## Design
1. **The VM.** Our module statically links LuaJIT 2.1 (GC64). `lua_State` is padded so that GMod's `ILuaBase*` sits at `+0x78`. GMod's lexer and parser extensions are ported into `lj_lex.c`/`lj_parse.c` (`continue`, `!=`, `!`, `&&`, `||`, `//` and `/* */` comments), each checked against the original by differential tests.
2. **GMod's Lua layer, rewritten on top of it.** New `CLuaShared`, `CLuaInterface` and `CLuaConVars` that match the vtable slots one for one:
   - the stack API;
   - GMod's userdata (`{void* data; uint8 type}`) and the type registry;
   - metatables and the references table;
   - error handling through `CLuaGameCallback`;
   - file loading and include;
   - the bit library and GMod's changes to base functions.

   Each slot is reverse-engineered from the original (`lua_shared`, Ghidra/REA) and documented next to its implementation.
3. **Early load, no file changes.** A launcher (`gthruster64.exe launch`) starts `gmod.exe` suspended and loads the module, which hooks `lua_shared!CreateInterface` in memory before the engine asks for `LUASHARED003`. The engine then only ever creates Lua states on the new VM. Switchable (`lua_vm=new|stock`) per launch: a running game cannot change VM.
4. **Binary modules.** Calls through the standard `lua_*` export names go to the new VM. The old exports are patched in memory to forward.
5. **Our existing Lua-side features.** The relink pass, JIT limits, GC timers and JIT monitor are moved onto the new VM's own structures (now from source, not offsets).

## Testing (offline first, as for every feature)
- **Differential self-test:** the same Lua chunks run in the original `lua_shared` (loaded as today) and in our VM, and their results, errors and stack effects are compared. This covers GMod syntax, every `CLuaInterface` slot, userdata and metatable behaviour, and error messages.
- **JIT check:** the GMod library functions that fail to compile today (`table.Merge`, `table.Copy`, …) are run hot in the new VM, and the test checks that they compile.
- **In game:** single player first, then large servers. Frame-time percentiles and the JIT monitor are compared against the stock VM in the same scenes.

## Risks
- Behaviour must match exactly. Any difference in GMod's layer breaks addons, hence one differential test per slot.
- VAC: replacing the VM is a far larger change than the current patches. Single player and own test setups only, until the VAC risk assessment the brief requires is done.
- Bytecode: GMod may load precompiled bytecode (for example `.lua` cache files). The bytecode format of LuaJIT 2.1 differs from beta3, so this needs checking. Any precompiled chunks the game loads must still load, or be compiled from source.

## Step 1 done: the VM (14 Dec 2026)
Changes to the vendored source (each marked `gthruster64:`; base commit in `third_party/luajit.commit`):
- `lj_obj.h`: `lua_State` gets `gmod_reserved[0x1C]` and `gmod_luabase`, so GMod's `ILuaBase*` sits at `+0x78`. The state is `0x80` bytes, as the stock VM allocates it (lua_shared `15BB0`).
- `lj_state.c`/`.h`: a new thread inherits `gmod_luabase` from its parent and calls the hook `lj_gmod_onthread`. This is what the stock VM's `stack_init` tail does (`14570`), which then calls vtable slot 50 of the interface.
- `lj_lex.c`: GMod's `//` line comments and `/* */` block comments. They don't nest, and an unterminated block runs to the end of the chunk without an error, as in the stock VM.
- FFI off, as in GMod: `native/luajit-msvcbuild.bat` is a copy of LuaJIT's MSVC script with `/DLUAJIT_DISABLE_FFI` and no DynASM `FFI` flag.

LuaJIT 2.1 already has `continue`, `!=`, `!`, `&&` and `||`, and they behave as in GMod (checked).

`native/gmodlibs.h` opens the standard libraries the way the stock `luaL_openlibs` does:
- globals: no `io`, `dofile`, `load`, `loadfile`, `loadstring` or `require`;
- `os` keeps only `clock`, `date`, `difftime` and `time`;
- `package`: no `path`, `cpath`, `loadlib` or `searchpath`, and `preload` and `loaders` are empty;
- `string.gfind`, `math.mod`, and `jit.util` as a field, also in `package.loaded`;
- no `jit.security`.

`native/vmdiff.exe` (`build-luajit.cmd`, then `build-vmdiff.cmd`) runs 81 cases in both VMs: GMod syntax, comments, `continue`, errors and their messages, library keys, number formatting, `math.random` after a seed, `os.date`/`os.time`, coroutines, metatables. 0 differ, apart from these intended ones:
- `jit.version` names the real VM.
- Syntax that LuaJIT 2.1 accepts on top of GMod's: `continue` as a field or variable name, bitwise `&`/`|`, short `|x|` functions. Code that compiles in GMod means the same here; only code GMod rejects compiles.

JIT reach, measured with the same chunks in both VMs (10 rounds each, two runs):

| GMod pattern | stock | new |
|---|---|---|
| `table.Merge` (table.lua:85) | 0 traces, 88-103 ms | 16-21 traces, 69-75 ms (1.2-1.5x) |
| `table.Copy` (table.lua:28) | 0 traces, 117-120 ms | 11 traces, 95-104 ms (1.2x) |
| `pairs` hook loop with `continue` (notification.lua:151 style) | 0 traces, 22-23 ms | 5 traces, 8-9 ms (2.5-2.7x) |

Merge and Copy mostly allocate new tables, so the GC limits their gain.
