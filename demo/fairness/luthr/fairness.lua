local _, _, run = ...

return function(n, rounds)
    return run(n, rounds, function(id, round)
        local seed = (round-1)*n + id+1
        local x = seed
        for _ = 1, 16384 do x = (x*48271) % 2147483647 end
        assert(x == (seed*1706997846) % 2147483647)
        return seed
    end, true)
end
