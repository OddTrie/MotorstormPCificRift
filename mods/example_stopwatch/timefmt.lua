-- Helper module, loaded from main.lua with require("timefmt").
local M = {}

-- 83.456 -> "1:23.456"
function M.clock(s)
    local m = math.floor(s / 60)
    return string.format("%d:%06.3f", m, s - m * 60)
end

return M
