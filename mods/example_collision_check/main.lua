-- Searches guest memory for the track's Havok collision once it is loaded, and checks that the
-- rigid bodies listed in expect.lua point at the modded shapes and that those hold the modded floats.
-- Results go to the game log, prefixed [mod:example_collision_check].
local ok, E = pcall(require, "expect")
if not ok then
    ms.log("no expect.lua: run python mods/example_collision_check/build.py first")
    return
end

local MB = 0x100000
local OVER = #E.sig_mod - 1       -- re-read this much of the previous block so no match is split
local BLOCKS_PER_FRAME = 6        -- 1 MB reads per frame; a full sweep takes about 3 s
local blk, sweeps, seen = 0, 0, {}

local function near(a, b) return math.abs(a - b) <= 1e-4 * math.max(1, math.abs(b)) end

-- base: guest address of the Havok data section. Its pointers are absolute after loading.
local function verify(base, kind)
    local new, old, other = 0, 0, 0
    for _, b in ipairs(E.bodies) do
        local p = ms.read32(base + b.off + 16)          -- hkpRigidBody -> collidable shape
        if p == base + b.shape_mod then new = new + 1
        elseif p == base + b.shape_orig then old = old + 1
        else other = other + 1 end
    end
    local wm, wo, wx = 0, 0, 0
    for _, w in ipairs(E.words) do
        local v = ms.readf(base + w[1])
        if near(v, w[3]) then wm = wm + 1 elseif near(v, w[2]) then wo = wo + 1 else wx = wx + 1 end
    end
    ms.log(string.format("%s collision at 0x%08X: bodies on modded shape %d, on original %d, other %d | "
        .. "floats modded %d, original %d, neither %d", kind, base, new, old, other, wm, wo, wx))
    if kind == "modded" then
        local pass = new == #E.bodies and wm == #E.words
        ms.log(pass and string.format("PASS: all %d bodies use the modded collision (%d floats match)", #E.bodies, #E.words)
                     or "FAIL: the loaded collision does not match the modded pack")
    else
        ms.log("FAIL: an unmodded copy of the collision is in memory")
    end
end

local function scan(addr, s, sig, kind)
    local i = 1
    while true do
        local j = s:find(sig, i, true)
        if not j then return end
        local hit = addr + j - 1
        if not seen[hit] then                            -- each copy once; a reload shows up as a new address
            seen[hit] = true
            verify(hit - E.sig_off, kind)
        end
        i = j + 1
    end
end

function on_frame(frame)
    local done, probes = 0, 0
    while done < BLOCKS_PER_FRAME and probes < 256 do    -- most of the 4 GB space is unmapped: skip it fast
        local a = blk * MB
        probes = probes + 1
        if ms.valid(a, MB) then                          -- memory is mapped as the game allocates, so re-probe
            local st = (blk > 0 and ms.valid(a - OVER, OVER)) and a - OVER or a
            local s = ms.read_bytes(st, MB)              -- read_bytes takes at most 1 MB
            if s then
                scan(st, s, E.sig_mod, "modded")
                scan(st, s, E.sig_orig, "original")
            end
            done = done + 1
        end
        blk = blk + 1
        if blk > 0xFFF then
            blk, sweeps = 0, sweeps + 1
            if sweeps == 1 then ms.log("first sweep of guest memory done at frame", frame) end
        end
    end
end
