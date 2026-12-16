local spawn, clock = ...
local channel = coroutine.channel

local function member(id, inbox, next_inbox, control)
    control:send(0)
    local count = 0
    while true do
        local token = inbox:recv()
        if token < 0 then break end
        count = count + 1
        if token == 0 then control:send(id)
        else next_inbox:send(token - 1) end
    end
    control:send(count)
end

return function(n, hops)
    assert(n >= 2 and hops >= 1)
    local boxes, control = {}, channel(0)
    for i = 1, n do boxes[i] = channel(0) end
    for i = 1, n do spawn(member, i, boxes[i], boxes[i % n + 1], control) end
    for _ = 1, n do control:recv() end
    local start = clock()
    boxes[1]:send(hops)
    local winner = control:recv()
    local elapsed = clock() - start
    for i = 1, n do boxes[i]:send(-1) end
    local visits = 0
    for _ = 1, n do visits = visits + control:recv() end
    assert(winner == 1 + hops % n and visits == hops + 1)
    return winner, elapsed
end
