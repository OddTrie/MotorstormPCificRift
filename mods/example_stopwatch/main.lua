-- Example: a stopwatch on hotkeys. Shows key handling, per-frame state and logging.
--   F7  start / stop
--   F8  split (logs the time since the last split)
-- Times are counted in presented frames, so they assume a steady frame rate.
-- Output goes to the game's log (stderr), prefixed with the mod name.

local fmt = require("timefmt")

local FPS = 60            -- change to match your frame cap

local running = false
local start_frame, split_frame = 0, 0
local was_down = {}       -- key -> held last frame, so one press = one action

-- true only on the frame the key goes down
local function pressed(k)
    local down = ms.key(k)
    local hit = down and not was_down[k]
    was_down[k] = down
    return hit
end

local function secs(frames) return frames / FPS end

function on_frame(frame)
    if pressed("F7") then
        if running then
            ms.log("stopped at", fmt.clock(secs(frame - start_frame)))
        else
            start_frame, split_frame = frame, frame
            ms.log("started")
        end
        running = not running
    end

    if running and pressed("F8") then
        ms.log("split", fmt.clock(secs(frame - split_frame)),
               "total", fmt.clock(secs(frame - start_frame)))
        split_frame = frame
    end
end

function on_shutdown()
    if running then ms.log("still running at exit:", fmt.clock(secs(ms.frame() - start_frame))) end
end

ms.log("loaded: F7 start/stop, F8 split")
