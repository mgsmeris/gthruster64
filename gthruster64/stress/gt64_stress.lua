-- gThruster64 stress test: a scripted, repeatable Garry's Mod benchmark.
--
-- Installed by "gthruster64 stress" into garrysmod/addons/gt64_stress and removed after the run.
-- It does nothing unless the runner left data/gt64stress/run.json, so normal play is untouched.
-- The same file runs on a stock game and on a game with gThruster64, so both see the same work.
--
-- Timeline (seconds after the map has loaded and settled):
--   flyover   camera flight over the empty map
--   props     physics props dropped and colliding
--   vehicles  jeeps and airboats pushed around
--   npcs      citizens against combine and zombies
--   lua       Lua load typical of a busy server: hooks, timers, traces, net, HUD, 3D2D
--   chaos     everything at once, plus explosions and effects
-- The client records every frame's time; the server records its tick cost. Results go to
-- data/gt64stress/result_<id>.json, then the game quits.

if not file.Exists("gt64stress/run.json", "DATA") then return end
local run = util.JSONToTable(file.Read("gt64stress/run.json", "DATA") or "") or {}
if not run.id then return end
AddCSLuaFile()

local VERSION = 1
local SETTLE = 12          -- seconds after the player spawns before the clock starts
local PHASES = {
    { name = "flyover",  label = "Fly-over",        len = 20 },
    { name = "props",    label = "Physics props",   len = 20 },
    { name = "vehicles", label = "Vehicles",        len = 20 },
    { name = "npcs",     label = "NPC battle",      len = 25 },
    { name = "lua",      label = "Lua stress",      len = 25 },
    { name = "chaos",    label = "Everything",      len = 25 },
}
local TOTAL = 0
for i, p in ipairs(PHASES) do p.start = TOTAL; TOTAL = TOTAL + p.len end

-- Deterministic numbers (same sequence on every run and in both realms).
local function Rng(seed)
    local s = seed % 2147483647
    if s <= 0 then s = s + 2147483646 end
    return function(a, b)
        s = (s * 16807) % 2147483647
        local f = (s - 1) / 2147483646
        if a == nil then return f end
        return a + (b - a) * f
    end
end

local function PhaseAt(t)
    for i, p in ipairs(PHASES) do
        if t < p.start + p.len then return i, p end
    end
    return nil
end

-- The flight path: a slow orbit around the play area with a figure-eight sweep, at a height
-- the server measures once (below the sky, above the ground) and shares.
local function PathAt(center, height, radius, t)
    local a = t * 0.09
    local r = radius * (0.65 + 0.35 * math.sin(t * 0.21))
    local pos = center + Vector(math.cos(a) * r, math.sin(a * 2) * r * 0.6, height + math.sin(t * 0.33) * height * 0.25)
    local look = center + Vector(math.cos(a + 0.6) * r * 0.3, math.sin(a + 0.6) * r * 0.3, 0)
    return pos, (look - pos):Angle()
end

if SERVER then
    util.AddNetworkString("gt64s_load")

    local center, height, radius
    local started = false
    local spawnedPhase = {}
    local spots = {}
    local tickCost, tickCount = 0, 0
    local phaseTick = {}
    local rng = Rng(1337)

    local function Ply() return player.GetAll()[1] end

    -- Where the map is. Many maps keep the spawn in a closed box away from the playable area, so
    -- the spawn point says nothing. Columns on a grid over the whole world are traced down from the
    -- top (through the void and the sky brushes) to the first walkable world surface with open sky
    -- above it; the 3D skybox (around sky_camera) is left out. The centre is the middle of the
    -- densest stretch of such ground, and the camera orbits it high up, below the sky.
    local function DownHit(x, y, ztop, zbot)
        local start, stop = Vector(x, y, ztop), Vector(x, y, zbot)
        for _ = 1, 10 do
            if start.z <= zbot then return nil end
            local tr = util.TraceLine({ start = start, endpos = stop, mask = MASK_SOLID_BRUSHONLY })
            if tr.StartSolid then
                if tr.AllSolid or tr.FractionLeftSolid >= 1 then return nil end
                start = start + (stop - start) * tr.FractionLeftSolid - Vector(0, 0, 4)
            elseif not tr.Hit then
                return nil
            elseif tr.HitSky or tr.HitNoDraw or tr.HitNormal.z < 0.7 then
                start = tr.HitPos - Vector(0, 0, 16)
            else
                return tr
            end
        end
    end

    local function Ground(x, y, ztop, zbot)
        local tr = DownHit(x, y, ztop, zbot)
        if not tr or not tr.HitWorld then return nil end
        local g = tr.HitPos
        if bit.band(util.PointContents(g + Vector(0, 0, 8)), bit.bor(CONTENTS_WATER, CONTENTS_SLIME)) ~= 0 then return nil end
        local up = util.TraceLine({ start = g + Vector(0, 0, 8), endpos = Vector(g.x, g.y, ztop), mask = MASK_SOLID_BRUSHONLY })
        if not up.HitSky then return nil end
        local room = up.HitPos.z - g.z
        if room < 400 then return nil end
        return g, room
    end

    local function Measure()
        local world = game.GetWorld()
        local mins, maxs = world:OBBMins(), world:OBBMaxs()
        if maxs.x - mins.x < 1024 then mins, maxs = Vector(-16384, -16384, -16384), Vector(16384, 16384, 16384) end
        local ztop, zbot = maxs.z - 1, mins.z + 1
        local skycam = ents.FindByClass("sky_camera")[1]
        local skypos = IsValid(skycam) and skycam:GetPos() or nil

        local n = 48
        local sx, sy = (maxs.x - mins.x) / n, (maxs.y - mins.y) / n
        local pts = {}
        for ix = 0, n - 1 do
            for iy = 0, n - 1 do
                local x, y = mins.x + (ix + 0.5) * sx, mins.y + (iy + 0.5) * sy
                if not skypos or math.abs(x - skypos.x) > 4096 or math.abs(y - skypos.y) > 4096 then
                    local g, room = Ground(x, y, ztop, zbot)
                    if g then pts[#pts + 1] = { pos = g, room = room } end
                end
            end
        end

        local c, room
        if #pts > 0 then
            local R2 = 3500 * 3500
            local best, bestN = nil, -1
            for _, p in ipairs(pts) do
                local k = 0
                for _, q in ipairs(pts) do
                    local dx, dy = p.pos.x - q.pos.x, p.pos.y - q.pos.y
                    if dx * dx + dy * dy < R2 and math.abs(p.pos.z - q.pos.z) < 1500 then k = k + 1 end
                end
                if k > bestN then best, bestN = p, k end
            end
            -- the middle of that stretch: mean position, the lowest common sky
            local sum, cnt, zs, rooms = Vector(0, 0, 0), 0, {}, {}
            for _, q in ipairs(pts) do
                local dx, dy = best.pos.x - q.pos.x, best.pos.y - q.pos.y
                if dx * dx + dy * dy < R2 and math.abs(best.pos.z - q.pos.z) < 1500 then
                    sum = sum + q.pos; cnt = cnt + 1; zs[#zs + 1] = q.pos.z; rooms[#rooms + 1] = q.pos.z + q.room
                end
            end
            table.sort(zs); table.sort(rooms)
            c = sum / cnt
            c.z = zs[math.floor(#zs / 2) + 1]
            local sky = rooms[math.max(1, math.floor(#rooms * 0.25))]     -- a sky most of the area is under
            room = sky - c.z
            local spread = 0
            for _, q in ipairs(pts) do
                local dx, dy = c.x - q.pos.x, c.y - q.pos.y
                local d = math.sqrt(dx * dx + dy * dy)
                if d < 3500 and math.abs(c.z - q.pos.z) < 1500 then spread = math.max(spread, d) end
            end
            radius = math.Clamp(spread * 0.7, 1500, 3200)
            print(string.format("gt64s: play area at %d %d %d, %d of %d ground columns, sky %d above, orbit radius %d",
                c.x, c.y, c.z, cnt, #pts, room, radius))
        else
            -- no open ground found: fall back to the spawn point
            c = Ply():GetPos()
            local spawn = ents.FindByClass("info_player_start")[1]
            if IsValid(spawn) then c = spawn:GetPos() end
            local up = util.TraceLine({ start = c + Vector(0, 0, 32), endpos = c + Vector(0, 0, 6000), mask = MASK_SOLID_BRUSHONLY })
            room = up.HitPos.z - c.z
            radius = 2200
            print("gt64s: no open ground found, using the spawn point")
        end
        -- high up: three quarters of the way to the sky, the sway in PathAt stays under it
        height = math.Clamp(room * 0.75, 600, 6000)
        center = c

        -- ground spots on a grid around the centre, for spawning
        for gx = -7, 7 do
            for gy = -7, 7 do
                local g = Ground(c.x + gx * 260, c.y + gy * 260, ztop, zbot)
                if g and math.abs(g.z - c.z) < 1500 then spots[#spots + 1] = g + Vector(0, 0, 8) end
            end
        end
        if #spots == 0 then spots[1] = c + Vector(0, 0, 8) end
        SetGlobalVector("gt64s_center", center)
        SetGlobalFloat("gt64s_height", height)
        SetGlobalFloat("gt64s_radius", radius)
    end

    local function Spot(i) return spots[(i - 1) % #spots + 1] end

    local propModels = {
        "models/props_c17/oildrum001.mdl", "models/props_junk/wood_crate001a.mdl", "models/props_c17/furniturecouch001a.mdl",
        "models/props_interiors/furniture_chair01a.mdl", "models/props_junk/watermelon01.mdl", "models/props_c17/FurnitureTable001a.mdl",
        "models/props_junk/PlasticCrate01a.mdl", "models/props_borealis/bluebarrel001.mdl", "models/props_c17/concrete_barrier001a.mdl",
        "models/props_wasteland/kitchen_shelf001a.mdl",
    }

    local function SpawnProps(n)
        for i = 1, n do
            local e = ents.Create("prop_physics")
            if not IsValid(e) then return end
            e:SetModel(propModels[(i % #propModels) + 1])
            e:SetPos(Spot(i) + Vector(rng(-60, 60), rng(-60, 60), 300 + (i % 7) * 70))
            e:SetAngles(Angle(rng(0, 360), rng(0, 360), 0))
            e:Spawn()
            local ph = e:GetPhysicsObject()
            if IsValid(ph) then ph:Wake(); ph:SetVelocity(Vector(rng(-200, 200), rng(-200, 200), 0)) end
        end
    end

    local vehicles = {}
    local function SpawnVehicles(n)
        for i = 1, n do
            local e = ents.Create("prop_vehicle_jeep")
            if not IsValid(e) then return end
            if i % 4 == 0 then
                e:Remove()
                e = ents.Create("prop_vehicle_airboat")
                e:SetModel("models/airboat.mdl")
                e:SetKeyValue("vehiclescript", "scripts/vehicles/airboat.txt")
            else
                e:SetModel("models/buggy.mdl")
                e:SetKeyValue("vehiclescript", "scripts/vehicles/jeep_test.txt")
            end
            e:SetPos(Spot(i * 7) + Vector(0, 0, 40))
            e:SetAngles(Angle(0, rng(0, 360), 0))
            e:Spawn()
            e:Activate()
            vehicles[#vehicles + 1] = e
        end
    end

    local function SpawnNPCs(n)
        local kinds = {
            { "npc_citizen", "weapon_smg1" }, { "npc_combine_s", "weapon_ar2" }, { "npc_metropolice", "weapon_pistol" },
            { "npc_zombie" }, { "npc_citizen", "weapon_shotgun" }, { "npc_combine_s", "weapon_smg1" },
        }
        for i = 1, n do
            local k = kinds[(i % #kinds) + 1]
            local e = ents.Create(k[1])
            if not IsValid(e) then return end
            e:SetPos(Spot(i * 3 + 1) + Vector(rng(-40, 40), rng(-40, 40), 4))
            e:SetAngles(Angle(0, rng(0, 360), 0))
            if k[2] then e:SetKeyValue("additionalequipment", k[2]) end
            if k[1] == "npc_citizen" then e:SetKeyValue("citizentype", "3") end
            e:Spawn()
            e:Activate()
        end
    end

    -- Lua load in the shape busy servers have: many small hooks and timers, entity scans,
    -- traces and net traffic every tick, with garbage made along the way.
    local luaOn = false
    local function StartLuaLoad()
        luaOn = true
        local data = {}
        for i = 1, 64 do data[i] = { pos = Vector(i, i * 2, i * 3), ang = Angle(i, 0, 0), name = "item" .. i, value = i } end
        for h = 1, 150 do
            hook.Add("Think", "gt64s_think_" .. h, function()
                local acc = Vector(0, 0, 0)
                for i = 1, #data, 4 do
                    local d = data[i]
                    acc = acc + d.pos * 0.5
                    acc:Normalize()
                    d.value = d.value + acc:Length()
                end
                if h % 10 == 0 then data[h % 64 + 1].name = string.format("item_%d_%.2f", h, acc.x) end
            end)
        end
        for t = 1, 300 do
            timer.Create("gt64s_timer_" .. t, 0.1, 0, function()
                local s = 0
                for i = 1, 20 do s = s + math.sin(i * t) end
                data[t % 64 + 1].value = s
            end)
        end
        hook.Add("Tick", "gt64s_scan", function()
            if not center then return end
            local n = 0
            for _, e in ipairs(ents.FindInSphere(center, 2500)) do
                if IsValid(e) then
                    local p = e:GetPos()
                    if e:GetClass() ~= "" and p:DistToSqr(center) > 100 then n = n + 1 end
                end
            end
            for i = 1, 120 do
                local a = i * 0.0523
                util.TraceLine({ start = center + Vector(0, 0, 64), endpos = center + Vector(math.cos(a) * 2000, math.sin(a) * 2000, -200), mask = MASK_SHOT })
            end
            net.Start("gt64s_load")
            net.WriteUInt(n, 16)
            for i = 1, 48 do net.WriteVector(data[i].pos); net.WriteFloat(data[i].value) end
            net.Broadcast()
        end)
    end

    local explosionsOn = false
    local function StartChaos()
        explosionsOn = true
        SpawnProps(120)
        SpawnNPCs(16)
        timer.Create("gt64s_boom", 0.6, 0, function()
            local p = Spot(math.floor(rng(1, #spots + 1)))
            local ex = ents.Create("env_explosion")
            ex:SetPos(p + Vector(0, 0, 20))
            ex:SetKeyValue("iMagnitude", "60")
            ex:SetKeyValue("spawnflags", "0")    -- full explosion; the camera player is in god mode
            ex:Spawn()
            ex:Fire("Explode", "", 0)
            ex:Fire("Kill", "", 0.5)
            local fx = EffectData(); fx:SetOrigin(p); fx:SetMagnitude(4); fx:SetScale(2)
            util.Effect("Sparks", fx, true, true)
        end)
    end

    hook.Add("PlayerInitialSpawn", "gt64s_ply", function(ply)
        timer.Simple(1, function()
            if not IsValid(ply) then return end
            ply:GodEnable()
            ply:AddFlags(FL_NOTARGET)
            ply:SetMoveType(MOVETYPE_NOCLIP)
            ply:StripWeapons()
            Measure()
            timer.Simple(SETTLE, function()
                SetGlobalFloat("gt64s_start", CurTime())
                started = true
            end)
        end)
    end)

    -- the camera player follows the path, so what the camera sees is networked to it
    hook.Add("SetupPlayerVisibility", "gt64s_pvs", function(ply) if center then AddOriginToPVS(center) end end)

    local lastPhase = 0
    hook.Add("Think", "gt64s_driver", function()
        if not started then return end
        local t = CurTime() - GetGlobalFloat("gt64s_start")
        local ply = Ply()
        if IsValid(ply) and center then
            local pos = PathAt(center, height, radius, t)
            ply:SetPos(pos - Vector(0, 0, 64))
        end
        local i, p = PhaseAt(t)
        if not i then return end
        if i ~= lastPhase then
            lastPhase = i
            if p.name == "props" then SpawnProps(220)
            elseif p.name == "vehicles" then SpawnVehicles(20)
            elseif p.name == "npcs" then SpawnNPCs(36)
            elseif p.name == "lua" then StartLuaLoad()
            elseif p.name == "chaos" then StartChaos() end
        end
        if p.name == "vehicles" or p.name == "chaos" then
            -- push vehicles around so their physics and suspension stay active
            for k, v in ipairs(vehicles) do
                if IsValid(v) and (engine.TickCount() + k) % 33 == 0 then
                    local ph = v:GetPhysicsObject()
                    if IsValid(ph) then ph:ApplyForceCenter(Vector(rng(-1, 1), rng(-1, 1), 0.6) * ph:GetMass() * 260) end
                end
            end
        end
    end)

    -- server tick cost per phase, from the Tick hook's spacing
    local lastTick = SysTime()
    hook.Add("Tick", "gt64s_tickclock", function()
        local now = SysTime()
        if started then
            local i = PhaseAt(CurTime() - GetGlobalFloat("gt64s_start"))
            if i then
                local pt = phaseTick[i] or { n = 0, sum = 0 }
                pt.n = pt.n + 1; pt.sum = pt.sum + (now - lastTick)
                phaseTick[i] = pt
            end
        end
        lastTick = now
    end)

    net.Receive("gt64s_load", function() end)
    util.AddNetworkString("gt64s_done")
    net.Receive("gt64s_done", function()
        local out = {}
        for i, p in ipairs(PHASES) do
            local pt = phaseTick[i]
            out[p.name] = pt and { ticks = pt.n, avgTickMs = pt.sum / math.max(pt.n, 1) * 1000 } or nil
        end
        file.Write("gt64stress/server_" .. run.id .. ".json", util.TableToJSON({ phases = out, entities = #ents.GetAll() }))
        timer.Simple(2, function() game.ConsoleCommand("quit\n") end)
    end)
    return
end

-- CLIENT -------------------------------------------------------------------------------------

local frames = {}            -- { t, ms, phase, luaMs }
local luaClock = 0           -- seconds spent in this file's client hooks during the current frame
local focusLost = 0
local lastFrame
local done = false
local models = {}
local hudOn, d3d2dOn = false, false
local netBytes = 0

local function Timed(fn)
    return function(...)
        local t = SysTime()
        local r = fn(...)
        luaClock = luaClock + (SysTime() - t)
        return r
    end
end

net.Receive("gt64s_load", Timed(function(len)
    netBytes = netBytes + len / 8
    local n = net.ReadUInt(16)
    local s = 0
    for i = 1, 48 do local v = net.ReadVector(); s = s + v.x + net.ReadFloat() end
end))

local function Started() return GetGlobalFloat("gt64s_start", 0) > 0 end
local function Clock() return CurTime() - GetGlobalFloat("gt64s_start", 0) end

hook.Add("CalcView", "gt64s_cam", function(ply, origin, angles, fov)
    if not Started() then return end
    local center = GetGlobalVector("gt64s_center")
    local pos, ang = PathAt(center, GetGlobalFloat("gt64s_height"), GetGlobalFloat("gt64s_radius"), Clock())
    return { origin = pos, angles = ang, fov = 80, drawviewer = false }
end)

hook.Add("HUDShouldDraw", "gt64s_hud", function(name)
    if name == "CHudCrosshair" or name == "CHudWeaponSelection" then return false end
end)

local function StartClientLua()
    hudOn = true
    d3d2dOn = true
    local center = GetGlobalVector("gt64s_center")
    for i = 1, 120 do
        local m = ClientsideModel(i % 2 == 0 and "models/props_junk/watermelon01.mdl" or "models/props_c17/oildrum001.mdl")
        if IsValid(m) then models[#models + 1] = m end
    end
    hook.Add("Think", "gt64s_cl_think", Timed(function()
        local t = CurTime()
        for i, m in ipairs(models) do
            local a = t * 0.8 + i * 0.31
            m:SetPos(center + Vector(math.cos(a) * (300 + i * 6), math.sin(a) * (300 + i * 6), 120 + math.sin(a * 3) * 60))
            m:SetAngles(Angle(0, a * 57.3, 0))
        end
        local near = 0
        local eye = EyePos()
        for _, e in ipairs(ents.GetAll()) do
            if IsValid(e) and e:GetPos():DistToSqr(eye) < 4000000 then near = near + 1 end
        end
    end))
end

hook.Add("HUDPaint", "gt64s_hud_paint", Timed(function()
    if not Started() then
        draw.SimpleText("gThruster64 stress test: loading", "DermaLarge", ScrW() / 2, ScrH() / 2, color_white, TEXT_ALIGN_CENTER)
        return
    end
    local i, p = PhaseAt(Clock())
    if p then
        draw.SimpleText(string.format("%s  %d / %d", p.label, i, #PHASES), "DermaLarge", 40, 40, color_white)
        draw.SimpleText(string.format("%.0f s", math.max(0, p.start + p.len - Clock())), "DermaDefault", 40, 78, color_white)
    end
    if not hudOn then return end
    -- a scoreboard-like grid and many small labels, redrawn every frame
    for r = 0, 19 do
        for c = 0, 19 do
            surface.SetDrawColor(20 + c * 8, 40 + r * 6, 90, 140)
            surface.DrawRect(ScrW() - 420 + c * 20, 120 + r * 20, 18, 18)
        end
    end
    for k = 1, 100 do
        draw.SimpleText("player_" .. k .. "  " .. (k * 37 % 1000), "DermaDefault", 40 + (k % 4) * 160, 120 + math.floor(k / 4) * 16, Color(255, 255, 255, 200))
    end
end))

hook.Add("PostDrawTranslucentRenderables", "gt64s_3d2d", Timed(function(depth, sky)
    if not d3d2dOn or sky then return end
    local eye = EyePos()
    local n = 0
    for _, e in ipairs(ents.GetAll()) do
        if n >= 80 then break end
        if IsValid(e) and (e:IsNPC() or e:IsVehicle()) and e:GetPos():DistToSqr(eye) < 9000000 then
            n = n + 1
            local ang = (eye - e:GetPos()):Angle()
            cam.Start3D2D(e:GetPos() + Vector(0, 0, 90), Angle(0, ang.y - 90, 90), 0.25)
                draw.SimpleText(e:GetClass() .. " #" .. e:EntIndex(), "DermaLarge", 0, 0, color_white, TEXT_ALIGN_CENTER)
                draw.SimpleText(string.format("%d hp", e:Health()), "DermaDefault", 0, 30, Color(120, 255, 120), TEXT_ALIGN_CENTER)
            cam.End3D2D()
        end
    end
end))

local lastClientPhase = 0
hook.Add("PostRender", "gt64s_clock", function()
    local now = SysTime()
    if not Started() or done then lastFrame = now; luaClock = 0; return end
    local t = Clock()
    local i, p = PhaseAt(t)
    if lastFrame and i then
        frames[#frames + 1] = { math.Round(t, 4), math.Round((now - lastFrame) * 1000, 4), i, math.Round(luaClock * 1000, 4) }
        if not system.HasFocus() then focusLost = focusLost + 1 end
    end
    if i and i ~= lastClientPhase then
        lastClientPhase = i
        if p.name == "lua" then StartClientLua() end
    end
    lastFrame = now
    luaClock = 0
    if not i and t > TOTAL then
        done = true
        local phases = {}
        for k, ph in ipairs(PHASES) do phases[k] = { name = ph.name, label = ph.label, start = ph.start, len = ph.len } end
        local result = {
            version = VERSION, id = run.id, mode = run.mode, map = game.GetMap(),
            width = ScrW(), height = ScrH(), phases = phases, frames = frames,
            focusLostFrames = focusLost, netBytes = netBytes, entities = #ents.GetAll(),
            gmodVersion = VERSIONSTR, branch = BRANCH, jit = jit and jit.version or "",
        }
        file.CreateDir("gt64stress")
        file.Write("gt64stress/result_" .. run.id .. ".json", util.TableToJSON(result))
        net.Start("gt64s_done"); net.SendToServer()
    end
end)
