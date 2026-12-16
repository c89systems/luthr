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

-- The sender keeps executing Lua after a match. Its receiver must still
-- get the sole slot at a poll, before the sender parks or returns.
for capacity = 0, 1 do
    spawn(function()
        local inbox, done = channel(capacity), channel()
        local received = false
        spawn(function()
            inbox:send(nil)
            while not received do end
            done:send(true)
        end)
        local value, ok, extra = inbox:recv()
        assert(value == nil and ok and extra == nil)
        received = true
        assert(done:recv())
        result:send(true)
    end)
    assert(result:recv())
end

-- A long chain of matches must share the slot with older work. Check
-- ordering, buffered delivery and result adjustment across a collection.
spawn(function()
    local left, right, finished = channel(), channel(2), channel()
    local other = false
    spawn(function() other = true end)
    spawn(function()
        for i = 1, 2000 do
            local value, ok = left:recv()
            assert(ok and value == i)
            if i == 500 then collectgarbage("collect") end
            right:send(i)
            right:send(false)
        end
        finished:send(true)
    end)
    for i = 1, 2000 do
        left:send(i)
        local value, ok = right:recv()
        assert(ok and value == i)
        assert(right:recv() == false)
    end
    assert(other and finished:recv())
    result:send(true)
end)
assert(result:recv())

-- The receive frame can be inspected and hooked even when the channel
-- method was saved before it blocked.
spawn(function()
    local inbox = channel(1)
    local recv, calls, returns = inbox.recv, 0, 0
    spawn(function()
        inbox:send(17)
        inbox:close()
    end)
    debug.sethook(function(event)
        if debug.getinfo(2, "f").func == recv then
            if event == "call" then calls = calls + 1 end
            if event == "return" then returns = returns + 1 end
        end
    end, "cr")
    local value, ok = recv(inbox)
    debug.sethook()
    assert(ok and value == 17 and calls == 1 and returns == 1)
    value, ok = recv(inbox)
    assert(value == nil and not ok)
    result:send(true)
end)
assert(result:recv())
