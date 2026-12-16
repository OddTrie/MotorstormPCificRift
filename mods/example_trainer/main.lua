-- Example: a trainer. Cheats are switches in patches.txt (so F10 and the launcher
-- can flip them); this script does the writing, with a sanity check first.
--   F6  infinite boost on / off
--   F5  super boost on / off
--   F4  speedometer on / off (a dial on screen; the speed also goes to the log once a second)
--
-- Finding the player: the ELF global at 0x012C4884 holds a pointer to the
-- player's vehicle object (0 in menus). Its body record sits 0xDF0 into it:
-- position (3 floats), 1.0, then velocity (3 floats, m/s). During a race the
-- global sometimes points at other objects for a moment, so the record is only
-- used when the 1.0 is there, and the last good address is kept in between.
-- If nothing valid has been seen, the cheats skip the write and log once.
--
-- Boost: the player's Competitor holds at +0x191C a pointer to its vehicle's
-- boost state, filled from data/databases/boost.xml when the race starts:
--   +0x00 AccelBoost (push while boosting)   +0x30 heat (0 cold .. 1 explodes)
-- Only the player's own object is touched, so the AI boosts as normal.

local PLAYER_PTR = 0x012C4884
local PLAYER_OFF = 0x0DF0
local COMP_OFF = 0x3D0
local BOOST_PTR = 0x191C
local B_ACCEL, B_HEAT = 0x00, 0x30

local BOOST = "Infinite boost"
local SPEED = "Super boost"
local METER = "Speedometer"

local SUPER = 3.0   -- AccelBoost multiplier while Super boost is on

local was_down = {}
local function pressed(k)
    local down = ms.key(k)
    local hit = down and not was_down[k]
    was_down[k] = down
    return hit
end

local function toggle(name, key)
    if pressed(key) then
        local on = not ms.cheat(name)
        ms.set_cheat(name, on)
        ms.log(name, on and "on" or "off")
    end
end

local warned = {}
local function warn_once(id, msg)
    if not warned[id] then ms.log(msg); warned[id] = true end
end

local function finite(v, lim) return v ~= nil and v == v and v > -lim and v < lim end

-- Address of the player's position, or nil when the pointer does not lead to
-- something shaped like one (menus, loading, another layout).
local function shaped(p)
    if not ms.valid(p, 0x1C) then return false end
    local w = ms.readf(p + 0xC)
    if w < 0.999 or w > 1.001 then return false end
    for i = 0, 2 do
        if not finite(ms.readf(p + 4 * i), 1e5) then return false end
        if not finite(ms.readf(p + 0x10 + 4 * i), 500) then return false end
    end
    return true
end

local last_p
local function player()
    -- The player's Competitor object (found by the game's own pad reads) has
    -- the same record at +0x3D0. It stays put, also under the autopilot, where
    -- the global pointer below jumps between vehicles.
    local c = ms.player_competitor and ms.player_competitor()
    if c and shaped(c + COMP_OFF) then last_p = c + COMP_OFF; return last_p end
    if ms.valid(PLAYER_PTR, 4) then
        local base = ms.read32(PLAYER_PTR)
        if base == 0 then last_p = nil; return nil end   -- menus / loading
        if base >= 0x10000000 and base < 0x40000000 and shaped(base + PLAYER_OFF) then
            last_p = base + PLAYER_OFF
            return last_p
        end
    end
    if last_p and shaped(last_p) then return last_p end
    return nil
end

-- The player's boost state object, or nil (menus, loading, spectating).
local function boost_obj()
    local c = ms.player_competitor and ms.player_competitor()
    if not c or not ms.valid(c + BOOST_PTR, 4) then return nil end
    local b = ms.read32(c + BOOST_PTR)
    if b < 0x10000000 or b >= 0x40000000 or b % 4 ~= 0 or not ms.valid(b, 0x40) then return nil end
    local accel, heat = ms.readf(b + B_ACCEL), ms.readf(b + B_HEAT)
    if not finite(accel, 1000) or accel < 0 or not finite(heat, 2) or heat < -0.01 or heat > 1.1 then return nil end
    return b
end

local function infinite_boost()
    local b = boost_obj()
    if not b then warn_once("heat", "player boost state not found (menu or loading?): not writing"); return end
    warned.heat = false
    if ms.readf(b + B_HEAT) ~= 0 then ms.writef(b + B_HEAT, 0.0) end
end

-- Super boost. While boosting, the game sets AccelBoost (+0x00) every frame
-- from the vehicle type's boost.xml record, which the boost state points to at
-- +0x20 and +0x24 and which every vehicle of that type shares. So the player's
-- state is pointed at a private copy of the record with AccelBoost x SUPER,
-- and back at the shared one when the cheat goes off.
local R_ACCEL, R_SIZE = 0x30, 0xA0
local priv = nil                      -- private record (guest memory, ms.alloc)
local sb_obj, sb_rec                  -- boost state we repointed, its shared record
local function rec_ok(r)
    if r < 0x10000000 or r >= 0x40000000 or r % 4 ~= 0 or not ms.valid(r, R_SIZE) then return false end
    local heat_up, accel = ms.readf(r), ms.readf(r + R_ACCEL)
    return finite(heat_up, 1000) and heat_up > 0 and finite(accel, 1000) and accel >= 0
end
local function point(b, r) ms.write32(b + 0x20, r); ms.write32(b + 0x24, r) end
local function super_boost(on)
    local b = boost_obj()
    if sb_obj and sb_obj ~= b then sb_obj, sb_rec = nil, nil end   -- race over: that state is gone
    if not b then return end
    if not on then
        if sb_obj and ms.read32(b + 0x20) == priv then point(b, sb_rec) end
        sb_obj, sb_rec = nil, nil
        return
    end
    if sb_obj then return end
    local r = ms.read32(b + 0x20)
    if r ~= ms.read32(b + 0x24) or not rec_ok(r) then warn_once("rec", "boost record not recognised: super boost not applied"); return end
    priv = priv or ms.alloc(R_SIZE)
    if not priv then warn_once("alloc", "no guest memory for super boost"); return end
    ms.write_bytes(priv, ms.read_bytes(r, R_SIZE))
    ms.writef(priv + R_ACCEL, ms.readf(r + R_ACCEL) * SUPER)
    point(b, priv)
    sb_obj, sb_rec = b, r
end

-- A dial in the top-left corner every frame (ms.gauge), and the speed in the
-- log once a second when it changed. The speed is how far the position moved
-- over the last ~0.25 s: the velocity floats next to it are not filled in the
-- Competitor's copy, and the position is the same in every copy.
local last_kmh
local trail = {}             -- { t, x, y, z }, oldest first
local kmh_shown = 0
local function speedometer(frame)
    local p = player(); if not p then trail = {}; return end
    local t = ms.time()
    local x, y, z = ms.readf(p), ms.readf(p + 4), ms.readf(p + 8)
    local n = #trail
    if n == 0 or x ~= trail[n][2] or y ~= trail[n][3] or z ~= trail[n][4] or t - trail[n][1] > 0.2 then
        trail[n + 1] = { t, x, y, z }
    end
    while #trail > 2 and t - trail[2][1] >= 0.25 do table.remove(trail, 1) end
    local o = trail[1]
    local dt = t - o[1]
    if dt > 0.05 then
        local d = math.sqrt((x - o[2]) ^ 2 + (y - o[3]) ^ 2 + (z - o[4]) ^ 2)
        local mps = d / dt
        if mps < 150 then kmh_shown = mps * 3.6 end   -- more is a respawn jump, not speed
    end
    local kmh = math.floor(kmh_shown + 0.5)
    ms.gauge(kmh, 240, "km/h")
    if frame % 60 ~= 0 then return end
    if kmh ~= last_kmh then
        ms.log(string.format("speed %d km/h  pos %.0f %.0f %.0f", kmh, x, y, z))
        last_kmh = kmh
    end
end

function on_frame(frame)
    toggle(BOOST, "F6")
    toggle(SPEED, "F5")
    toggle(METER, "F4")

    if ms.cheat(BOOST) then infinite_boost() end
    super_boost(ms.cheat(SPEED))
    if ms.cheat(METER) then speedometer(frame) end
end

local function st(n) return ms.cheat(n) and "on" or "off" end
ms.log("loaded: F6 infinite boost (" .. st(BOOST) .. "), F5 super boost (" .. st(SPEED) ..
       "), F4 speedometer (" .. st(METER) .. ")")
