local spawn, clock = ...
local channel = coroutine.channel
local size, mask = 16384, 16383

local function build(g)
    local routes = {}
    for key = 0, mask do
        routes[key+1] = g*size + ((key + g*137) & mask)
    end
    return {generation=g, routes=routes}
end

local function actor(id, readers, updates, state, start, done)
    done:send(0)
    for round = 1, updates do
        assert(start:recv() == round)
        local sum = 0
        if id == readers then
            state.current = build(round)
        else
            local last = round-1
            for i = 0, mask do
                local key = (i*4051 + id*103) & mask
                local view = state.current
                local g, value = view.generation, view.routes[key+1]
                local decoded = (value - g*137) & mask
                if g < last or g > round or value // size ~= g or decoded ~= key then
                    error("inconsistent snapshot")
                end
                last, sum = g, sum + decoded + 1
            end
        end
        done:send(sum)
    end
end

return function(n, updates)
    local state, starts, done = {current=build(0)}, {}, channel(n+1)
    for id = 0, n do
        starts[id] = channel(1)
        spawn(actor, id, n, updates, state, starts[id], done)
    end
    for _ = 0, n do done:recv() end
    local before, sum = clock(), 0
    for round = 1, updates do
        for id = 0, n do starts[id]:send(round) end
        for _ = 0, n do sum = sum + done:recv() end
        assert(state.current.generation == round)
    end
    local elapsed = clock() - before
    assert(sum == n*updates*size*(size+1)//2)
    return sum, elapsed
end
