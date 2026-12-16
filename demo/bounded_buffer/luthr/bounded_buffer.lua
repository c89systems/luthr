local spawn, clock = ...
local channel = coroutine.channel

return function(n, items)
    local buffer, ready, start = channel(64), channel(2*n), channel(2*n)
    local sums, squares = channel(2*n), channel(n)
    for i = 0, n-1 do
        spawn(function(base)
            ready:send(1)
            start:recv()
            for j = 1, items do buffer:send(base + j) end
            sums:send(0)
        end, i*items)
        spawn(function()
            local sum, square = 0, 0
            ready:send(1)
            start:recv()
            for _ = 1, items do
                local v = buffer:recv()
                assert(v > 0 and v <= n*items)
                sum, square = sum + v, square + v*v
            end
            sums:send(sum)
            squares:send(square)
        end)
    end
    for _ = 1, 2*n do ready:recv() end
    local before = clock()
    for _ = 1, 2*n do start:send(1) end
    local sum, square = 0, 0
    for _ = 1, 2*n do sum = sum + sums:recv() end
    for _ = 1, n do square = square + squares:recv() end
    local ns, total = clock() - before, n*items
    assert(sum == total*(total+1)//2 and square == total*(total+1)*(2*total+1)//6)
    return sum, ns
end
