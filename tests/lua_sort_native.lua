local luthr = require("luthr")
local tasks = require("luthr.tasks")
local case = ...
local n, list = 16384, {}
for i = 1, n do list[i] = i end

if case == "reentry" then
    -- print holds the only native permit while __tostring re-enters Lua.
    tasks.thread_limit(3)
    tasks.run({function()
        local caller = coroutine.running()
        print(setmetatable({}, {__tostring = function()
            luthr.sort_by(list, function(x)
                if x == 1 then
                    os.sleep(1)
                    assert(coroutine.running() == caller)
                end
                return -x
            end)
            return "sorted"
        end}))
        assert(list[1] == n and list[n] == 1)
    end}, 2)
elseif case == "cleanup" or case == "self_close_cleanup" then
    -- The failing worker needs its sleeping sibling's permit to close.
    tasks.thread_limit(3)
    tasks.run({function()
        local closed
        local reason = {}
        local ok, err = pcall(luthr.sort_by, list, function(x)
            if x == 1 then
                os.sleep(60000)
            elseif x == n then
                -- Only the sleeper uses a permit before the error. Inspect
                -- scheduler counters without entering another native call.
                while tasks.snapshot().native_active == 0 do end
                local guard <close> = setmetatable({}, {__close = function()
                    local file <close> = assert(io.open("/dev/null", "r"))
                    closed = true
                end})
                if case == "self_close_cleanup" then
                    coroutine.close(coroutine.running())
                end
                error(reason, 0)
            end
            return -x
        end)
        assert(not ok and closed)
        if case == "self_close_cleanup" then
            assert(tostring(err):find("sort worker closed before completion", 1, true), tostring(err))
        else
            assert(err == reason)
        end
        assert(list[1] == 1 and list[n] == n)
    end}, 2)
else
    -- Only a libc pipe keeps reading from the descendant after shell exit.
    local function sort()
        local caller = coroutine.running()
        local data
        luthr.sort_by(list, function(x)
            if x == 1 then
                assert(coroutine.running() ~= caller)
                local pipe <close> = assert(io.popen("(sleep 1; printf late) & exit 7"))
                data = assert(pipe:read("a"))
                local ok, kind, status = pipe:close()
                assert(not ok and kind == "exit" and status == 7)
            end
            return x
        end)
        assert(data == (case == "pipe_spawn" and "" or "late"), tostring(data))
    end
    tasks.run({function()
        if case == "pipe_group" then return sort() end
        local done = coroutine.channel()
        coroutine.spawn({linger = case == "pipe_linger"}, function()
            done:send({pcall(sort)})
        end)
        local outcome = done:recv()
        assert(outcome[1], outcome[2])
    end}, 2)
end
