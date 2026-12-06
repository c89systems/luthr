local tasks = require("luthr.tasks")
assert(tasks.workers() == 0)
assert(not pcall(tasks.pipe, 65))
assert(not pcall(tasks.sleep, -1))

local began = false
assert(not pcall(tasks.run, {function() began = true end, "wrong"}))
assert(not began)

-- Both workers have live jobs in the same VM, and each publishes its result.
local ready, overlap, results = {tasks.pipe(), tasks.pipe()}, {}, {}
local function work(id)
    ready[id]:send("ready")
    assert(ready[3 - id]:recv() == "ready")
    local total = 0
    for i = 1, 2000 do
        local slots, running = tasks.workers()
        assert(slots == 2 and running <= slots)
        if running == 2 then
            overlap[id] = true
        end
        total = total + i * id
    end
    results[id] = total
end
tasks.run({function() work(1) end, function() work(2) end}, 2)
assert(overlap[1] or overlap[2], "no overlapping worker execution")
assert(results[1] == 2001000 and results[2] == 4002000)

-- A single worker still hands off when a full pipe needs a reader.
local pipe = tasks.pipe(1)
tasks.run({
    function()
        for i = 1, 30 do
            assert(pipe:send(tostring(i)) == #tostring(i))
        end
        pipe:close()
    end,
    function()
        for i = 1, 30 do
            assert(pipe:recv() == tostring(i))
        end
        assert(pipe:recv() == nil)
        tasks.sleep(1)
    end,
}, 1)

-- An error cancels a parked sibling and preserves the original error value.
local parked, started = tasks.pipe(), tasks.pipe()
local reason = {}
local ok, failure = pcall(tasks.run, {
    function() started:send("ready"); parked:recv() end,
    function() assert(started:recv() == "ready"); error(reason, 0) end,
}, 1)
assert(not ok and failure == reason)
assert(parked:stats().waiting_receivers == 0)
assert(tasks.workers() == 0)
tasks.run({function() assert(tasks.workers() == 1) end}, 1)

-- A background child is owned by the VM when its explicit task group ends.
local trigger, reply = coroutine.channel(), coroutine.channel()
tasks.run({function()
    coroutine.spawn(function() reply:send(trigger:recv()) end)
end}, 1)
trigger:send(42)
assert(reply:recv() == 42)

local during, after = coroutine.channel(), coroutine.channel()
coroutine.spawn(function() after:send(during:recv()) end)
tasks.run({function() during:send(17) end})
assert(after:recv() == 17)
