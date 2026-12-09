-- perpscope-tweaks.lua: runs in the client Lua state on join, and again whenever saved.
-- The client state exists before GMod has loaded its own libraries (hook, timer,
-- lua/includes/extensions). Returning "retry" makes the module run this again a second
-- later; everything below runs once GMod is loaded (so entity.lua can't overwrite it).
local plyMeta = FindMetaTable("Player")
if not (hook and timer and sql and OnModelLoaded and plyMeta and rawget(plyMeta, "__index")) then
  return "retry"
end

collectgarbage("setpause", 200)

-- LuaJIT limits (gThruster64). The defaults (1000 traces, 512 KB machine code) are
-- small for a big gamemode: once full, LuaJIT throws away ALL compiled code and starts
-- over. 3000 hot functions outside the game: 792 ms at defaults, 227 ms with these
-- limits, identical results. (Not yet measured in-game.)
jit.opt.start("maxtrace=20000", "maxrecord=20000", "maxmcode=65536")
perpscope_log("jit limits raised")

-- Bone setup on worker threads (part of GMod's own multicore set; off by default).
if GetConVar("cl_threaded_bone_setup") and not GetConVar("cl_threaded_bone_setup"):GetBool() then
  RunConsoleCommand("cl_threaded_bone_setup", "1")
  perpscope_log("cl_threaded_bone_setup 1")
end

-- Report the particle threading settings (read only).
for _, n in ipairs({ "r_threaded_particles", "r_queued_ropes", "cl_threaded_client_leaf_system", "mat_queue_mode",
  "r_threaded_renderables", "r_threaded_client_shadow_manager", "fps_max" }) do
  local cv = GetConVar(n)
  perpscope_log(n .. " = " .. (cv and cv:GetString() or "(none)"))
end

-- Userdata relink (gThruster64): userdata of types without a __gc metamethod are moved
-- off the list LuaJIT's atomic GC phase walks. Only Vector/Angle/VMatrix are relinked;
-- the other names only label the userdata histogram in perpscope-dll.log.
local relink = { Vector = true, Angle = true, VMatrix = true }
local label = { "Entity", "Player", "Weapon", "Vehicle", "NPC", "NextBot", "CSEnt", "PhysObj",
  "IMaterial", "ITexture", "IMesh", "CEffectData", "CTakeDamageInfo", "CLuaEmitter", "CLuaParticle",
  "CNewParticleEffect", "CSoundPatch", "ConVar", "CUserCmd", "CMoveData", "Panel", "ProjectedTexture",
  "pixelvis_handle_t", "bf_read", "IGModAudioChannel", "File", "SurfaceInfo", "CLuaLocomotion" }
for name in pairs(relink) do label[#label + 1] = name end
for _, name in ipairs(label) do
  local mt = FindMetaTable(name)
  if type(mt) == "table" then
    local gc = rawget(mt, "__gc") ~= nil
    perpscope_gc_type(name, mt, relink[name] and not gc or false)
    if relink[name] and gc then perpscope_log(name .. " has __gc: not relinked") end
  end
end
perpscope_gc_relink(true)
perpscope_log("relink on, setpause 200")

-- BEGIN entindex
-- Faster Entity/Player field lookups (gThruster64). GMod's __index (lua/includes/
-- extensions/entity.lua, player.lua) calls the C function GetTable on every field that
-- is not a method: a C call each time, which also breaks LuaJIT's compiled code. Same
-- lookup order and results, with each entity's table remembered. The memory is dropped
-- when SetTable replaces the table, when the entity is removed, and by a sweep every
-- 10 s for anything no longer valid. If anything replaces Entity.GetTable, no caching.
local function gThrusterEntIndex(ent, ply, hookAdd, timerCreate, isValid)
  local GetTable = ent.GetTable
  if type(GetTable) ~= "function" then return false end
  local tabs = setmetatable({}, { __mode = "k" })
  local function tableOf(self)
    local gt = ent.GetTable
    if gt ~= GetTable then return gt(self) end
    local t = tabs[self]
    if t == nil then
      t = GetTable(self)
      if t then tabs[self] = t end
    end
    return t
  end
  ent.__index = function(self, key)
    local val = ent[key]
    if val ~= nil then return val end
    local tab = tableOf(self)
    if tab then
      local tabval = tab[key]
      if tabval ~= nil then return tabval end
    end
    if key == "Owner" then return ent.GetOwner(self) end
    return nil
  end
  if ply then
    ply.__index = function(self, key)
      local val = ply[key]
      if val ~= nil then return val end
      local entval = ent[key]
      if entval ~= nil then return entval end
      local tab = tableOf(self)
      if tab then return tab[key] end
      return nil
    end
  end
  local SetTable = ent.SetTable
  if type(SetTable) == "function" then
    ent.SetTable = function(self, t) tabs[self] = nil return SetTable(self, t) end
  end
  hookAdd("EntityRemoved", "gThruster64.EntTables", function(e) tabs[e] = nil end)
  timerCreate("gThruster64.EntTables", 10, 0, function()
    for e in pairs(tabs) do if not isValid(e) then tabs[e] = nil end end
  end)
  return true, tabs
end
-- END entindex
-- DISABLED: in PERPHeads this broke IsValid ("attempt to call local 'isvalid' (a number
-- value)" from bonemerging). GMod evidently reuses an entity's Lua object for a new
-- entity, so a table remembered per object can belong to an entity that no longer
-- exists. Below: put GMod's own lookups back (copied from lua/includes/extensions/
-- entity.lua and player.lua) in a session where the cache was installed.
if gThruster64_entindex then
  local ent, ply = FindMetaTable("Entity"), FindMetaTable("Player")
  function ent:__index( key )
    local val = ent[ key ]
    if ( val != nil ) then return val end
    local tab = ent.GetTable( self )
    if ( tab ) then
      local tabval = tab[ key ]
      if ( tabval != nil ) then return tabval end
    end
    if ( key == "Owner" ) then return ent.GetOwner( self ) end
    return nil
  end
  function ply:__index( key )
    local val = ply[key]
    if ( val ~= nil ) then return val end
    local entval = ent[key]
    if ( entval ~= nil ) then return entval end
    local tab = ent.GetTable( self )
    if ( tab ) then
      return tab[ key ]
    end
    return nil
  end
  hook.Remove("EntityRemoved", "gThruster64.EntTables")
  timer.Remove("gThruster64.EntTables")
  gThruster64_entindex = false
  perpscope_log("entity lookups: GMod originals restored")
end

-- BEGIN hooktime
-- Lua timing (diagnostic, gThruster64): how long every hook event, every hook listener
-- and every scripted entity / weapon draw and think takes, logged every 30 s as the top
-- entries in ms per frame. Listeners are wrapped where they are stored (re-checked every
-- 5 s for new ones); arguments and return values pass through unchanged. Set
-- HOOK_TIMING to false and save: the originals are put back.
-- OFF: replacing hook.Call / hook listeners triggered the PERPHeads anticheat (2026-12-09).
local HOOK_TIMING = false
local function gThrusterHookTime(on, env)
  local hook, timer, SysTime, FrameNumber, log = env.hook, env.timer, env.SysTime, env.FrameNumber, env.log
  local st = gThruster64_hooktime
  if not on then
    if not st then return end
    for _, w in ipairs(st.undo) do if w.tab[w.key] == w.wrapper then w.tab[w.key] = w.orig end end
    if hook.Call == st.call then hook.Call = st.origCall end
    timer.Remove("gThruster64.HookTime")
    gThruster64_hooktime = nil
    log("lua timing off, originals restored")
    return
  end
  if st then return end
  st = { undo = {}, wrappers = setmetatable({}, { __mode = "k" }), ms = {}, calls = {}, frame = FrameNumber() }
  gThruster64_hooktime = st
  local ms, calls = st.ms, st.calls

  local function finish(key, t0, ...)
    ms[key] = (ms[key] or 0) + (SysTime() - t0)
    calls[key] = (calls[key] or 0) + 1
    return ...
  end
  local function wrap(tab, key, label)
    local orig = tab[key]
    if type(orig) ~= "function" or st.wrappers[orig] then return end
    local wrapper = function(...) return finish(label, SysTime(), orig(...)) end
    st.wrappers[wrapper] = true
    tab[key] = wrapper
    st.undo[#st.undo + 1] = { tab = tab, key = key, orig = orig, wrapper = wrapper }
  end

  -- every event, as a whole
  st.origCall = hook.Call
  local origCall = st.origCall
  st.call = function(name, ...) return finish("event " .. tostring(name), SysTime(), origCall(name, ...)) end
  hook.Call = st.call

  local function scan()
    local hooks = hook.GetTable and hook.GetTable()
    if type(hooks) == "table" then
      for event, list in pairs(hooks) do
        if type(list) == "table" then
          for id, fn in pairs(list) do
            if type(fn) == "function" then
              wrap(list, id, "  " .. tostring(event) .. " / " .. (type(id) == "string" and id or type(id)))
            end
          end
        end
      end
    end
    for _, lib in ipairs({ { env.scripted_ents, "ent " }, { env.weapons, "swep " } }) do
      local get = lib[1] and lib[1].GetList
      local list = get and get()
      if type(list) == "table" then
        for class in pairs(list) do
          local stored = lib[1].GetStored and lib[1].GetStored(class)
          local t = type(stored) == "table" and (stored.t or stored) or nil
          if type(t) == "table" then
            for _, f in ipairs({ "Draw", "DrawTranslucent", "Think", "DrawWorldModel", "DrawWorldModelTranslucent",
              "ViewModelDrawn", "DrawHUD", "CalcView", "GetViewModelPosition" }) do
              if rawget(t, f) then wrap(t, f, lib[2] .. tostring(class) .. ":" .. f) end
            end
          end
        end
      end
    end
  end
  scan()

  local since = 0
  timer.Create("gThruster64.HookTime", 5, 0, function()
    scan()
    since = since + 5
    if since < 30 then return end
    since = 0
    local frames = math.max(1, FrameNumber() - st.frame)
    st.frame = FrameNumber()
    local rows = {}
    for k, v in pairs(ms) do rows[#rows + 1] = { k, v } end
    table.sort(rows, function(a, b) return a[2] > b[2] end)
    log(string.format("lua timing: %d frames, %d wrapped; top by ms/frame:", frames, #st.undo))
    for i = 1, math.min(40, #rows) do
      local k, v = rows[i][1], rows[i][2]
      log(string.format("  %7.3f ms/frame %8.1f calls/frame  %s", v * 1000 / frames, calls[k] / frames, k))
    end
    for k in pairs(ms) do ms[k] = nil end
    for k in pairs(calls) do calls[k] = nil end
  end)
  log("lua timing on")
end
-- END hooktime
gThrusterHookTime(HOOK_TIMING, { hook = hook, timer = timer, SysTime = SysTime, FrameNumber = FrameNumber,
  log = perpscope_log, scripted_ents = scripted_ents, weapons = weapons })

-- Model info cache writes (gThruster64). GMod's OnModelLoaded (lua/includes/util/
-- model_database.lua) does 2-3 separate SQLite writes on the game thread for every model
-- that loads, each creating and deleting a journal file. Same writes, batched into one
-- transaction every 2 s.
if OnModelLoaded and not gThruster64_modeldb then
  local orig = OnModelLoaded
  local queue = {}
  OnModelLoaded = function(...) queue[#queue + 1] = { n = select("#", ...), ... } end
  timer.Create("gThruster64.ModelDB", 2, 0, function()
    if #queue == 0 then return end
    local q = queue
    queue = {}
    sql.Begin()
    for i = 1, #q do orig(unpack(q[i], 1, q[i].n)) end
    sql.Commit()
  end)
  gThruster64_modeldb = true
  perpscope_log("model info writes batched")
end
