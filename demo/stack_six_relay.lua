local socket = require("socket")
local latency = assert(tonumber(arg[1])) / 1000
math.randomseed(assert(tonumber(arg[2])))
local listener = assert(socket.bind("127.0.0.1", 0))
local _, port = listener:getsockname()
assert(io.write(port, "\n"))
assert(io.flush())

listener:settimeout(4)
local ids, peers, incoming, partial = {}, {}, {}, {}
for id = 1, 8 do
    local peer = assert(listener:accept())
    assert(peer:setoption("tcp-nodelay", true))
    assert(peer:settimeout(0))
    ids[peer], peers[id], incoming[id] = id, peer, 0
end
listener:close()

local function reply(peer, message)
    assert(peer:settimeout(0.25))
    local sent, err = peer:send(message)
    assert(peer:settimeout(0))
    if not sent and err ~= "closed" then error(err, 0) end
end

local delayed, target, next_stall = {}, 1, 0
local deadline, second, paired = nil, nil, true

local function choose_target(except_match)
    local candidates = {}
    for id = 1, 8 do
        if peers[id] and (id + 1) // 2 ~= except_match then candidates[#candidates + 1] = id end
    end
    if #candidates > 0 then return candidates[math.random(#candidates)] end
end

while next(ids) do
    local timeout = deadline and math.max(0, deadline - socket.gettime()) or 5
    local readers = {}
    for peer in pairs(ids) do readers[#readers + 1] = peer end
    local ready, _, err = socket.select(readers, nil, timeout)
    assert(not err or err == "timeout", err)
    for _, peer in ipairs(ready) do
        local line, failure, prefix = peer:receive("*l", partial[peer])
        if line then
            partial[peer] = nil
            local attack = assert(tonumber(line:match("^([0-4])$")), "invalid attack received")
            local id = ids[peer]
            local opponent = id % 2 == 1 and id + 1 or id - 1
            incoming[opponent] = incoming[opponent] + attack
            local response = ("%d\n"):format(incoming[id])
            incoming[id] = 0
            local now = socket.gettime()
            if latency > 0 and not deadline and id == target and now >= next_stall then
                deadline = now + latency
                second = paired and choose_target((id + 1) // 2) or nil
                paired = not paired
                reply(peer, "LAG\n")
                delayed[id] = response
            elseif id == second and delayed[target] and now + latency / 4 < deadline then
                -- Share the primary deadline so a paired round uses the same cooldown.
                reply(peer, "LAG\n")
                delayed[id], second = response, nil
            else
                reply(peer, response)
            end
        elseif failure == "closed" then
            local id = ids[peer]
            ids[peer], peers[id], partial[peer] = nil, nil, nil
            peer:close()
            delayed[id] = nil
            if id == target and not deadline then
                target = choose_target()
            elseif id == second then
                second = choose_target((target + 1) // 2)
            end
        else
            assert(failure == "timeout" and #prefix < 32, failure)
            partial[peer] = prefix
        end
    end
    if deadline and (socket.gettime() >= deadline or not next(delayed)) then
        for id, response in pairs(delayed) do reply(peers[id], response) end
        delayed, deadline, second = {}, nil, nil
        next_stall = socket.gettime() + latency / 2
        target = choose_target((target + 1) // 2) or choose_target()
    end
end
