local tasks = require("luthr.tasks")
local spawn, channel = coroutine.spawn, coroutine.channel
local result = channel(0)

-- A single slot should start retiring branches before it expands the whole
-- tree. Sample once, outside the measured workload in the demo.
local first
local function visit(out, size)
    if size == 1 then
        first = first or tasks.snapshot().tasks
        out:send(1)
        return
    end
    local children = channel(0)
    for i = 1, 8 do spawn(visit, children, size // 8) end
    local total = 0
    for i = 1, 8 do total = total + children:recv() end
    out:send(total)
end
spawn(visit, result, 4096)
assert(result:recv() == 4096)
assert(tasks.snapshot().slots == 1)
assert(first < 512, first)

-- An older peer must make progress even with a continuous supply of children.
local seen = false
local function chain(n)
    if seen or n == 1024 then
        result:send(n)
    else
        spawn(chain, n + 1)
    end
end
spawn(function()
    spawn(function() seen = true end)
    spawn(chain, 0)
end)
assert(result:recv() < 1024)

-- A receiver already waiting on the only slot allows an immediate handoff.
-- Calls must still adjust results, and hooks must see the real send frame.
spawn(function()
    local pair = channel()
    spawn(function(ch)
        local send = ch.send
        local a, b = send(ch, 11, "ignored")
        assert(a == nil and b == nil)
        assert(select("#", ch:send(false)) == 0)
        local calls, returns = 0, 0
        debug.sethook(function(event)
            if debug.getinfo(2, "f").func == send then
                if event == "call" then calls = calls + 1 end
                if event == "return" then returns = returns + 1 end
            end
        end, "cr")
        ch:send(nil)
        debug.sethook()
        assert(calls == 1 and returns == 1)
        ch:close()
    end, pair)
    assert(pair:recv() == 11)
    assert(pair:recv() == false)
    local value, ok = pair:recv()
    assert(value == nil and ok)
    value, ok = pair:recv()
    assert(value == nil and not ok)
    result:send(true)
end)
assert(result:recv())
