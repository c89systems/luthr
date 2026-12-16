local spawn, clock = ...
local scale = 1 << 24
local limit = 4*scale*scale

local function row(y, n, steps, result)
    local b = (2*y-n)*scale//n
    local sum = 0
    for col = 0, n-1 do
        local a = (3*col-2*n)*scale//n
        local x, z, k = 0, 0, 0
        while k < steps do
            local xx, zz = x*x, z*z
            if xx+zz > limit then break end
            x, z = (xx-zz)//scale+a, (2*x*z)//scale+b
            k = k+1
        end
        sum = sum+k
    end
    result:send(sum*(y+1))
end

return function(n, steps)
    local results = coroutine.channel(n)
    local before = clock()
    for y = 0, n-1 do spawn(row, y, n, steps, results) end
    local sum = 0
    for _ = 1, n do sum = sum + results:recv() end
    local ns = clock() - before
    if n == 32 then assert(sum == 667940) end
    return sum, ns
end
