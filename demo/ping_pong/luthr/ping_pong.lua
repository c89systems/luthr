local spawn, clock = ...
local channel = coroutine.channel

local function ping(request, reply, control, rounds)
    control:send(0)
    assert(reply:recv() == 0)
    for i = 1, rounds do
        request:send(i)
        assert(reply:recv() == i)
    end
    control:send(rounds)
end

local function pong(request, reply, control, rounds)
    control:send(0)
    for _ = 1, rounds do
        reply:send((request:recv()))
    end
end

return function(actors, rounds)
    assert(actors == 2 and rounds > 0)
    local request, reply, control = channel(0), channel(0), channel(0)
    spawn(ping, request, reply, control, rounds)
    spawn(pong, request, reply, control, rounds)
    control:recv()
    control:recv()
    local start = clock()
    reply:send(0)
    local result = control:recv()
    local elapsed = clock() - start
    assert(result == rounds)
    return result, elapsed
end
