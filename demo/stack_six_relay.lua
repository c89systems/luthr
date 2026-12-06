local socket = require("socket")
local latency = assert(tonumber(arg[1])) / 1000
local listener = assert(socket.bind("127.0.0.1", 0))
local _, port = listener:getsockname()
assert(io.write(port, "\n"))
assert(io.flush())

listener:settimeout(4)
local ids, incoming, partial = {}, {}, {}
for id = 1, 8 do
    local peer = assert(listener:accept())
    assert(peer:setoption("tcp-nodelay", true))
    assert(peer:settimeout(0))
    ids[peer], incoming[id] = id, 0
end
listener:close()

local function reply(peer, message)
    assert(peer:settimeout(0.25))
    local sent, err = peer:send(message)
    assert(peer:settimeout(0))
    if not sent and err ~= "closed" then error(err, 0) end
end

local delayed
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
            local turn, attack = line:match("^(%d+) ([0-4])$")
            assert(turn, "invalid move received")
            local id = ids[peer]
            local opponent = id % 2 == 1 and id + 1 or id - 1
            incoming[opponent] = incoming[opponent] + tonumber(attack)
            local response = ("%d\n"):format(incoming[id])
            incoming[id] = 0
            if id == 1 and tonumber(turn) == 1 and latency > 0 then
                delayed = {peer = peer, message = response, due = socket.gettime() + latency}
            else
                reply(peer, response)
            end
        elseif failure == "closed" then
            ids[peer], partial[peer] = nil, nil
            peer:close()
        else
            assert(failure == "timeout" and #prefix < 32, failure)
            partial[peer] = prefix
        end
    end
    if delayed and socket.gettime() >= delayed.due then
        if ids[delayed.peer] then reply(delayed.peer, delayed.message) end
        delayed = nil
    end
end
