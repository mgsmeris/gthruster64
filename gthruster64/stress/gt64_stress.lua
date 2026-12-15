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
--   lua       Lua load in the shape of a busy RP server's addons: scripted entities drawn from Lua,
--             vehicle lights, lens flares, window rain, precipitation, clouds, a chatbox, eye
--             targets, first-person legs, car effects, derma panels, 3D2D panels, hook fan-out,
--             timers, sql, net tables, NW vars, traces and hulls, entity scans, JSON and strings
--   chaos     everything at once, plus explosions and effects
-- The client records every frame's time; the server records its tick cost. Results go to
-- data/gt64stress/result_<id>.json; the runner then closes the game.

if not file.Exists("gt64stress/run.json", "DATA") then return end
local run = util.JSONToTable(file.Read("gt64stress/run.json", "DATA") or "") or {}
if not run.id then return end

-- Every piece of Lua load is a named workload: its calls and time are counted and reported, so
-- the report shows that each one ran and what it cost.
local W, Wn = {}, {}
local luaClock = 0           -- seconds spent in this file's client hooks during the current frame
local function Work(name, fn)
    local w = W[name]
    if not w then w = { n = 0, t = 0 }; W[name] = w; Wn[#Wn + 1] = name end
    return function(...)
        local s = SysTime()
        local a, b, c = fn(...)
        local d = SysTime() - s
        w.n = w.n + 1; w.t = w.t + d
        luaClock = luaClock + d
        return a, b, c
    end
end
local function Workloads()
    local out = {}
    for _, name in ipairs(Wn) do out[#out + 1] = { name, W[name].n, math.Round(W[name].t * 1000, 3) } end
    return out
end

-- A scripted entity like the item, vendor and prop entities RP gamemodes are full of: drawn from
-- Lua (DrawModel, light colour, a 3D2D label from networked vars), thinking on the server.
do
    local ENT = { Type = "anim", Base = "base_anim", PrintName = "gt64s item", Spawnable = false }
    local itemModels = { "models/props_junk/cardboard_box001a.mdl", "models/props_lab/box01a.mdl", "models/props_junk/garbage_metalcan001a.mdl", "models/props_c17/consolebox01a.mdl" }
    if SERVER then
        function ENT:Initialize()
            self:SetModel(itemModels[self:EntIndex() % #itemModels + 1])
            self:PhysicsInit(SOLID_VPHYSICS)
            self:SetMoveType(MOVETYPE_VPHYSICS)
            self:SetSolid(SOLID_VPHYSICS)
            local ph = self:GetPhysicsObject()
            if IsValid(ph) then ph:Wake() end
            self:SetNWString("gt64s_name", "Item " .. self:EntIndex())
            self:SetNWInt("gt64s_v", 0)
        end
        ENT.Think = Work("scripted entity think (server)", function(self)
            self:SetNWInt("gt64s_v", (self:GetNWInt("gt64s_v", 0) + 1) % 1000)
            self:NextThink(CurTime() + 0.1)
            return true
        end)
    else
        ENT.Draw = Work("scripted entity draw", function(self, flags)
            self:DrawModel(flags)
            local p = self:GetPos()
            local lc = render.GetLightColor(p)
            if EyePos():DistToSqr(p) < 2250000 then
                local ang = EyeAngles()
                cam.Start3D2D(p + Vector(0, 0, 30), Angle(0, ang.y - 90, 90), 0.1)
                    draw.RoundedBox(4, -70, -12, 140, 24, Color(0, 0, 0, 160))
                    draw.SimpleText(self:GetNWString("gt64s_name", "?") .. "  " .. self:GetNWInt("gt64s_v", 0), "DermaDefault", 0, 0,
                        Color(255, math.Clamp(lc.y * 255, 60, 255), 255), TEXT_ALIGN_CENTER, TEXT_ALIGN_CENTER)
                cam.End3D2D()
            end
        end)
    end
    scripted_ents.Register(ENT, "gt64s_item")
end
AddCSLuaFile()

local VERSION = 1
local SETTLE = 8           -- seconds after the player spawns before the clock starts
local PHASES = {
    { name = "flyover",  label = "Fly-over",        len = 15 },
    { name = "props",    label = "Physics props",   len = 15 },
    { name = "vehicles", label = "Vehicles",        len = 15 },
    { name = "npcs",     label = "NPC battle",      len = 18 },
    { name = "lua",      label = "Lua stress",      len = 18 },
    { name = "chaos",    label = "Everything",      len = 18 },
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
    local items = {}
    local function StartLuaLoad()
        luaOn = true
        -- scripted entities, thinking and networking their state
        for i = 1, 80 do
            local e = ents.Create("gt64s_item")
            if IsValid(e) then
                e:SetPos(Spot(i * 5 + 2) + Vector(rng(-50, 50), rng(-50, 50), 40))
                e:Spawn()
                items[#items + 1] = e
            end
        end

        -- many small hooks and timers doing table and vector work
        local data = {}
        for i = 1, 64 do data[i] = { pos = Vector(i, i * 2, i * 3), ang = Angle(i, 0, 0), name = "item" .. i, value = i } end
        for h = 1, 60 do
            hook.Add("Think", "gt64s_think_" .. h, Work("think hooks (server)", function()
                local acc = Vector(0, 0, 0)
                for i = 1, #data, 4 do
                    local d = data[i]
                    acc = acc + d.pos * 0.5
                    acc:Normalize()
                    d.value = d.value + acc:Length()
                end
                if h % 10 == 0 then data[h % 64 + 1].name = string.format("item_%d_%.2f", h, acc.x) end
            end))
        end
        for t = 1, 120 do
            timer.Create("gt64s_timer_" .. t, 0.1, 0, Work("timers (server)", function()
                local s = 0
                for i = 1, 20 do s = s + math.sin(i * t) end
                data[t % 64 + 1].value = s
            end))
        end

        -- entity scans, traces and a net message every tick
        hook.Add("Tick", "gt64s_scan", Work("entity scan and traces (server)", function()
            if not center or engine.TickCount() % 3 ~= 0 then return end
            local n, list = 0, {}
            for _, e in ipairs(ents.FindInSphere(center, 2500)) do
                if IsValid(e) then
                    local p = e:GetPos()
                    if e:GetClass() ~= "" and p:DistToSqr(center) > 100 then n = n + 1; list[n] = { e, p:DistToSqr(center) } end
                end
            end
            table.sort(list, function(x, y) return x[2] < y[2] end)
            for i = 1, 40 do
                local a = i * 0.157
                util.TraceLine({ start = center + Vector(0, 0, 64), endpos = center + Vector(math.cos(a) * 2000, math.sin(a) * 2000, -200), mask = MASK_SHOT })
            end
            net.Start("gt64s_load")
            net.WriteUInt(n, 16)
            for i = 1, 48 do net.WriteVector(data[i].pos); net.WriteFloat(data[i].value) end
            net.Broadcast()
        end))
        hook.Add("Tick", "gt64s_hulls", Work("trace hulls (server)", function()
            if engine.TickCount() % 2 ~= 0 then return end
            for i = 1, 15 do
                local p = Spot(i * 3)
                util.TraceHull({ start = p + Vector(0, 0, 80), endpos = p + Vector(0, 0, 4), mins = Vector(-16, -16, 0), maxs = Vector(16, 16, 72), mask = MASK_PLAYERSOLID })
            end
        end))
        hook.Add("Tick", "gt64s_npcs", Work("NPC queries (server)", function()
            if engine.TickCount() % 2 ~= 0 then return end
            for _, e in ipairs(ents.GetAll()) do
                if IsValid(e) and e:IsNPC() then
                    local en = e:GetEnemy()
                    local w = e:GetActiveWeapon()
                    local st = e:GetNPCState()
                    local hp = e:Health()
                    if IsValid(en) then local d = e:GetPos():Distance(en:GetPos()) end
                    if IsValid(w) then local c = w:GetClass() end
                end
            end
        end))
        hook.Add("Tick", "gt64s_phys", Work("physics reads (server)", function()
            if engine.TickCount() % 4 ~= 0 then return end
            for _, e in ipairs(ents.FindByClass("prop_physics")) do
                local ph = e:GetPhysicsObject()
                if IsValid(ph) then
                    local v = ph:GetVelocity()
                    if not ph:IsAsleep() and v:LengthSqr() > 1e6 then ph:SetVelocity(v * 0.9) end
                end
            end
        end))
        hook.Add("Tick", "gt64s_nw", Work("NW var writes (server)", function()
            local tc = engine.TickCount()
            if #items == 0 then return end
            for i = 1, 10 do
                local e = items[(tc * 10 + i) % #items + 1]
                if IsValid(e) then
                    e:SetNWVector("gt64s_p", e:GetPos())
                    if i % 10 == 0 then e:SetNWString("gt64s_name", "Item " .. e:EntIndex() .. " #" .. tc % 100) end
                end
            end
        end))
        hook.Add("Tick", "gt64s_churn", Work("timer churn (server)", function()
            for i = 1, 5 do timer.Simple(0, function() data[i].value = data[i].value * 0.99 end) end
        end))
        for k = 1, 60 do hook.Add("GT64SEvent", "gt64s_sl" .. k, function(a, b) if a == -1 then return b end end) end
        hook.Add("Tick", "gt64s_hookrun", Work("hook.Run fan-out (server)", function()
            for i = 1, 2 do hook.Run("GT64SEvent", i, center) end
        end))
        timer.Create("gt64s_nettable", 0.2, 0, Work("net tables (server)", function()
            local t = {}
            for i = 1, 30 do t[i] = { id = i, name = data[i].name, value = data[i].value, pos = data[i].pos } end
            net.Start("gt64s_tbl")
            net.WriteTable(t)
            net.Broadcast()
        end))
        sql.Query("CREATE TABLE IF NOT EXISTS gt64s_bench (k TEXT PRIMARY KEY, v INTEGER)")
        timer.Create("gt64s_sql", 0.25, 0, Work("sql (server)", function()
            local k = "k" .. engine.TickCount() % 200
            sql.Query("INSERT OR REPLACE INTO gt64s_bench (k, v) VALUES (" .. sql.SQLStr(k) .. ", " .. engine.TickCount() .. ")")
            sql.Query("SELECT * FROM gt64s_bench WHERE v > 0 ORDER BY v DESC LIMIT 20")
        end))
        hook.Add("Tick", "gt64s_json", Work("json and strings (server)", function()
            if engine.TickCount() % 10 ~= 0 then return end
            local t = {}
            for i = 1, 50 do t[i] = { id = i, name = data[i % 64 + 1].name, v = data[i % 64 + 1].value } end
            local js = util.TableToJSON(t)
            local back = util.JSONToTable(js)
            local parts = string.Explode(",", js)
            local u = string.format("%d parts %d bytes", #parts, #js):upper():gsub("PARTS", "p")
        end))
    end

    local explosionsOn = false
    local function StartChaos()
        explosionsOn = true
        SpawnProps(60)
        SpawnNPCs(8)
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
    util.AddNetworkString("gt64s_tbl")
    util.AddNetworkString("gt64s_done")
    net.Receive("gt64s_done", function()
        local out = {}
        for i, p in ipairs(PHASES) do
            local pt = phaseTick[i]
            out[p.name] = pt and { ticks = pt.n, avgTickMs = pt.sum / math.max(pt.n, 1) * 1000 } or nil
        end
        sql.Query("DROP TABLE IF EXISTS gt64s_bench")
        file.Write("gt64stress/server_" .. run.id .. ".json", util.TableToJSON({ phases = out, entities = #ents.GetAll(), workloads = Workloads() }))
    end)
    return
end

-- CLIENT -------------------------------------------------------------------------------------

local frames = {}            -- { t, ms, phase, luaMs }
local focusLost = 0
local lastFrame
local done = false
local models = {}
local panels = {}
local netBytes = 0

local function Timed(fn)
    return function(...)
        local t = SysTime()
        local r = fn(...)
        luaClock = luaClock + (SysTime() - t)
        return r
    end
end

net.Receive("gt64s_load", Work("net messages", function(len)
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

net.Receive("gt64s_tbl", Work("net tables", function(len)
    netBytes = netBytes + len / 8
    local t = net.ReadTable()
    local s = 0
    for _, v in ipairs(t) do s = s + v.value end
end))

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
end))

-- The Lua scene: client workloads in the shape of a busy RP server's addons.
local function StartClientLua()
    local center = GetGlobalVector("gt64s_center")
    local flyHeight = GetGlobalFloat("gt64s_height")
    local glow = Material("sprites/light_glow02_add")
    local warp = Material("effects/water_warp01")
    local smokeMat = Material("particle/particle_smokegrenade")
    local smoke = "particle/particle_smokegrenade"
    local rr = Rng(4242)

    -- clientside models moved every frame
    for i = 1, 60 do
        local m = ClientsideModel(i % 2 == 0 and "models/props_junk/watermelon01.mdl" or "models/props_c17/oildrum001.mdl")
        if IsValid(m) then models[#models + 1] = m end
    end
    hook.Add("Think", "gt64s_w_csmodels", Work("clientside models", function()
        local t = CurTime()
        for i, m in ipairs(models) do
            local a = t * 0.8 + i * 0.31
            m:SetPos(center + Vector(math.cos(a) * (300 + i * 6), math.sin(a) * (300 + i * 6), 120 + math.sin(a * 3) * 60))
            m:SetAngles(Angle(0, a * 57.3, 0))
        end
    end))

    -- vehicle lights: attachment-style offsets, pixel visibility, sprites, light colour, dynamic lights
    local pixvis = {}
    hook.Add("PostDrawTranslucentRenderables", "gt64s_w_vehlights", Work("vehicle lights", function(depth, sky)
        if sky then return end
        render.SetMaterial(glow)
        local eye = EyePos()
        local lit = 0
        for _, v in ipairs(ents.FindByClass("prop_vehicle_*")) do
            if IsValid(v) then
                local h = pixvis[v]
                if not h then h = {}; pixvis[v] = h end
                for k = 1, 4 do
                    local p = v:LocalToWorld(Vector(k <= 2 and 80 or -90, k % 2 == 0 and 30 or -30, 30))
                    h[k] = h[k] or util.GetPixelVisibleHandle()
                    local vis = util.PixelVisible(p, 8, h[k])
                    local lc = render.GetLightColor(p)
                    if vis > 0 then
                        local c = k <= 2 and Color(255, 240, 200, 255) or Color(255, 30 + lc.x * 40, 20, 255)
                        render.DrawSprite(p, 48 * vis, 48 * vis, c)
                    end
                end
                if lit < 4 and v:GetPos():DistToSqr(eye) < 9000000 then
                    lit = lit + 1
                    local dl = DynamicLight(v:EntIndex())
                    if dl then
                        dl.pos = v:LocalToWorld(Vector(110, 0, 30))
                        dl.r, dl.g, dl.b = 255, 230, 190
                        dl.brightness = 2
                        dl.Decay = 1000
                        dl.Size = 400
                        dl.DieTime = CurTime() + 0.1
                    end
                end
            end
        end
    end))

    -- lens flares: pixel visibility on world lights, then screen-space flare chains on the HUD
    local flarePts, flareVis, flareScreen = {}, {}, {}
    for i = 1, 24 do
        local a = i / 24 * math.pi * 2
        flarePts[i] = center + Vector(math.cos(a) * 1600, math.sin(a) * 1600, 250 + (i % 5) * 60)
        flareVis[i] = util.GetPixelVisibleHandle()
    end
    hook.Add("PostDrawTranslucentRenderables", "gt64s_w_flarevis", Work("lens flares", function(depth, sky)
        if sky then return end
        render.SetMaterial(glow)
        for i, p in ipairs(flarePts) do
            local v = util.PixelVisible(p, 16, flareVis[i])
            render.DrawSprite(p, 64, 64, color_white)
            local sp = p:ToScreen()
            flareScreen[i] = (sp.visible and v > 0) and { sp.x, sp.y, v } or nil
        end
    end))
    hook.Add("HUDPaint", "gt64s_w_flaredraw", Work("lens flares", function()
        surface.SetMaterial(glow)
        local cx, cy = ScrW() / 2, ScrH() / 2
        for i = 1, #flarePts do
            local f = flareScreen[i]
            if f then
                for k = 1, 4 do
                    surface.SetDrawColor(255, 220, 180, 60 * f[3])
                    surface.DrawTexturedRectRotated(f[1] + (cx - f[1]) * k * 0.4, f[2] + (cy - f[2]) * k * 0.4, 80 / k, 80 / k, k * 20)
                end
            end
        end
    end))

    -- window rain: refraction quads drawn over the screen
    local drops = {}
    for i = 1, 30 do drops[i] = { x = rr(), y = rr(), s = 8 + (i % 7) * 4, v = 0.05 + (i % 5) * 0.02 } end
    hook.Add("RenderScreenspaceEffects", "gt64s_w_rain", Work("window rain", function()
        render.UpdateRefractTexture()
        render.SetMaterial(warp)
        local w, h, ft = ScrW(), ScrH(), FrameTime()
        for _, d in ipairs(drops) do
            d.y = d.y + d.v * ft
            if d.y > 1 then d.y = 0 end
            render.DrawScreenQuadEx(d.x * w, d.y * h, d.s, d.s * 1.6)
        end
    end))

    -- precipitation: a particle emitter around the camera plus roof and splash traces
    local emitter = ParticleEmitter(EyePos(), false)
    hook.Add("Think", "gt64s_w_precip", Work("precipitation", function()
        local eye = EyePos()
        util.TraceLine({ start = eye, endpos = eye + Vector(0, 0, 4000), mask = MASK_SOLID_BRUSHONLY })
        emitter:SetPos(eye)
        for i = 1, 10 do
            local pt = emitter:Add(smoke, eye + Vector(rr(-1500, 1500), rr(-1500, 1500), rr(200, 600)))
            if pt then
                pt:SetVelocity(Vector(0, 0, -900))
                pt:SetDieTime(1.2)
                pt:SetStartAlpha(120); pt:SetEndAlpha(0)
                pt:SetStartSize(4); pt:SetEndSize(2)
                pt:SetGravity(Vector(0, 0, -300))
            end
        end
        for i = 1, 8 do
            local a = i * 0.785
            util.TraceLine({ start = eye, endpos = eye + Vector(math.cos(a) * 800, math.sin(a) * 800, -2000), mask = MASK_SOLID_BRUSHONLY })
        end
    end))

    -- clouds: large quads in the sky
    hook.Add("PostDrawTranslucentRenderables", "gt64s_w_clouds", Work("clouds", function(depth, sky)
        if sky then return end
        render.SetMaterial(smokeMat)
        local t = CurTime()
        for i = 1, 16 do
            local a = i * 0.39 + t * 0.01
            render.DrawQuadEasy(center + Vector(math.cos(a) * 3000, math.sin(a) * 3000, flyHeight + 400), Vector(0, 0, -1), 900, 900, Color(255, 255, 255, 40), i * 9)
        end
    end))

    -- chatbox: markup re-parsed ten times a second, outlined text, word wrap measured every frame
    local words = { "hello", "anyone", "selling", "car", "for", "cheap", "meet", "at", "the", "bank", "police", "on", "their", "way", "lol" }
    local chat = {}
    for i = 1, 40 do
        local t = {}
        for k = 1, 6 + i % 9 do t[k] = words[(i * k) % #words + 1] end
        chat[i] = { name = "Player" .. i, text = table.concat(t, " "), col = Color(80 + (i * 4) % 175, 160, 255 - (i * 3) % 200) }
    end
    local parsed, parsedAt = {}, -1
    hook.Add("HUDPaint", "gt64s_w_chat", Work("chatbox", function()
        local x, y = 40, ScrH() - 760
        draw.RoundedBox(6, x - 10, y - 10, 560, 720, Color(0, 0, 0, 150))
        surface.SetFont("ChatFont")
        local now = CurTime()
        if now - parsedAt > 0.1 then
            parsedAt = now
            for i = 1, 8 do parsed[i] = markup.Parse("<font=ChatFont><color=255,200,120>" .. chat[i].name .. "</color>: " .. chat[i].text .. "</font>", 520) end
        end
        for i = 1, 8 do parsed[i]:Draw(x, y + (i - 1) * 18, TEXT_ALIGN_LEFT, TEXT_ALIGN_TOP) end
        y = y + 160
        for i = 9, 24 do
            local line = chat[i]
            local pre = line.name .. ": "
            local pw = surface.GetTextSize(pre)
            draw.SimpleTextOutlined(pre, "ChatFont", x, y, line.col, TEXT_ALIGN_LEFT, TEXT_ALIGN_TOP, 1, color_black)
            local cur, cx = {}, x + pw
            for _, wd in ipairs(string.Explode(" ", line.text)) do
                local ww = surface.GetTextSize(wd .. " ")
                if cx + ww > x + 300 and #cur > 0 then
                    draw.SimpleTextOutlined(table.concat(cur, " "), "ChatFont", x + pw, y, color_white, TEXT_ALIGN_LEFT, TEXT_ALIGN_TOP, 1, color_black)
                    y = y + 14; cur = {}; cx = x + pw
                end
                cur[#cur + 1] = wd; cx = cx + ww
            end
            draw.SimpleTextOutlined(table.concat(cur, " "), "ChatFont", x + pw, y, color_white, TEXT_ALIGN_LEFT, TEXT_ALIGN_TOP, 1, color_black)
            y = y + 14
        end
    end))

    -- eye targets: head bones, eye attachments and visibility traces for every NPC and player
    hook.Add("Think", "gt64s_w_eyes", Work("eye targets", function()
        local eye = EyePos()
        local lp = LocalPlayer()
        for _, e in ipairs(ents.FindInSphere(center, 4000)) do
            if IsValid(e) and (e:IsNPC() or e:IsPlayer()) then
                local b = e:LookupBone("ValveBiped.Bip01_Head1")
                local hp = b and e:GetBonePosition(b) or e:EyePos()
                local att = e:LookupAttachment("eyes")
                local at = att and att > 0 and e:GetAttachment(att)
                local tr = util.TraceLine({ start = eye, endpos = hp, filter = { lp, e }, mask = MASK_VISIBLE })
                e.gt64sSeen = not tr.Hit
                local ea = e:EyeAngles()
            end
        end
    end))

    -- first-person legs: player models with manipulated bones, set up and drawn from Lua
    local legs = {}
    for i = 1, 3 do
        local m = ClientsideModel("models/player/kleiner.mdl")
        if IsValid(m) then m:SetNoDraw(true); legs[#legs + 1] = m end
    end
    hook.Add("PostDrawOpaqueRenderables", "gt64s_w_legs", Work("legs", function(depth, sky)
        if sky then return end
        local t = CurTime()
        for i, m in ipairs(legs) do
            local a = t * 0.5 + i
            m:SetPos(center + Vector(math.cos(a) * 200 * i, math.sin(a) * 200 * i, 0))
            m:SetAngles(Angle(0, a * 57, 0))
            local head = m:LookupBone("ValveBiped.Bip01_Head1")
            if head then m:ManipulateBoneScale(head, Vector(1, 1, 1) * (1 + math.sin(t) * 0.2)) end
            m:SetupBones()
            render.SetColorModulation(1, 0.9, 0.9)
            m:DrawModel()
            render.SetColorModulation(1, 1, 1)
        end
    end))

    -- car effects: exhaust smoke from every vehicle
    local carEm = ParticleEmitter(center, false)
    hook.Add("Think", "gt64s_w_careffects", Work("car effects", function()
        for _, v in ipairs(ents.FindByClass("prop_vehicle_*")) do
            if IsValid(v) then
                local pt = carEm:Add(smoke, v:LocalToWorld(Vector(-90, 20, 20)))
                if pt then
                    pt:SetVelocity(v:GetVelocity() * 0.2 + Vector(rr(-20, 20), rr(-20, 20), rr(10, 30)))
                    pt:SetDieTime(1.5)
                    pt:SetStartAlpha(60); pt:SetEndAlpha(0)
                    pt:SetStartSize(8); pt:SetEndSize(40)
                    pt:SetRoll(rr(0, 360))
                    pt:SetColor(120, 120, 120)
                end
            end
        end
    end))

    -- derma: an inventory list and a label grid, updated every frame, painted from Lua. If
    -- something closes them (the game can remove screen panels), they are built again.
    local frame, lines, labels
    local function BuildDerma()
        for _, p in ipairs(panels) do if IsValid(p) then p:Remove() end end
        frame = vgui.Create("DFrame")
        frame:SetSize(420, 480); frame:SetPos(ScrW() - 460, 120)
        frame:SetTitle("Inventory"); frame:ShowCloseButton(false); frame:SetDraggable(false)
        frame.Paint = function(pnl, w, h) draw.RoundedBox(8, 0, 0, w, h, Color(30, 30, 30, 220)) end
        local list = vgui.Create("DListView", frame)
        list:Dock(FILL)
        list:AddColumn("Item"); list:AddColumn("Count"); list:AddColumn("Value")
        lines = {}
        for i = 1, 60 do lines[i] = list:AddLine("item_" .. i, i, i * 10) end
        local grid = vgui.Create("DPanel")
        grid:SetSize(420, 200); grid:SetPos(ScrW() - 460, 620)
        grid.Paint = function(pnl, w, h) draw.RoundedBox(6, 0, 0, w, h, Color(20, 20, 40, 200)) end
        labels = {}
        for i = 1, 40 do
            local l = vgui.Create("DLabel", grid)
            l:SetPos(((i - 1) % 5) * 84 + 4, math.floor((i - 1) / 5) * 24 + 4); l:SetSize(80, 20)
            labels[i] = l
        end
        panels = { frame, grid }
    end
    BuildDerma()
    local rebuild = Work("derma rebuilt (panels were closed)", BuildDerma)
    hook.Add("Think", "gt64s_w_derma", Work("derma", function()
        if not IsValid(frame) or not IsValid(lines[1]) or not IsValid(labels[1]) then rebuild() end
        local t = math.floor(CurTime() * 10)
        for k = 1, 10 do
            local i = (t + k * 6) % 60 + 1
            lines[i]:SetColumnText(2, t % (i + 3))
            lines[i]:SetColumnText(3, string.format("$%d", t * i % 99999))
        end
        for i, l in ipairs(labels) do l:SetText(string.format("%s %d", i % 2 == 0 and "HP" or "AR", (t + i) % 100)) end
    end))

    -- 3D2D panels over NPCs and vehicles
    hook.Add("PostDrawTranslucentRenderables", "gt64s_w_3d2d", Work("3D2D panels", function(depth, sky)
        if sky then return end
        local eye = EyePos()
        local n = 0
        for _, e in ipairs(ents.GetAll()) do
            if n >= 40 then break end
            if IsValid(e) and (e:IsNPC() or e:IsVehicle()) and e:GetPos():DistToSqr(eye) < 9000000 then
                n = n + 1
                local ang = (eye - e:GetPos()):Angle()
                cam.Start3D2D(e:GetPos() + Vector(0, 0, 90), Angle(0, ang.y - 90, 90), 0.25)
                    draw.RoundedBox(6, -120, -8, 240, 64, Color(0, 0, 0, 150))
                    draw.SimpleText(e:GetClass() .. " #" .. e:EntIndex(), "DermaLarge", 0, 0, color_white, TEXT_ALIGN_CENTER)
                    draw.SimpleText(string.format("%d hp", e:Health()), "DermaDefault", 0, 34, Color(120, 255, 120), TEXT_ALIGN_CENTER)
                cam.End3D2D()
            end
        end
    end))

    -- hook fan-out, client timers, sql, entity scans with NW reads, JSON and strings
    for k = 1, 60 do hook.Add("GT64SEvent", "gt64s_ev" .. k, function(a, b) if a == -1 then return b end end) end
    hook.Add("Think", "gt64s_w_hookrun", Work("hook.Run fan-out", function()
        for i = 1, 2 do hook.Run("GT64SEvent", i, LocalPlayer(), "x") end
    end))
    local tdata = {}
    for t = 1, 50 do
        tdata[t] = Vector(t, 0, 0)
        timer.Create("gt64s_cl_t" .. t, 0.05, 0, Work("timers", function()
            local v = tdata[t]
            v:Rotate(Angle(0, 3, 0))
            tdata[t] = v * 1.0001
        end))
    end
    sql.Query("CREATE TABLE IF NOT EXISTS gt64s_bench (k TEXT PRIMARY KEY, v INTEGER)")
    timer.Create("gt64s_cl_sql", 0.25, 0, Work("sql", function()
        local k = "k" .. math.floor(CurTime() * 4) % 200
        sql.Query("INSERT OR REPLACE INTO gt64s_bench (k, v) VALUES (" .. sql.SQLStr(k) .. ", " .. math.floor(CurTime()) .. ")")
        sql.Query("SELECT * FROM gt64s_bench WHERE v > 0 ORDER BY v DESC LIMIT 20")
    end))
    hook.Add("Think", "gt64s_w_scan", Work("entity scan", function()
        local eye = EyePos()
        local list = {}
        for _, e in ipairs(ents.GetAll()) do
            if IsValid(e) then
                local p = e:GetPos()
                local d = p:DistToSqr(eye)
                if d < 9000000 then list[#list + 1] = { e = e, d = d, c = e:GetClass() } end
                if e:GetClass() == "gt64s_item" then e:GetNWInt("gt64s_v", 0); e:GetNWVector("gt64s_p") end
            end
        end
        table.sort(list, function(x, y) return x.d < y.d end)
    end))
    hook.Add("Think", "gt64s_w_json", Work("json and strings", function()
        local t = {}
        for i = 1, 30 do t[i] = { id = i, name = "ent" .. i, pos = { i, i * 2, i * 3 } } end
        local js = util.TableToJSON(t)
        local back = util.JSONToTable(js)
        local parts = string.Explode(",", js)
        local u = string.format("%d parts, %d bytes", #parts, #js):upper():gsub("PARTS", "p")
    end))
end

local function StopClientLua()
    -- hooks and timers first, so nothing touches the models and panels removed below
    for event, list in pairs(hook.GetTable()) do
        for name in pairs(list) do
            if isstring(name) and (name:sub(1, 8) == "gt64s_w_" or name:sub(1, 8) == "gt64s_ev") then hook.Remove(event, name) end
        end
    end
    for t = 1, 50 do timer.Remove("gt64s_cl_t" .. t) end
    timer.Remove("gt64s_cl_sql")
    for _, p in ipairs(panels) do if IsValid(p) then p:Remove() end end
    for _, m in ipairs(models) do if IsValid(m) then m:Remove() end end
    sql.Query("DROP TABLE IF EXISTS gt64s_bench")
end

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
        print("gt64s: scene " .. i)          -- the runner marks scene times for the profiler
        if p.name == "lua" then StartClientLua() end
    end
    lastFrame = now
    luaClock = 0
    if not i and t > TOTAL then
        done = true
        print("gt64s: scene end")
        local phases = {}
        for k, ph in ipairs(PHASES) do phases[k] = { name = ph.name, label = ph.label, start = ph.start, len = ph.len } end
        StopClientLua()
        local result = {
            workloads = Workloads(),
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
