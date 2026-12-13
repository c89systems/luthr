local luthr = require("luthr")
local tasks = require("luthr.tasks")

-- Two equal runs let us target the first comparison or a cross-run merge.
local n = 16384
tasks.run({function()
    local list = {}
    for i = 1, n do list[i] = i end

    local function rejected(sort, callback)
        local ok, err = pcall(sort, list, callback)
        assert(not ok, "sort accepted an incomplete worker")
        assert(tostring(err):find("sort worker closed before completion", 1, true), tostring(err))
        for i = 1, n do assert(list[i] == i) end
    end

    rejected(luthr.sort, function(a, b)
        if a == 2 and b == 1 then coroutine.close(coroutine.running()) end
        return a > b
    end)
    rejected(luthr.sort, function(a, b)
        if a > n // 2 and b <= n // 2 then coroutine.close(coroutine.running()) end
        return a > b
    end)

    -- Preserve the original error if self-close itself fails.
    local reason = {}
    local ok, err = pcall(luthr.sort_by, list, function(x)
        if x == 1 then
            local guard <close> = setmetatable({}, {__close = function() error(reason) end})
            coroutine.close(coroutine.running())
        end
        return -x
    end)
    assert(not ok and err == reason)

    -- The parent must learn of the premature return before joining the sibling.
    local ready, block = coroutine.channel(), coroutine.channel()
    local cleaned = false
    rejected(luthr.sort_by, function(x)
        if x == 1 then
            local guard <close> = setmetatable({}, {__close = function() cleaned = true end})
            ready:send(true)
            block:recv()
        elseif x == n then
            ready:recv()
            coroutine.close(coroutine.running())
        end
        return -x
    end)
    assert(cleaned)
    luthr.sort_by(list, function(x)
        if x == 1 then
            -- A nested coroutine can close without ending its worker.
            local child = coroutine.create(function()
                coroutine.close(coroutine.running())
            end)
            assert(coroutine.resume(child))
            assert(coroutine.status(child) == "dead")
        end
        return -x
    end)
    for i = 1, n do assert(list[i] == n + 1 - i) end
end}, 2)
