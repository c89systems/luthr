local socket = require("socket")
local latency = assert(tonumber(arg[1])) / 1000
local cadence = math.min(latency, 5)
local max_stall_span, stall_cooldown = 30, 5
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

local delayed, active_stalls, next_stall, normal_replies = {}, 0, 0, 2
local stall_deadline, resume_stalls_at = nil, 0
local function finish_stall(id)
    delayed[id], active_stalls = nil, active_stalls - 1
    if active_stalls == 0 then stall_deadline = nil end
end

while next(ids) do
    local deadline = stall_deadline or math.huge
    for _, wait in pairs(delayed) do deadline = math.min(deadline, wait.due) end
    local readers = {}
    for peer in pairs(ids) do readers[#readers + 1] = peer end
    local timeout = math.max(0, math.min(5, deadline - socket.gettime()))
    local ready, _, err = socket.select(readers, nil, timeout)
    assert(not err or err == "timeout", err)

    local now = socket.gettime()
    local cutoff = stall_deadline and now >= stall_deadline
    for id, wait in pairs(delayed) do
        if cutoff or now >= wait.due then
            reply(peers[id], wait.response)
            finish_stall(id)
        end
    end
    if cutoff then resume_stalls_at = socket.gettime() + stall_cooldown end

    local target
    -- Sample from connections with traffic, and let healthy replies through
    -- between stalls even when a blocking reader resumes after the timer.
    if latency > 0 and active_stalls < 2 and normal_replies >= 2
            and #ready > 0 and now >= next_stall and now >= resume_stalls_at then
        target = ready[1 + math.floor(math.random() * #ready)]
    end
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
            if peer == target and (not stall_deadline or now < stall_deadline) then
                local duration = latency * (0.5 + 0.5 * math.random())
                -- Arm the next stall independently of when this reply is released.
                next_stall = now + cadence * (0.15 + 0.9 * math.random())
                stall_deadline = stall_deadline or now + max_stall_span
                delayed[id], active_stalls = {response = response, due = now + duration}, active_stalls + 1
                normal_replies = 0
                reply(peer, "LAG\n")
            else
                reply(peer, response)
                normal_replies = math.min(normal_replies + 1, 2)
            end
        elseif failure == "closed" then
            local id = ids[peer]
            ids[peer], peers[id], partial[peer] = nil, nil, nil
            peer:close()
            if delayed[id] then finish_stall(id) end
        else
            assert(failure == "timeout" and #prefix < 32, failure)
            partial[peer] = prefix
        end
    end
end
