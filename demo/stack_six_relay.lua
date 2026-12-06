local socket = require("socket")
local latency = assert(tonumber(arg[1])) / 1000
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

local delayed, target, next_stall = nil, 1, 0
local function next_target()
    for offset = 1, 8 do
        local id = (target - 1 + offset) % 8 + 1
        if peers[id] then
            target = id
            return
        end
    end
end

while next(ids) do
    local timeout = delayed and math.max(0, delayed.due - socket.gettime()) or 5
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
            if latency > 0 and not delayed and id == target and now >= next_stall then
                reply(peer, "LAG\n")
                delayed = {peer = peer, message = response, due = now + latency}
            else
                reply(peer, response)
            end
        elseif failure == "closed" then
            local id = ids[peer]
            ids[peer], peers[id], partial[peer] = nil, nil, nil
            peer:close()
            if id == target then
                delayed = nil
                next_target()
            end
        else
            assert(failure == "timeout" and #prefix < 32, failure)
            partial[peer] = prefix
        end
    end
    if delayed and socket.gettime() >= delayed.due then
        reply(delayed.peer, delayed.message)
        delayed = nil
        next_stall = socket.gettime() + latency / 2
        next_target()
    end
end
