local luthr = require("luthr")
local tasks = require("luthr.tasks")
local case, path = ...
local n = 16384
local list = {}
for i = 1, n do list[i] = i end
local reason = {}

if case == "shell" or case == "spawn" or case == "linger" then
    -- Wait for the shell itself to signal readiness. An uncancelled shell
    -- overwrites the marker before os.execute returns and the group joins.
    os.remove(path)
    local file = "'" .. path:gsub("'", "'\\''") .. "'"
    local function marker()
        local f <close> = io.open(path)
        if f then return f:read("a") end
    end
    local function fail_after_launch()
        while true do
            local state = marker()
            if state == "ready" then error(reason, 0) end
            assert(state ~= "finished", "missed shell launch")
            os.sleep(1)
        end
    end
    local function sort()
        local parent = coroutine.running()
        luthr.sort_by(list, function(x)
            if x == 1 then
                assert(coroutine.running() ~= parent)
                os.execute("printf ready > " .. file .. "; sleep 2; printf finished > " .. file)
            elseif x == n and case ~= "shell" then
                fail_after_launch()
            end
            return x
        end)
    end
    local ok, err
    if case == "shell" then
        ok, err = pcall(tasks.run, {sort, fail_after_launch}, 2)
    else
        -- A spawned caller can overlap a CLI group without belonging to it.
        -- Its own shell policy must reach the workers, including libc linger.
        local done = coroutine.channel()
        tasks.run({function()
            coroutine.spawn({linger = case == "linger"}, function()
                local success, failure = pcall(sort)
                done:send({success, failure})
            end)
            local outcome = done:recv()
            ok, err = outcome[1], outcome[2]
        end}, 2)
    end
    local result = marker()
    os.remove(path)
    assert(not ok and err == reason)
    assert(result == (case == "linger" and "finished" or "ready"), tostring(result))
else
    tasks.run({function()
        local ready, block = coroutine.channel(), coroutine.channel()
        local closed = false
        local ok, err = pcall(luthr.sort_by, list, function(x)
            if x == 1 then
                local guard <close> = setmetatable({}, {__close = function()
                    os.sleep(60000)
                    closed = true
                    block:recv()
                end})
                if case == "failure" then error(reason, 0) end
                ready:send(true)
                block:recv()
            elseif x == n and case == "sibling" then
                ready:recv()
                error(reason, 0)
            end
            return -x
        end)
        assert(closed and not ok and err == reason)
        for i = 1, n do assert(list[i] == i) end
    end}, 2)
end
