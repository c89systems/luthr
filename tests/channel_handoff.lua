local spawn, channel = coroutine.spawn, coroutine.channel
local workers, rounds = 12, 96
local done = channel()

-- A rendezvous holds its offer in one user value. Inspect it while the
-- sender is parked and make sure collection and wake preserve identity.
do
    local q, ack = channel(0), channel(0)
    spawn(function()
        local self = coroutine.running()
        for i = 1, rounds do
            q:send(i)
            assert(ack:recv() == i)
            assert(coroutine.running() == self)
        end
        q:close()
    end)
    for i = 1, rounds do
        while debug.getuservalue(q, 1) == nil do os.sleep(1) end
        assert(debug.getuservalue(q, 1) == i)
        local record = {ticket = i}
        assert(debug.setuservalue(q, record, 1) == q)
        if i % 16 == 0 then collectgarbage("collect") end
        local value, more = q:recv()
        assert(more and value == record and value.ticket == i)
        assert(debug.getuservalue(q, 1) == nil)
        ack:send(i)
    end
    local value, more = q:recv()
    assert(value == nil and not more)
end

-- A scalar transfer and an ordinary userdata writer share the same slots.
-- Only the first position can be replaced. The other positions must
-- retain their values and the ring must still drain after close.
do
    local q, start, finished = channel(3), channel(), channel()
    local record = {marker = 17}
    spawn(function()
        start:send(true)
        for i = 1, rounds * 8 do
            assert(debug.setuservalue(q, record, 1) == q)
            local v, present = debug.getuservalue(q, 1)
            assert(present and (v == nil or v == record or math.type(v) == "integer"))
            if i % rounds == 0 then collectgarbage("step") end
        end
        finished:send(true)
    end)
    assert(start:recv())
    for i = 1, rounds * 8 do
        q:send(i)
        q:send(false)
        q:send(-i)
        local v, more = q:recv()
        assert(more and (v == i or (v == record and v.marker == 17)))
        assert(q:recv() == false and q:recv() == -i)
    end
    assert(finished:recv())
    q:send(1)
    assert(debug.setuservalue(q, record, 1) == q)
    q:send(nil)
    q:send(3)
    q:close()
    assert(q:recv() == record)
    local v, more = q:recv()
    assert(v == nil and more and q:recv() == 3)
    v, more = q:recv()
    assert(v == nil and not more)
end

-- Wrap a partially drained buffer at a non-power-of-two capacity.
-- Cross the full and empty boundaries with a peer, then reuse the buffer
-- after the peer has returned. A nil message must survive both handoffs.
do
    local queue, ack = channel(3), channel()
    for i = 1, rounds do
        queue:send(i)
        queue:send(nil)
        queue:send(-i)
        spawn(function(ticket)
            queue:send(ticket + 1)
            ack:send(ticket)
        end, i)
        assert(queue:recv() == i)
        assert(ack:recv() == i)
        local value, more = queue:recv()
        assert(value == nil and more)
        assert(queue:recv() == -i and queue:recv() == i + 1)
        queue:send(false)
        assert(queue:recv() == false)
    end
    queue:close()
    local ok, err = xpcall(queue.send, tostring, queue, 1)
    assert(not ok and err:find("closed"))
    local success, value, more = pcall(queue.recv, queue)
    assert(success and value == nil and not more)
end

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

-- Exercise both queues on one ring. Interleave scalar handoffs with
-- rooted messages, force wraparound and drain after the last send.
for _, capacity in ipairs({1, 7, 64}) do
    local q, sent, chunks = channel(capacity), channel(workers), channel(workers)
    for i = 1, workers do
        spawn(function()
            local values = {}
            while true do
                local v, ok = q:recv()
                if not ok then break end
                values[#values+1] = type(v) == "table" and v[1] or v
            end
            chunks:send(values)
        end)
        spawn(function(base)
            for step = 1, rounds do
                local ticket = base + step
                if step % 17 == 0 then q:send({ticket})
                else q:send(ticket) end
            end
            sent:send(true)
        end, (i-1)*rounds)
    end
    for _ = 1, workers do assert(sent:recv()) end
    q:close()
    local tickets = {}
    for _ = 1, workers do
        local batch, ok = chunks:recv()
        assert(ok)
        local last = {}
        for _, v in ipairs(batch) do
            local producer = (v-1)//rounds
            assert(v > 0 and v <= workers*rounds and not tickets[v])
            assert(not last[producer] or last[producer] < v)
            last[producer], tickets[v] = v, true
        end
    end
    for i = 1, workers*rounds do assert(tickets[i]) end
end

local tasks = require("luthr.tasks")
if arg[1] == "serial" then assert(tasks.snapshot().slots == 1) end

local function wait_until_parked()
    while true do
        local stats = tasks.snapshot()
        if stats.running == 0 and stats.runnable == 0 then return end
        os.sleep(1)
    end
end

-- One task reuses its wait slot on different channels. While its next
-- offer is parked, the previous channel must buffer independently.
do
    local first, second, ready = channel(1), channel(1), channel(1)
    spawn(function()
        for i = 1, 8 do
            ready:send(i)
            assert(first:recv() == i)
            ready:send(-i)
            assert(second:recv() == -i)
        end
        ready:close()
    end)
    local function parked(ticket)
        assert(ready:recv() == ticket)
        wait_until_parked()
    end
    for i = 1, 8 do
        parked(i)
        second:send(false)
        assert(second:recv() == false)
        first:send(i)
        parked(-i)
        first:send(nil)
        local value, more = first:recv()
        assert(value == nil and more)
        second:send(-i)
    end
    assert(ready:recv() == nil)
end

-- A sender arriving first must wait for acceptance. A second sender
-- joins behind the offer. Closing before acceptance rejects both, and
-- closing just after acceptance cannot revoke the first receipt.
for count = 1, 2 do
    for mode = 1, 5 do
        local q, ready, results = channel(0), channel(1), channel(count)
        -- Replacing an existing object needs the usual write barrier.
        if mode == 5 then assert(debug.setuservalue(q, {}, 1) == q) end
        for id = 1, count do
            spawn(function(ticket)
                ready:send(ticket)
                local ok, err = pcall(function() q:send(ticket) end)
                assert(ok or err:find("send on closed channel", 1, true))
                results:send(ok and ticket or -ticket)
            end, id)
            assert(ready:recv() == id)
            wait_until_parked()
            assert(debug.getuservalue(q, 1) == 1)
        end
        collectgarbage("collect")
        if mode == 1 then
            assert(debug.setuservalue(q, nil, 1) == q)
            local value, more = q:recv()
            assert(value == nil and more)
            if count == 2 then assert(q:recv() == 2) end
        elseif mode == 2 or mode == 5 then
            assert(q:recv() == 1)
        end
        if mode == 4 then debug.getmetatable(q).__gc(q) else q:close() end
        local seen = {}
        for i = 1, count do
            local result = results:recv()
            assert(not seen[math.abs(result)])
            seen[math.abs(result)] = result
        end
        assert(seen[1] == ((mode <= 2 or mode == 5) and 1 or -1))
        if count == 2 then assert(seen[2] == (mode == 1 and 2 or -2)) end
        local value, more = q:recv()
        assert(value == nil and not more and debug.getuservalue(q, 1) == nil)
    end
end

-- A scalar sender blocked on a full ring must leave the user values
-- accessible. Replace the head while it waits, then free space or close.
for _, closing in ipairs({false, true}) do
    local q, ready = channel(2), channel()
    q:send(1)
    q:send(false)
    spawn(function()
        ready:send(true)
        local ok, err = pcall(function() q:send(3) end)
        assert(ok == not closing and (ok or err:find("closed")))
        done:send(true)
    end)
    assert(ready:recv())
    wait_until_parked()
    assert(debug.setuservalue(q, {ticket = 2}, 1) == q)
    collectgarbage("collect")
    if closing then q:close() end
    assert(q:recv().ticket == 2)
    assert(done:recv())
    if not closing then q:close() end
    assert(q:recv() == false)
    if not closing then assert(q:recv() == 3) end
    local value, more = q:recv()
    assert(value == nil and not more)
end

-- A host that has just released several parked workers can encounter
-- a close, explicit finalizer or full buffer before it registers a wait.
-- The workers stay live until the host has handled the whole response.
for mode = 1, 3 do
    local n = mode == 1 and 16 or 65
    local starts, ready, replies, ack = {}, channel(n), channel(3), channel(n)
    for i = 1, n do
        starts[i] = channel(1)
        spawn(function(id, start)
            ready:send(id)
            assert(start:recv() == id)
            if mode == 1 then
                replies:send(id)
            elseif id == 1 then
                if mode == 2 then replies:close()
                else debug.getmetatable(replies).__gc(replies) end
            end
            assert(ack:recv())
            done:send(id)
        end, i, starts[i])
    end
    for _ = 1, n do assert(ready:recv()) end
    wait_until_parked()
    for i = 1, n do starts[i]:send(i) end
    local value, more = replies:recv()
    if mode == 1 then
        local seen = {}
        for i = 1, n do
            assert(more and value >= 1 and value <= n and not seen[value])
            seen[value] = true
            if i == 1 then collectgarbage("collect") end
            if i < n then value, more = replies:recv() end
        end
    else
        assert(value == nil and not more)
    end
    for _ = 1, n do ack:send(true) end
    for _ = 1, n do assert(done:recv()) end
end

-- A host may stop sending before a batch fills. The next operation can
-- be a pure Lua loop, a suspended coroutine, a blocking receive or a GC.
-- Workers that previously parked quickly can also switch to longer turns.
do
    local n = 67
    local starts, ready, replies, progress = {}, channel(n), channel(n), {}
    for i = 1, n do
        starts[i] = channel(1)
        spawn(function(id, start)
            ready:send(id)
            for round = 1, 4 do
                local v, ok = start:recv()
                assert(ok and v == round)
                if round == 2 then
                    local sum = 0
                    for j = 1, 4096 do sum = sum + j end
                    assert(sum == 8390656)
                elseif round == 3 and id == 1 then
                    os.sleep(1)
                end
                progress[id] = round
                replies:send(id)
            end
        end, i, starts[i])
    end
    for _ = 1, n do assert(ready:recv()) end
    for round = 1, 4 do
        wait_until_parked()
        if round == 1 then
            starts[1]:send(round)
            while progress[1] ~= round do end
            for i = 2, n do starts[i]:send(round) end
        elseif round == 3 then
            local co = coroutine.create(function()
                for i = 1, n do starts[i]:send(round) end
                coroutine.yield()
            end)
            assert(coroutine.resume(co))
            assert(coroutine.status(co) == "suspended")
        else
            for i = 1, n do starts[i]:send(round) end
            if round == 4 then collectgarbage("collect") end
        end
        local received = {}
        for _ = 1, n do
            local id = replies:recv()
            assert(not received[id] and progress[id] == round)
            received[id] = true
        end
    end
end

-- A long series of wakes crosses multiple VM polls. The host must still
-- receive the buffered prefix when workers need the host to make progress.
-- Cross the publication boundaries in both directions. A managed call
-- can publish the entire group or leave only one last wake for the host.
do
    local n = 301
    local starts, ready, replies, resume = {}, channel(n), channel(n + 1), channel(1)
    for i = 1, n do
        starts[i] = channel(1)
        spawn(function(id, start)
            ready:send(id)
            while true do
                local round, more = start:recv()
                if not more then break end
                if id == 1 then assert(resume:recv() == round) end
                -- A previously short worker can enter native code or use
                -- a full poll interval while its peers are still queued.
                if round == 2 and id == 2 then os.sleep(1) end
                if round == 3 and id % 17 == 0 then
                    local sum = 0
                    for j = 1, 4096 do sum = sum + j end
                    assert(sum == 8390656)
                end
                replies:send(round * n + id)
            end
            done:send(id)
        end, i, starts[i])
    end
    for _ = 1, n do assert(ready:recv()) end
    for round, count in ipairs({n, n-1, n, 7, 63, 31, 32, 33, 255, 256, 257, n}) do
        wait_until_parked()
        local marker
        if round % 2 == 0 then marker = {round} end
        replies:send(marker)
        local split = count - round % 3
        for i = 1, split do starts[i]:send(round) end
        if round > 3 then tasks.snapshot() end
        for i = split + 1, count do starts[i]:send(round) end
        local prefix, more = replies:recv()
        assert(more and prefix == marker)
        if round == 1 then collectgarbage("collect") end
        resume:send(round)
        local received = {}
        for _ = 1, count do
            local id = replies:recv() - round * n
            assert(id >= 1 and id <= count and not received[id])
            received[id] = true
        end
    end
    for i = 1, n do starts[i]:close() end
    for _ = 1, n do assert(done:recv()) end
end

-- Wait until every sender is parked. A receive releases one position,
-- while close and explicit finalization must release all remaining calls.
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
        wait_until_parked()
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

-- Joining an existing receiver must preserve FIFO delivery. Close and
-- explicit finalization must also wake a lone receiver with an empty result.
for _, capacity in ipairs({0, 1, 3}) do
    for mode = 1, 4 do
        local inbox, ready, results = channel(capacity), channel(1), channel(2)
        local count = mode == 1 and 2 or 1
        for i = 1, count do
            spawn(function(id)
                ready:send(id)
                local value, more = inbox:recv()
                results:send({id, value, more})
            end, i)
            assert(ready:recv() == i)
            wait_until_parked()
        end
        collectgarbage("collect")
        local record = {}
        if mode == 1 then inbox:send(nil); inbox:send(false)
        elseif mode == 2 then inbox:send(record)
        elseif mode == 3 then inbox:close()
        else debug.getmetatable(inbox).__gc(inbox) end
        local seen = {}
        for _ = 1, count do
            local r = results:recv()
            assert(not seen[r[1]])
            seen[r[1]] = true
            if mode == 1 then
                assert(r[3] and ((r[1] == 1 and r[2] == nil) or
                                 (r[1] == 2 and r[2] == false)))
            elseif mode == 2 then assert(r[3] and r[2] == record)
            else assert(r[2] == nil and r[3] == false) end
        end
    end
end

-- Replacing one managed C method with another leaves the value tag intact.
-- Both method calls and field reads must observe edits to the shared table.
do
    local q, other = channel(2), channel(1)
    local mt = debug.getmetatable(q)
    local send, recv = mt.send, mt.recv
    for i = 1, rounds do q:send(i); assert(q:recv() == i) end
    q:send(17)
    mt.send = recv
    collectgarbage("collect")
    assert(q:send(23) == 17 and other.send == recv)
    rawset(mt, "send", send)
    rawset(mt, "recv", function() return 41 end)
    assert(other:recv() == 41)
    mt.recv = recv
    mt.__index = {send = function(self, n) return self == q and n end}
    assert(q:send(19) == 19 and other.recv == nil)
    mt.__index = mt
    q:send(false)
    assert(q:recv() == false)
end
