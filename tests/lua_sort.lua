local l = require("luthr")
local tasks = require("luthr.tasks")

assert(not pcall(l.sort, "bad"))
assert(not pcall(l.sort, {}, 3))
assert(not pcall(l.sort_by, {}))
assert(not pcall(l.sort_by, {}, false))
assert(not pcall(l.sort, {1, "x"}))
assert(select("#", l.sort({})) == 0)
local calls = 0
local function key(x)
    calls = calls + 1
    return x
end
l.sort_by({}, key)
assert(calls == 0)
l.sort_by({42}, key)
assert(calls == 1)
local mt = {__lt = function(a,b) return a.x < b.x end}
local list = {setmetatable({x=2}, mt), setmetatable({x=1}, mt)}
l.sort(list)
assert(list[1].x == 1)
for _, t in ipairs({
    {math.maxinteger, 2^53, 2^53 + 2, 9007199254740993, math.mininteger, 0.25},
    {"a\0b", "b", "a", "", "a\0a", "abc", "aa"},
}) do
    local expected = {table.unpack(t)}
    table.sort(expected)
    assert(select("#", l.sort(t)) == 0)
    for i, v in ipairs(expected) do assert(t[i] == v) end
end

local function sequence(n)
    local t = {name = "list"}
    for i = 1, n do t[i] = i end
    return t
end

local n = 17001
tasks.run({function()
    local parent = coroutine.running()
    local t = sequence(n)
    l.sort_by(t, function(x)
        assert(coroutine.running() == parent)
        return -x
    end)
    assert(t[1] == n and t[n] == 1)
end}, 1)

tasks.run({function()
    local t, seen, workers = sequence(n), {}, {}
    local parent = coroutine.running()
    local left, right = coroutine.channel(), coroutine.channel()
    assert(select("#", l.sort_by(t, function(x)
        assert(not seen[x])
        seen[x] = true
        if x == 1 then
            workers[1] = coroutine.running()
            left:send(true)
            assert(right:recv())
        elseif x == n then
            workers[2] = coroutine.running()
            assert(left:recv())
            assert(tasks.snapshot().tasks == 3) -- parent and both joined workers
            collectgarbage()
            right:send(true)
        end
        return tostring(x % 7)
    end)) == 0)
    assert(workers[1] ~= parent and workers[2] ~= parent and workers[1] ~= workers[2])
    assert(tasks.snapshot().tasks == 1)
    assert(t.name == "list" and #t == n)
    for i = 1, n do
        assert(seen[t[i]])
        seen[t[i]] = nil
        if i > 1 then
            local a, b = t[i-1], t[i]
            assert(a % 7 < b % 7 or (a % 7 == b % 7 and a < b))
        end
    end
    local child = false
    l.sort(t, function(a,b)
        if a == 1 then child = child or coroutine.running() ~= parent end
        return a > b
    end)
    assert(child)
    for i = 1, n do assert(t[i] == n+1-i) end
    l.sort(t)
    for i = 1, n do assert(t[i] == i) end

    -- Failure must cancel a blocked sibling, join it and preserve the error object.
    local ready, block, marker = coroutine.channel(), coroutine.channel(), {}
    local ok, err = pcall(l.sort_by, t, function(x)
        if x == 1 then ready:send(true); block:recv() end
        if x == n then ready:recv(); error(marker) end
        return -x
    end)
    assert(not ok and err == marker)
    assert(tasks.snapshot().tasks == 1)
    ok, err = pcall(l.sort, t, function() error(marker) end)
    assert(not ok and err == marker)
    for i = 1, n do assert(t[i] == i) end
end}, 2)

-- Group failure must reach a sort waiting for its own blocked children.
local ready, block = coroutine.channel(), coroutine.channel()
local ok, err = pcall(tasks.run, {
    function()
        l.sort_by(sequence(n), function(x)
            ready:send(true)
            return block:recv()
        end)
    end,
    function()
        ready:recv()
        ready:recv()
        error("cancel parent")
    end,
}, 2)
assert(not ok and tostring(err):find("cancel parent", 1, true))

-- Unequal runs, an unpaired tail, ties across every merge boundary and
-- concurrent sorts sharing fewer slots than the total worker count.
local function uneven()
    local size = 3 * 8192 + 5
    local t = {}
    for i = 1, size do t[i] = {i=i, k=(i * 13) % 17} end
    l.sort_by(t, function(row) return row.k end)
    local seen = {}
    for i = 1, size do
        assert(not seen[t[i].i])
        seen[t[i].i] = true
        if i > 1 then
            local a, b = t[i-1], t[i]
            assert(a.k < b.k or (a.k == b.k and a.i < b.i))
        end
    end
    l.sort(t, function(a,b) return a.i < b.i end)
    for i = 1, size do assert(t[i].i == i) end
end
tasks.run({uneven, uneven}, 3)

-- Plain main-thread calls start the VM scheduler lazily. Active hooks keep
-- callback execution local to the instrumented thread.
local t = sequence(n)
local main = coroutine.running()
debug.sethook(function() end, "", 1000)
l.sort_by(t, function(x)
    assert(coroutine.running() == main)
    return -x
end)
debug.sethook()
-- A main-thread key callback also runs through the worker stack gates
-- once hooks are removed. Exercise both ends of a full pair of runs.
assert(t[1] == n and t[n] == 1)
t = sequence(n)
local first, last, active
l.sort_by(t, function(x)
    if x == n then
        first = coroutine.running()
        active = tasks.snapshot().tasks
    end
    if x == 1 then last = coroutine.running() end
    return -x
end)
assert(first and last and t[1] == n and t[n] == 1)
if tasks.snapshot().slots > 1 then
    assert(first ~= main and last ~= main and first ~= last)
    assert(active > 0)
else
    assert(first == main and last == main)
    assert(active == 0)
end
assert(tasks.snapshot().tasks == 0)
l.sort(t)
for i = 1, n do assert(t[i] == i) end
