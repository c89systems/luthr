-- One private release channel per worker. Only the coordinator reads the clock.
local spawn, clock = ...
local channel = coroutine.channel

local function worker(id, rounds, start, done, work)
    done:send(0)
    for round = 1, rounds do
        assert(start:recv() == round)
        done:send(work(id, round))
    end
end

local function echo(_, round)
    return round
end

return function(n, rounds, work, probe)
    local starts, done = {}, channel(n)
    for id = 0, n-1 do
        starts[id] = channel(1)
        spawn(worker, id, rounds, starts[id], done, work)
    end
    local reply
    if probe then
        starts[n], reply = channel(1), channel(1)
        spawn(worker, n, rounds, starts[n], reply, echo)
        reply:recv()
    end
    for _ = 1, n do done:recv() end
    local samples, sum = {}, 0
    local last = probe and n or n-1
    local before = clock()
    for round = 1, rounds do
        local position = (round-1) % (n+1)
        if probe then starts[position], starts[n] = starts[n], starts[position] end
        local start = clock()
        for id = 0, last do starts[id]:send(round) end
        if probe then
            assert(reply:recv() == round)
            samples[round] = clock() - start
            starts[position], starts[n] = starts[n], starts[position]
        end
        for _ = 1, n do sum = sum + done:recv() end
        if not probe then samples[round] = clock() - start end
    end
    return sum, clock() - before, samples
end
