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

local delayed, active_stalls, next_stall = {}, 0, 0

local function choose_target()
    local candidates = {}
    for id = 1, 8 do
        if peers[id] and not delayed[id] then candidates[#candidates + 1] = id end
    end
    if #candidates > 0 then return candidates[math.random(#candidates)] end
end

local target = latency > 0 and choose_target() or nil
while next(ids) do
    local now, timeout = socket.gettime(), 5
    for id, wait in pairs(delayed) do
        if now >= wait.due then
            reply(peers[id], wait.response)
            delayed[id], active_stalls = nil, active_stalls - 1
        else
            timeout = math.min(timeout, wait.due - now)
        end
    end
    if not target and latency > 0 then target = choose_target() end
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
            assert(not delayed[id], "request arrived before its previous reply")
            local opponent = id % 2 == 1 and id + 1 or id - 1
            if peers[opponent] then incoming[opponent] = incoming[opponent] + attack end
            local response = ("%d\n"):format(incoming[id])
            incoming[id] = 0
            local now = socket.gettime()
            if id == target and active_stalls < 2 and now >= next_stall then
                local duration = latency * (0.2 + 0.8 * math.random())
                -- Arm the next stall independently of when this reply is released.
                next_stall = now + latency * (0.25 + 1.5 * math.random())
                delayed[id], active_stalls = {response = response, due = now + duration}, active_stalls + 1
                target = choose_target()
                reply(peer, "LAG\n")
            else
                reply(peer, response)
            end
        elseif failure == "closed" then
            local id = ids[peer]
            ids[peer], peers[id], partial[peer] = nil, nil, nil
            peer:close()
            if delayed[id] then delayed[id], active_stalls = nil, active_stalls - 1 end
            if id == target then target = choose_target() end
        else
            assert(failure == "timeout" and #prefix < 32, failure)
            partial[peer] = prefix
        end
    end
end
