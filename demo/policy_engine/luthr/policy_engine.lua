local _, _, run = ...

local function build(paths, g)
    local routes = {}
    for k = 0, 4095 do
        if k%8 ~= 7 then
            routes[paths[k]] = {role=(k>>3)&3, route=g*4096 + ((k+137*g)&4095)}
        end
    end
    return {generation=g, routes=routes}
end

return function(n, rounds)
    local paths = {}
    for k = 0, 4095 do paths[k] = "/tenant/" .. k end
    local state = {current=build(paths, 0)}
    local function work(id, round)
        if id == n then
            state.current = build(paths, round)
            return 0
        end
        local last, total = round-1, 0
        for i = 0, 4095 do
            local k = (4051*i + 103*id)&4095
            local view = state.current
            local g, rule = view.generation, view.routes[paths[k]]
            assert(g >= last and g <= round)
            last = g
            if not rule then
                assert(k%8 == 7)
                total = total + 404
            else
                local tenant = (rule.route - 137*g)&4095
                assert(rule.route//4096 == g and tenant == k and k%8 ~= 7)
                total = total + ((k&3) < rule.role and 403 or tenant+1)
            end
        end
        assert(total == 5010432)
        return total
    end
    local sum, ns, samples = run(n+1, rounds, work)
    assert(state.current.generation == rounds)
    return sum, ns, samples
end
