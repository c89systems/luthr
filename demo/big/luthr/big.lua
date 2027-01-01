local spawn, clock = ...
local channel = coroutine.channel
local max_capacity = 32766

local function route(state, id, n)
    state = state * 48271 % 2147483647
    local peer = 1 + state % (n - 1)
    if peer >= id then peer = peer + 1 end
    return state, peer
end

-- Positive tickets are requests, negative tickets are replies, zero starts
-- the exchange. A finished initiator still serves peers until the final stop.
local function actor(id, n, rounds, boxes, control, expected)
    local inbox = boxes[id]
    local state, sent, waiting = id, 0, 0
    local received, sum = 0, 0
    control:send(0)
    while true do
        local msg = inbox:recv()
        if msg == 0 and sent == rounds then break end
        if msg > 0 then
            local sender = 1 + (msg - 1) % n
            received, sum = received + 1, sum + msg
            boxes[sender]:send(-msg)
        else
            assert(msg == -waiting)
            if sent == rounds then
                control:send(sent)
            else
                local peer
                state, peer = route(state, id, n)
                waiting = sent * n + id
                sent = sent + 1
                boxes[peer]:send(waiting)
            end
        end
    end
    assert(received == expected)
    control:send(sum)
end

return function(n, rounds, check_only)
    assert(n >= 2 and rounds >= 1)
    if check_only and n <= max_capacity then return end
    local incoming = {}
    for id = 1, n do incoming[id] = 0 end
    for id = 1, n do
        local state, peer = id
        for _ = 1, rounds do
            state, peer = route(state, id, n)
            incoming[peer] = incoming[peer] + 1
        end
    end
    if n > max_capacity then
        for id = 1, n do
            local capacity = math.min(n, incoming[id] + 1)
            if capacity > max_capacity then
                local reason = ("actor %d needs mailbox capacity %d, but Luthr allows %d")
                    :format(id, capacity, max_capacity)
                if check_only then return reason end
                error(reason, 0)
            end
        end
    end
    if check_only then return end
    local boxes, control = {}, channel(0)
    for id = 1, n do boxes[id] = channel(math.min(n, incoming[id] + 1)) end
    for id = 1, n do spawn(actor, id, n, rounds, boxes, control, incoming[id]) end
    for _ = 1, n do control:recv() end
    local start = clock()
    for id = 1, n do boxes[id]:send(0) end
    local completed = 0
    for _ = 1, n do completed = completed + control:recv() end
    local elapsed = clock() - start
    for id = 1, n do boxes[id]:send(0) end
    local sum, total = 0, n * rounds
    for _ = 1, n do sum = sum + control:recv() end
    assert(completed == total and sum == total * (total + 1) // 2)
    return sum, elapsed
end
