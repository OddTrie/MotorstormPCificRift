-- example_main.lua -- copy to mods/<name>/main.lua. See mods/README.md.
-- Toggles the mod's "Infinite boost" cheat (from its patches.txt) with F9,
-- and logs the frame count every 10 seconds.

ms.log("hello from", ms.mod_name)

local f9_was_down = false

function on_frame(frame)
    if frame % 600 == 0 then ms.log("frame", frame) end

    local down = ms.key("F9")
    if down and not f9_was_down then
        local on = ms.cheat("Infinite boost")
        if on ~= nil then
            ms.set_cheat("Infinite boost", not on)
            ms.log("Infinite boost", on and "off" or "on")
        end
    end
    f9_was_down = down

    -- Reading and writing guest memory (placeholder address):
    -- local v = ms.readf(0x00C0FFEE)
    -- ms.writef(0x00C0FFEE, v + 1)
end

function on_shutdown()
    ms.log("bye")
end
