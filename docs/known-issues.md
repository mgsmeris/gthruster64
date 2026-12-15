# Known issues

In-game problems found while features are still being built. They are debugged together once the
planned features are in (docs/lua-stability-plan.md), unless one blocks testing.

| # | Issue | Seen | Evidence | Suspects | Status |
|---|---|---|---|---|---|
| 1 | Black surfaces on a public server map (D3D12 renderer) | 0.2.24, 2026-12-15 17:04 | User report during bench-20261215-170457 | Depth-only draws (since 0.2.22, about 43-70 a frame; their depth must match the pass after them), constant-buffer reuse | Open. Test: same spot with shaderapi_depth_only_draws=0, then shaderapi_constant_reuse=0 |
| 2 | Grey materials (D3D12 renderer) | Before 0.2.22 | User report | Unknown: the log shows no skip or fallback for them | Open |
| 3 | Crash joining a new server: game thread in bone setup, bone index past the model's bone array (client+4334F0) | 0.2.22, 16:58 | gmod_win64_20261215_165820_1_accessviolation.mdmp; first session with async_models=1; same server joined fine with it off | Background model loading (async_models) | Retired in 0.2.25 (5c19fd3). Needs a safe design before it comes back |
| 4 | Shaders compiled and pipelines made in game on a new map: 188 compiled, 309 pipelines, 53 draws skipped in the first 10 s | 0.2.24 bench | bench-20261215-170457, shaderapi12 log lines 17:04:48-17:05:18 | No warm-up at the end of the loading screen; pipelines not kept on disk | Built (shaderapi_warmup), not yet run in game. Check: second visit, "not foreseen" near zero in the 10 s pipeline lines |
| 5 | CSteam3Client::RunFrame in 26 hitches, 2.2 s in total | 0.2.24 bench | Hitch reports 17:05-17:06 | Steam client callbacks after joining (Workshop, avatars?) | Open, not looked at |
| 6 | Collector atomic step up to 59.6 ms, almost all "separate udata" (58.2 ms) | 0.2.24, public server | Log 17:06:05 and the 60.5 ms hitch at 17:06:20 | Found: each `newproxy(true)` with a `__gc` made the atomic step search the whole heap for moved userdata | Fixed offline (Lua plan step 1), to be confirmed in game |
| 7 | pairs() order over string keys changes per game start (LuaJIT 2.1 random string hash seed; GMod's 2.1.0-beta3 was fixed) | Offline | jitcov notes in docs/luajit-swap.md | Addons that rely on the order by accident | Open: decide whether to fix the seed |
| 8 | JIT edge case: a select(i, ...) loop with very different vararg counts can build about 100 side traces and run slower than the interpreter | Offline, about 1 run in 16 | jitcov | jit_coverage varargs change | Open, rare shape |
| 9 | Loading took 27.8 s in one frame (worst hitch while joining) | 0.2.22, 16:58 | Hitch summary 16:58:19 | Map and content load on the game thread | Built, tested offline only: loading_responsive, loading_readahead (docs/loading-pipeline.md). Check: the "longest time without a window update" line after a load |
