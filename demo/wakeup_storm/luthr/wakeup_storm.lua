local _, _, run = ...

return function(n, rounds)
    return run(n, rounds, function(id, round)
        return (round-1)*n + id+1
    end)
end
