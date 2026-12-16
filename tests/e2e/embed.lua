-- One publication replaces all routes. Return the generation and route
-- together so the host can check that each answer used a single snapshot.
local size, operation = ...
local policy = {}
local function publish(generation)
    local routes = {}
    for id = 1, size do
        routes["/" .. id] = generation .. ":" .. id
    end
    policy.current = { generation, routes }
    return generation
end
publish(0)
local function lookup(path)
    local snapshot = policy.current
    return snapshot[1], snapshot[2][path]
end
if operation == "constant" then
    return function() return 0, "0:42" end, publish
elseif operation == "lookup" then
    return lookup, publish
else
    return function(txn) return lookup(txn.sf:path()) end, publish
end
