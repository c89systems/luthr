local _, _, run = ...

local function tree(base, index)
    local node = {value=base+index}
    if index < 16 then
        node.left = tree(base, 2*index)
        node.right = tree(base, 2*index+1)
    end
    return node
end

local function sum(node)
    if not node.left then return node.value end
    return node.value + sum(node.left) + sum(node.right)
end

return function(n, rounds)
    return run(n, rounds, function(id, round)
        local base = ((round-1)*n + id)*64*31
        local roots, total = {}, 0
        for i = 1, 64 do roots[i] = tree(base+(i-1)*31, 1) end
        for i = 64, 1, -1 do total = total + sum(roots[i]) end
        return total
    end)
end
