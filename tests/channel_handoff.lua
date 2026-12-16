local spawn, channel = coroutine.spawn, coroutine.channel
local workers, rounds = 12, 96
local done = channel()

-- Each receiver can race publication of its saved context. Alternate
-- direct receipts with rooted objects, and keep both directions live.
for worker = 1, workers do
    local request, reply = channel(worker % 3), channel()
    spawn(function(id)
        for i = 1, rounds do
            local ticket = id * rounds + i
            request:send(ticket)
            if i == 16 then os.sleep(1) end
            local value, ok = reply:recv()
            assert(ok and value == -ticket)
            request:send({ticket})
            local extra
            value, ok, extra = reply:recv()
            assert(ok and value == nil and extra == nil)
        end
        request:close()
        local value, ok = reply:recv()
        assert(value == nil and not ok)
        done:send(id)
    end, worker)
    spawn(function(id)
        for i = 1, rounds do
            local value, ok = request:recv()
            assert(ok and value == id * rounds + i)
            reply:send(-value)
            local record, delivered = request:recv()
            assert(delivered and record[1] == value)
            if i == 32 and id == 1 then collectgarbage("collect") end
            reply:send(nil)
        end
        local value, ok = request:recv()
        assert(value == nil and not ok)
        debug.getmetatable(reply).__gc(reply)
        done:send(-id)
    end, worker)
end
local seen = {}
for _ = 1, 2 * workers do
    local id = done:recv()
    assert(id ~= 0 and math.abs(id) <= workers and not seen[id])
    seen[id] = true
end

-- Multiple waiters share one predicate. Each accepted ticket must
-- survive exactly once, including the last buffered value at close.
for capacity = 0, 1 do
    local mailbox = channel(capacity)
    for i = 1, workers do
        spawn(function()
            while true do
                local ticket, ok = mailbox:recv()
                if not ok then break end
                done:send(ticket)
            end
            done:send(0)
        end)
    end
    spawn(function()
        for ticket = 1, rounds do mailbox:send(ticket) end
        mailbox:close()
    end)
    local tickets, count, closed = {}, 0, 0
    while closed < workers do
        local ticket = done:recv()
        if ticket == 0 then closed = closed + 1
        else
            assert(ticket >= 1 and ticket <= rounds and not tickets[ticket])
            tickets[ticket], count = true, count + 1
        end
    end
    assert(count == rounds)
end

-- Wait until every sender is parked. A receive releases one position,
-- while close and explicit finalization must release all remaining calls.
local tasks = require("luthr.tasks")
for capacity = 0, 1 do
    for mode = 1, 3 do
        local inbox, started, outcomes = channel(capacity), channel(workers), channel(workers)
        if capacity == 1 then inbox:send(0) end
        for i = 1, workers do
            spawn(function(ticket)
                started:send(true)
                local ok, err = pcall(inbox.send, inbox, ticket)
                assert(ok or err:find("send on closed channel", 1, true))
                outcomes:send(ok and ticket or -ticket)
            end, i)
        end
        for i = 1, workers do assert(started:recv()) end
        while true do
            local stats = tasks.snapshot()
            if stats.running == 0 and stats.runnable == 0 then break end
            os.sleep(1)
        end
        local accepted = {}
        if mode == 1 then
            if capacity == 1 then assert(inbox:recv() == 0) end
            for i = 1, workers do
                local ticket, ok = inbox:recv()
                assert(ok and not accepted[ticket])
                accepted[ticket] = true
            end
        end
        if mode == 3 then debug.getmetatable(inbox).__gc(inbox)
        else inbox:close() end
        if mode == 2 and capacity == 1 then assert(inbox:recv() == 0) end
        local value, more = inbox:recv()
        assert(value == nil and not more)
        local finished = {}
        for i = 1, workers do
            local ticket = outcomes:recv()
            assert((mode == 1 and accepted[ticket]) or (mode ~= 1 and ticket < 0))
            assert(not finished[ticket])
            finished[ticket] = true
        end
    end
end
