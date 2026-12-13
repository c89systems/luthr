local luthr = require("luthr")
local tasks = require("luthr.tasks")

-- The sort's large userdata allocation triggers collection after it has
-- sized its runs. A nested group can take over and free the idle scheduler.
local n = 100000
local list = {}
collectgarbage("incremental")
local function check(sort, shrink)
    for i = 1, n do list[i] = n + 1 - i end
    collectgarbage()
    collectgarbage("stop")
    local running, finished, released
    do
        local garbage = setmetatable({}, {__gc = function()
            if not running or not tasks.snapshot() then return end
            tasks.run({function() end}, 2)
            if shrink then tasks.thread_limit(2) end
            released = tasks.snapshot() == nil
        end})
    end
    collectgarbage("restart")
    running = true
    local ok, err = pcall(sort, list)
    running = false
    assert(released, "finalizer did not release the sort scheduler")
    assert(ok, err)
    for i = 1, n do assert(list[i] == i) end
    tasks.run({function() finished = true end}, shrink and 1 or 2)
    assert(finished)
end
check(luthr.sort)
check(function(values) luthr.sort_by(values, function(x) return x end) end)

-- A replacement with only one Lua slot must finish every planned stripe
-- locally, including merges, without replaying key callbacks.
local caller, calls = coroutine.running(), 0
check(function(values)
    luthr.sort_by(values, function(x)
        assert(coroutine.running() == caller)
        calls = calls + 1
        return x
    end)
end, true)
assert(calls == n)
