local tasks = require("luthr.tasks")
assert(tasks.workers() == 0)
local initial_limit = tasks.thread_limit()
tasks.run({function() assert(tasks.thread_limit(2) == 2) end}, 1)
assert(tasks.thread_limit() == 2)
tasks.run({function() assert(tasks.thread_limit() == 2) end}, 1)
assert(tasks.thread_limit(initial_limit) == initial_limit)
assert(not pcall(tasks.pipe, 65))
assert(not pcall(tasks.sleep, -1))

local began = false
assert(not pcall(tasks.run, {function() began = true end, "wrong"}))
assert(not began)

-- Both workers have live jobs in the same VM, and each publishes its result.
local ready, results = {tasks.pipe(), tasks.pipe()}, {}
local overlap = false
local function work(id)
    local slots, running = tasks.workers()
    assert(slots == 2 and running >= 0 and running <= slots)
    ready[id]:send("ready")
    assert(ready[3 - id]:recv() == "ready")

    -- Keep both jobs live until the managed snapshot observes both slots.
    -- CTest's timeout catches a scheduler that never dispatches them together.
    if id == 1 then
        while tasks.snapshot().running ~= 2 do end
        overlap = true
    else
        while not overlap do end
    end

    local total = 0
    for i = 1, 2000 do
        total = total + i * id
    end
    results[id] = total
end
tasks.run({function() work(1) end, function() work(2) end}, 2)
assert(overlap)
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

-- A graceful close drains buffered data. Explicit finalization can also
-- close a pipe while active receivers still hold its lifetime leases.
for _, finalize_while_waiting in ipairs({false, true}) do
    local closing = tasks.pipe(2)
    local finalize = debug.getmetatable(closing).__gc
    local receivers, jobs, outcomes = 8, {}, {}
    for i = 1, receivers do
        jobs[i] = function()
            local chunk = closing:recv()
            if chunk ~= nil then
                assert(chunk == "tail" and closing:recv() == nil)
            end
            outcomes[i] = chunk or false
        end
    end
    jobs[receivers + 1] = function()
        while closing:stats().waiting_receivers ~= receivers do coroutine.yield() end
        if finalize_while_waiting then
            finalize(closing)
        else
            assert(closing:send("tail") == 4)
            assert(closing:close())
        end
    end
    tasks.run(jobs, 2)
    local received = 0
    for i = 1, receivers do
        assert(outcomes[i] == false or outcomes[i] == "tail")
        if outcomes[i] == "tail" then received = received + 1 end
    end
    assert(received == (finalize_while_waiting and 0 or 1))
    if not finalize_while_waiting then finalize(closing) end
    local stats = closing:stats()
    assert(stats.closed and not stats.ready and stats.waiting_receivers == 0)
    assert(closing:recv() == nil)
end

-- Cleanup can execute through multiple polls after the task has returned.
-- Its allocations must outlive the retiring task when they escape.
local reason = {}
local retained
local success, original = pcall(tasks.run, {function()
    local cleanup <close> = setmetatable({}, {__close = function()
        local rows = {}
        for i = 1, 4096 do rows[i] = {value=i} end
        retained = rows
        for i = 1, 4096 do rows = {value=i} end
        assert(rows.value == 4096)
    end})
    error(reason, 0)
end}, 1)
assert(not success and original == reason)
collectgarbage("collect")
for i = 1, 4096 do assert(retained[i].value == i) end
retained = nil

-- An error cancels a parked sibling and preserves the original error value.
local parked, started = tasks.pipe(), tasks.pipe()
local ok, failure = pcall(tasks.run, {
    function() started:send("ready"); parked:recv() end,
    function() assert(started:recv() == "ready"); error(reason, 0) end,
}, 1)
assert(not ok and failure == reason)
assert(parked:stats().waiting_receivers == 0)
assert(tasks.workers() == 0)
tasks.run({function() assert(tasks.workers() == 1) end}, 1)

-- A group error interrupts a sibling in a timed native wait.
local sleeper
ok, failure = pcall(tasks.run, {
    function()
        sleeper = coroutine.running()
        os.sleep(60000)
        error("sleep returned before cancellation")
    end,
    function()
        while true do
            local frame = sleeper and debug.getinfo(sleeper, 0, "f")
            if frame and frame.func == os.sleep then break end
            coroutine.yield()
        end
        error(reason, 0)
    end,
}, 2)
assert(not ok and failure == reason)

-- The first failing task can itself be parked during cleanup.
local empty = coroutine.channel()
for _, wait in ipairs({empty.recv, os.sleep}) do
    local cleanup_finished
    ok, failure = pcall(tasks.run, {
        function()
            local cleanup <close> = setmetatable({}, {__close = function()
                if wait == os.sleep then
                    os.sleep(60000)
                else
                    local received, err = pcall(empty.recv, empty)
                    assert(not received and err:find("channel wait cancelled", 1, true))
                end
                cleanup_finished = true
            end})
            error(reason, 0)
        end,
    }, 1)
    assert(not ok and failure == reason and cleanup_finished)
end
tasks.run({function() assert(tasks.workers() == 1) end}, 1)

-- A failing job can depend on a sibling's cleanup completing.
local entered, cleaned = coroutine.channel(1), coroutine.channel(1)
local first_cleanup_finished
ok, failure = pcall(tasks.run, {
    function()
        local cleanup <close> = setmetatable({}, {__close = function()
            first_cleanup_finished = cleaned:recv()
        end})
        assert(entered:recv())
        error(reason, 0)
    end,
    function()
        local cleanup <close> = setmetatable({}, {__close = function()
            cleaned:send(true)
        end})
        entered:send(true)
        os.sleep(60000)
    end,
}, 2)
assert(not ok and failure == reason and first_cleanup_finished)

-- A controller-cancelled channel wait preserves the task's original error.
ok, failure = pcall(tasks.run, {function()
    local collect <close> = setmetatable({}, {__close = function() collectgarbage("collect") end})
    local cleanup <close> = setmetatable({}, {__close = function() empty:recv() end})
    error({marker = "original error"}, 0)
end}, 1)
assert(not ok and type(failure) == "table" and failure.marker == "original error")

-- A Lua error from ordinary cleanup is still returned to the caller.
local cleanup_error = {}
ok, failure = pcall(tasks.run, {function()
    local cleanup <close> = setmetatable({}, {__close = function() error(cleanup_error, 0) end})
    error(reason, 0)
end}, 1)
assert(not ok and failure == cleanup_error)

-- A failed group can leave a spawned child on the scheduler reused by the next group.
local wake_child, child_done = coroutine.channel(), coroutine.channel()
ok, failure = pcall(tasks.run, {function()
    coroutine.spawn(function() child_done:send(wake_child:recv()) end)
    error(reason, 0)
end}, 1)
assert(not ok and failure == reason)
tasks.run({function() wake_child:send(17) end}, 1)
assert(child_done:recv() == 17)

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

-- A VM-owned coroutine can sample each explicit group's lifetime.
local sample, observed = coroutine.channel(), coroutine.channel()
coroutine.spawn(function()
    for _ = 1, 3 do
        sample:recv()
        observed:send({tasks.workers()})
    end
end)
local function counts()
    sample:send(true)
    return table.unpack((observed:recv()))
end
do
    local slots, running = counts()
    assert(slots == 0 and running == 0)
end
tasks.run({function()
    local slots, running = counts()
    assert(slots >= 1 and running >= 0 and running <= slots)
end})
do
    local slots, running = counts()
    assert(slots == 0 and running == 0)
end
