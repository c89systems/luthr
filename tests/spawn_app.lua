local mode, scratch = arg[1], arg[2]
local spawn, channel = coroutine.spawn, coroutine.channel

local function quote(path)
    return "'" .. path:gsub("'", "'\\''") .. "'"
end

local function channels()
    local tasks = require("luthr.tasks")
    assert(tasks.current().worker == nil)
    local ordinary = coroutine.create(function(input)
        return coroutine.yield(input + 1)
    end)
    assert(coroutine.status(ordinary) == "suspended")
    local ok, value = coroutine.resume(ordinary, 40)
    assert(ok and value == 41)
    ok, value = coroutine.resume(ordinary, 42)
    assert(ok and value == 42 and coroutine.status(ordinary) == "dead")

    -- Check the initial frame on both sides of the base stack capacity.
    -- Keep the arguments live through a collection using only the child.
    local function inspect_args(gate, reply, ...)
        gate:recv()
        reply:send(table.pack(...))
    end
    for _, n in ipairs({0, 1, 17, 18, 36, 37, 38, 256, 4096}) do
        local gate, reply = channel(), channel()
        local args = {}
        for i = 1, n - 1 do args[i] = {i} end
        spawn(inspect_args, gate, reply, table.unpack(args, 1, n))
        args = nil
        collectgarbage("collect")
        gate:send(true)
        local received = reply:recv()
        assert(received.n == n and received[n] == nil)
        for i = 1, n - 1 do assert(received[i][1] == i) end
    end

    assert(not pcall(channel, -1))
    assert(not pcall(channel, 65536))
    local accepted, err = pcall(channel, 32767)
    assert(not accepted and err:find("channel capacity out of range", 1, true))
    assert(channel(32766):close())
    local queue, filled = channel(5), channel()
    accepted, err = pcall(queue.send, queue)
    assert(not accepted and err:find("value expected", 1, true))
    local sixth_sent = false
    spawn(function()
        local stats, here = assert(tasks.snapshot()), tasks.current()
        assert(stats.tasks >= 1 and stats.slots >= 1 and stats.workers >= stats.slots)
        assert(stats.running <= stats.slots and stats.native_active <= stats.native_limit)
        assert(here.worker >= 1 and here.worker <= stats.workers)
        assert(here.cpu == nil or math.type(here.cpu) == "integer" and here.cpu >= 0)
        for i = 1, 5 do queue:send({number = i}) end
        filled:send(true)
        queue:send(nil)
        sixth_sent = true
        queue:close()
    end)
    assert(filled:recv())
    os.sleep(15)
    assert(not sixth_sent)
    for i = 1, 5 do
        local item, received = queue:recv()
        assert(received and item.number == i)
    end
    local item, received = queue:recv()
    assert(item == nil and received)
    item, received = queue:recv()
    assert(item == nil and not received and sixth_sent)
    assert(not pcall(queue.send, queue, 1))
    assert(not pcall(queue.close, queue))

    local output, started = channel(), channel()
    local handed_off = false
    spawn(function(fn, argument)
        spawn(function()
            started:send(true)
            output:send(fn(argument))
            handed_off = true
            output:close()
        end)
    end, function(n) return n + 2 end, 40)
    assert(started:recv())
    os.sleep(15)
    assert(not handed_off)
    assert(output:recv() == 42)
    item, received = output:recv()
    assert(item == nil and not received and handed_off)

    -- With one slot the parent can park before its child runs. A close or
    -- finalizer immediately after a successful send must preserve the pair.
    local checked = channel()
    spawn(function()
        local shared = {}
        local messages = table.pack(nil, false, true, 0, -123, 1.25, print,
                                    shared, "string", function() end)
        for i = 1, messages.n do
            for pass = 1, 2 do
                local pair = channel()
                spawn(function(ch, message, finalize)
                    ch:send(message)
                    if finalize then
                        debug.getmetatable(ch).__gc(ch)
                    else
                        ch:close()
                    end
                end, pair, messages[i], pass == 2)
                local value, ok = pair:recv()
                assert(ok and rawequal(value, messages[i]))
                local eof, more = pair:recv()
                assert(eof == nil and not more)
            end
        end
        checked:send(true)
    end)
    assert(checked:recv())

    -- Concurrent constructors share the channel metatable. Each pair must
    -- retain its own messages and finalizer across a collection.
    local pairs_done = channel(16)
    for worker = 1, 16 do
        spawn(function(id)
            for i = 1, 16 do
                local pair = channel()
                spawn(function(ch, n)
                    ch:send(n)
                    ch:send(nil)
                    ch:close()
                end, pair, id * 100 + i)
                local value, ok = pair:recv()
                assert(ok and value == id * 100 + i)
                if i == 8 then collectgarbage("collect") end
                value, ok = pair:recv()
                assert(ok and value == nil)
                value, ok = pair:recv()
                assert(not ok and value == nil)
            end
            pairs_done:send(id)
        end, worker)
    end
    local completed = {}
    for _ = 1, 16 do
        local id = pairs_done:recv()
        assert(id >= 1 and id <= 16 and not completed[id])
        completed[id] = true
    end

    local closing, ready, outcome = channel(), channel(1), channel(1)
    spawn(function()
        ready:send(true)
        local sent, message = pcall(closing.send, closing, "undelivered")
        outcome:send({sent, message})
    end)
    assert(ready:recv())
    while true do
        local state = tasks.snapshot()
        if state.runnable == 0 and state.running == 0 then break end
        os.sleep(1)
    end
    assert(closing:close())
    local result = outcome:recv()
    assert(not result[1] and result[2]:find("send on closed channel", 1, true))
    item, received = closing:recv()
    assert(item == nil and not received)

    local mailbox = channel(8)
    for i = 1, 160 do
        spawn(function(n) mailbox:send({n, tostring(n)}) end, i)
    end
    local seen = {}
    for _ = 1, 160 do
        local pair = assert(mailbox:recv())
        assert(pair[2] == tostring(pair[1]) and not seen[pair[1]])
        seen[pair[1]] = true
    end
    collectgarbage("collect")
end

local function parked_gc()
    local snapshot = require("luthr.tasks").snapshot
    local count = 256
    for _, collector in ipairs({"incremental", "generational"}) do
        collectgarbage(collector)
        local ready, output = channel(count), channel(count)
        local workers = setmetatable({}, {__mode = "v"})
        local release = {channel(), channel()}
        for i = 1, count do
            spawn(function()
                local payload = {{id = i}, {id = i * 2}}
                ready:send((coroutine.running()))
                local _, open = release[i % 2 + 1]:recv()
                assert(not open and payload[2].id == 2 * payload[1].id)
                output:send(payload[1].id)
            end)
        end
        for i = 1, count do workers[i] = assert(ready:recv()) end
        while true do
            local state = snapshot()
            if state.tasks == count and state.runnable == 0 and state.running == 0 then break end
            os.sleep(1)
        end
        collectgarbage("collect")
        for i = 1, count do assert(type(workers[i]) == "thread") end

        -- Allow one group to finish while another collection keeps the other roots live.
        release[1]:close()
        collectgarbage("collect")
        release[2]:close()
        local seen = {}
        for _ = 1, count do
            local id = output:recv()
            assert(id >= 1 and id <= count and not seen[id])
            seen[id] = true
        end
        while snapshot().tasks ~= 0 do os.sleep(1) end
        collectgarbage("collect")
        collectgarbage("collect")
        assert(next(workers) == nil)
    end
end

local function commands()
    local release = scratch .. ".release"
    os.remove(release)
    local output, started = channel(), channel()
    local command = "printf 'ready\\n'; while [ ! -f " .. quote(release) ..
        " ]; do sleep 0.01; done; (printf 'from a child\\n'); exit 7"
    spawn(function()
        local pipe <close> = assert(io.popen(command))
        assert(pipe:read("l") == "ready")
        started:send(true)
        local text = assert(pipe:read("l"))
        local ok, kind, status = pipe:close()
        output:send({text = text, ok = ok, kind = kind, status = status})
    end)
    assert(started:recv())
    -- This work must complete while the first worker is held in file:read.
    local peer = channel()
    spawn(function()
        local sum = 0
        for i = 1, 100000 do sum = sum + i end
        peer:send(sum)
    end)
    assert(peer:recv() == 5000050000)
    assert(io.open(release, "w")):close()
    local result = assert(output:recv())
    assert(result.text == "from a child" and not result.ok and result.kind == "exit" and result.status == 7)
    os.remove(release)

    spawn(function()
        local ok, kind, status = os.execute("(exit 23) & wait $!")
        output:send({ok, kind, status})
    end)
    result = assert(output:recv())
    assert(result[1] == nil and result[2] == "exit" and result[3] == 23)

    local captured = scratch .. ".captured"
    spawn(function()
        local pipe <close> = assert(io.popen("cat > " .. quote(captured), "w"))
        assert(pipe:write("through stdin"))
        assert(pipe:close())
        output:send(true)
    end)
    assert(output:recv())
    local file <close> = assert(io.open(captured))
    assert(file:read("a") == "through stdin")
    file:close()
    os.remove(captured)

    -- A later managed command must not keep an ordinary writer alive.
    local ordinary <close> = assert(io.popen("cat > /dev/null", "w"))
    spawn(function()
        local peer_pipe <close> = assert(io.popen(command))
        assert(peer_pipe:read("l") == "ready")
        started:send(true)
        assert(peer_pipe:read("l") == "from a child")
        local _, kind, status = peer_pipe:close()
        assert(kind == "exit" and status == 7)
        output:send(true)
    end)
    assert(started:recv())
    assert(ordinary:close())
    assert(io.open(release, "w")):close()
    assert(output:recv())
    os.remove(release)

    local buffered = scratch .. ".buffered"
    local writer <close> = assert(io.open(buffered, "w"))
    assert(writer:setvbuf("full"))
    assert(writer:write("command input"))
    local function read_buffered()
        local reader <close> = assert(io.popen("cat " .. quote(buffered)))
        local contents = assert(reader:read("a"))
        assert(reader:close())
        output:send(contents)
    end
    spawn(read_buffered)
    assert(output:recv() == "")
    assert(writer:flush())
    spawn(read_buffered)
    assert(output:recv() == "command input")
    assert(writer:close())
    os.remove(buffered)

    -- Waiting for an ordinary shell leaves managed command admission open.
    local launch = scratch .. ".launch"
    local replied = scratch .. ".replied"
    os.remove(launch)
    os.remove(replied)
    spawn(function()
        while true do
            local notice = io.open(launch)
            if notice then notice:close(); break end
            os.sleep(1)
        end
        local reader <close> = assert(io.popen("printf reply > " .. quote(replied)))
        assert(reader:close())
        output:send(true)
    end)
    assert(os.execute(": > " .. quote(launch) ..
        "; for tick in 1 2 3 4 5 6 7 8 9 10; do [ -f " .. quote(replied) ..
        " ] && exit 0; sleep 0.1; done; exit 1"))
    assert(output:recv())
    os.remove(launch)
    os.remove(replied)
end

local function worker_growth()
    local tasks = require("luthr.tasks")
    local ready = channel(1)
    spawn(function() ready:send(42) end)
    assert(ready:recv() == 42)
    local initial = assert(tasks.snapshot())
    assert(initial.workers == initial.slots + 1 and initial.native_active == 0)
    local calls = math.min(initial.native_limit, initial.slots + 2)
    assert(calls > 1)
    local release = scratch .. ".workers-release"
    os.remove(release)
    local command = "while [ ! -f " .. quote(release) .. " ]; do sleep 0.02; done; printf 'ready\\n'"
    local finished = channel(calls)
    for _ = 1, calls do
        spawn(function()
            local pipe <close> = assert(io.popen(command))
            assert(pipe:read("l") == "ready")
            assert(pipe:close())
            finished:send(true)
        end)
    end
    local deadline = os.time() + 8
    local busy = tasks.snapshot()
    while busy.native_active < calls do
        assert(os.time() < deadline, "native calls did not occupy their permits")
        os.sleep(1)
        busy = tasks.snapshot()
    end
    assert(busy.workers == initial.slots + calls and busy.workers <= busy.worker_limit)
    spawn(function() ready:send(6 * 7) end)
    assert(ready:recv() == 42 and tasks.snapshot().native_active == calls)
    assert(io.open(release, "w")):close()
    for _ = 1, calls do assert(finished:recv()) end
    assert(tasks.snapshot().workers == busy.workers)
    os.remove(release)

    -- Closing a writer must deliver EOF while a separate command is live.
    spawn(function()
        local pipe <close> = assert(io.popen(command))
        assert(pipe:read("l") == "ready")
        assert(pipe:close())
        finished:send("reader")
    end)
    spawn(function()
        local pipe <close> = assert(io.popen("cat > /dev/null", "w"))
        assert(pipe:write("through stdin"))
        assert(pipe:close())
        finished:send("writer")
    end)
    assert(finished:recv() == "writer")
    assert(io.open(release, "w")):close()
    assert(finished:recv() == "reader")
    os.remove(release)
end

if mode == "channels" then
    channels()
elseif mode == "commands" then
    commands()
elseif mode == "worker_growth" then
    worker_growth()
elseif mode == "parked_gc" then
    parked_gc()
elseif mode == "start" then
    trigger, completed = channel(), channel()
    spawn(function() completed:send(trigger:recv()) end)
elseif mode == "continue" then
    trigger:send(42)
    assert(completed:recv() == 42)
elseif mode == "shutdown" then
    local ready, unread = channel(), channel()
    spawn(function()
        local path = quote(scratch .. ".escaped")
        local child = "(sleep 1; printf escaped > " .. path .. ") & printf 'ready\\n'; wait"
        local pipe <close> = assert(io.popen(child))
        assert(pipe:read("l") == "ready")
        ready:send(true)
        pipe:read("a")
    end)
    assert(ready:recv())
    spawn(function() unread:send(true) end)
    spawn(function() os.sleep(60000) end)
elseif mode == "write_shutdown" then
    local ready, unread = channel(), channel()
    spawn(function()
        local path = quote(scratch .. ".escaped")
        local child = "(sleep 1; printf escaped > " .. path .. ") & wait"
        local pipe <close> = assert(io.popen(child, "w"))
        assert(pipe:setvbuf("full", 8192))
        assert(pipe:write("pending output"))
        ready:send(true)
        unread:recv()
    end)
    assert(ready:recv())
elseif mode == "execute_shutdown" then
    local marker = scratch .. ".running"
    os.remove(marker)
    spawn(function()
        local child = "(sleep 1; printf escaped > " .. quote(scratch .. ".escaped") ..
            ") & printf running > " .. quote(marker) .. "; wait"
        os.execute(child)
    end)
    while true do
        local file = io.open(marker)
        if file then
            file:close()
            break
        end
        os.sleep(1)
    end
    os.remove(marker)
elseif mode == "abandoned_pipe" then
    local pids = channel(1)
    spawn(function()
        local escape = quote(scratch .. ".escaped")
        local pipe = assert(io.popen("(sleep 1; : > " .. escape ..
            ") & printf '%s\\n' \"$$\"; wait"))
        local pid = assert(pipe:read("n"))
        debug.setmetatable(pipe, nil)
        pids:send(pid)
    end)
    local pid = assert(pids:recv())
    local output <close> = assert(io.open(scratch, "w"))
    assert(output:write(pid, "\n"))
    collectgarbage("collect")
    collectgarbage("collect")
elseif mode == "cleanup_with_detached_shell" then
    local tasks = require("luthr.tasks")
    local release = quote(scratch .. ".release")
    local done = channel(1)
    os.remove(scratch .. ".release")
    spawn(function()
        local ok = os.execute("n=0; until [ -f " .. release ..
            " ] || [ \"$n\" -ge 400 ]; do sleep 0.02; n=$((n+1)); done")
        done:send(ok)
    end)
    while tasks.snapshot().native_active == 0 do os.sleep(1) end
    local reason, cleaned = {}, false
    local ok, err = pcall(tasks.run, {function()
        local cleanup <close> = setmetatable({}, {__close = function()
            os.sleep(60000)
            local ran, message = os.execute("exit 0")
            assert(not ran and message ~= "exit" and message ~= "signal")
            cleaned = true
        end})
        error(reason, 0)
    end}, 1)
    assert(not ok and err == reason and cleaned)
    local still_running = tasks.snapshot().native_active
    assert(io.open(scratch .. ".release", "w")):close()
    assert(done:recv())
    os.remove(scratch .. ".release")
    assert(still_running == 1, "cleanup waited for the detached shell")
elseif mode == "cleanup_at_ceiling" or mode == "shell_cleanup_at_ceiling" then
    local tasks = require("luthr.tasks")
    local ready, empty, peer_done = channel(1), channel(), channel(1)
    local reason, peer_closed, failed_closed = {}
    local ok, err = pcall(tasks.run, {
        function()
            local cleanup <close> = setmetatable({}, {__close = function()
                local total = 0
                for i = 1, 10000000 do total = total + i end
                os.sleep(1)
                peer_closed = total > 0
                peer_done:send(true)
            end})
            ready:send(true)
            empty:recv()
        end,
        function()
            local cleanup <close> = setmetatable({}, {__close = function()
                if mode == "shell_cleanup_at_ceiling" then
                    local executed, message, code = os.execute("exec sleep 20")
                    assert(not executed and message ~= "exit" and
                        message ~= "signal" and type(code) == "number")
                else
                    os.sleep(60000)
                end
                failed_closed = peer_done:recv()
            end})
            assert(ready:recv())
            error(reason, 0)
        end,
    }, 1)
    assert(not ok and err == reason and peer_closed and failed_closed)
elseif mode == "failure_stops_submissions" then
    local tasks = require("luthr.tasks")
    local reason, empty = {}, channel()
    local cleanup_started, last_started
    local jobs = {function()
        local cleanup <close> = setmetatable({}, {__close = function()
            cleanup_started = true
            empty:recv()
        end})
        error(reason, 0)
    end}
    for i = 2, 3999 do jobs[i] = function() end end
    jobs[4000] = function() last_started = cleanup_started end
    local ok, err = pcall(tasks.run, jobs, 1)
    assert(not ok and err == reason and cleanup_started and not last_started)
elseif mode == "linger" then
    local release = quote(scratch .. ".release")
    local function command(label)
        return "(n=0; while [ ! -f " .. release ..
            " ] && [ \"$n\" -lt 200 ]; do sleep 0.02; n=$((n+1)); done; [ -f " ..
            release .. " ] && : > " .. quote(scratch .. "." .. label) ..
            ") </dev/null >/dev/null 2>&1 & printf ok; exit 7"
    end
    local done = channel()
    local function execute(label, empty, expected)
        assert(empty == nil and expected == 7)
        local ok, kind, status = os.execute("exec >/dev/null; " .. command(label))
        assert(not ok and kind == "exit" and status == expected)
        done:send(true)
    end
    assert(not pcall(spawn, {linger = 2}, execute))
    assert(not pcall(spawn, {linger = "false"}, execute))
    assert(not pcall(spawn, {linger = true}))
    spawn({linger = true}, execute, "execute", nil, 7)
    assert(done:recv())
    spawn({linger = 1}, function()
        local file <close> = assert(io.popen(command("popen")))
        assert(file:read("a") == "ok")
        local ok, kind, status = file:close()
        assert(not ok and kind == "exit" and status == 7)
        done:send(true)
    end)
    assert(done:recv())
    spawn({linger = false}, execute, "false", nil, 7)
    assert(done:recv())
    spawn({linger = 0}, execute, "zero", nil, 7)
    assert(done:recv())
    local ready = scratch .. ".ready"
    spawn({linger = true}, os.execute, ": > " .. quote(ready) ..
        "; sleep 0.25; : > " .. quote(scratch .. ".waited"))
    while true do
        local file = io.open(ready)
        if file then file:close(); break end
        os.sleep(1)
    end
elseif mode == "command_complete" then
    local done, exit = channel(), channel()
    local marker = quote(scratch .. ".escaped")
    local command = "(sleep 1; printf escaped > " .. marker .. ") </dev/null >/dev/null 2>&1 & exit 7"
    spawn(function()
        local ok, kind, status = os.execute(command)
        assert(not ok and kind == "exit" and status == 7)
        local file <close> = assert(io.popen(command, "w"))
        ok, kind, status = file:close()
        assert(not ok and kind == "exit" and status == 7)
        done:send(true)
        exit:recv()
    end)
    assert(done:recv())
    -- Keep the VM open beyond the descendant's delay.
    os.sleep(1100)
    assert(io.open(scratch .. ".escaped") == nil)
    exit:send(true)
elseif mode == "command_complete_writer" then
    local done = channel(1)
    local marker = quote(scratch .. ".escaped")
    local command = "exec 3<&0; (sleep 1; printf escaped > " .. marker ..
        ") <&3 >/dev/null 2>&1 & exit 7"
    spawn(function()
        local writer <close> = assert(io.popen(command, "w"))
        local wrote = writer:write(("pending input\n"):rep(65536))
        local ok, reason, code = writer:close()
        assert(not ok and type(reason) == "string" and type(code) == "number")
        if wrote and reason == "exit" then assert(code == 7) end
        local draining <close> = assert(io.popen("exec 3<&0; cat <&3 >/dev/null & exit 7", "w"))
        assert(draining:setvbuf("no"))
        os.sleep(100)
        local accepted, message, write_error = draining:write("late input")
        assert(not accepted and type(message) == "string" and type(write_error) == "number")
        ok, reason, code = draining:close()
        assert(not ok and reason == "exit" and code == 7)
        done:send(true)
    end)
    assert(done:recv())
elseif mode == "command_complete_reader" then
    local done = channel(1)
    local marker = quote(scratch .. ".escaped")
    local command = "printf 'shell output\\n'; (sleep 1; : > " .. marker ..
        "; printf 'descendant output\\n') & exit 7"
    spawn(function()
        local stream <close> = assert(io.popen(command))
        assert(stream:read("a") == "shell output\n")
        local ok, kind, status = stream:close()
        assert(not ok and kind == "exit" and status == 7)
        local lines <close> = assert(io.popen(command))
        local next_line = lines:lines()
        assert(next_line() == "shell output" and next_line() == nil)
        ok, kind, status = lines:close()
        assert(not ok and kind == "exit" and status == 7)
        local busy <close> = assert(io.popen("printf 'shell output\\n'; yes buffered & exit 7"))
        os.sleep(100)
        assert(busy:read("l") == "shell output")
        local limit = 2 * 1024 * 1024
        local buffered = busy:read(limit)
        assert(buffered == nil or #buffered < limit)
        assert(busy:read(1) == nil)
        ok, kind, status = busy:close()
        assert(not ok and kind == "exit" and status == 7)
        done:send(true)
    end)
    assert(done:recv())
elseif mode == "cleanup_wait" or mode == "blocked_cleanup_wait" then
    local marker = scratch .. ".closed"
    local ready = channel(1)
    local blocked_cleanup = mode == "blocked_cleanup_wait"
    local empty = channel()
    local cleanup_thread
    spawn(function()
        local cleanup <close> = setmetatable({}, {__close = function()
            local ok, err
            if blocked_cleanup then
                cleanup_thread = coroutine.running()
                ready:send(true)
                ok, err = pcall(empty.recv, empty)
            else
                ok, err = pcall(empty.send, empty, true)
            end
            assert(not ok and err:find("channel wait cancelled", 1, true))
            assert(io.open(marker, "w")):close()
        end})
        if blocked_cleanup then error("start cleanup") end
        ready:send(true)
        os.sleep(60000)
    end)
    assert(ready:recv())
    if blocked_cleanup then
        while true do
            local frame = debug.getinfo(cleanup_thread, 0, "f")
            if frame and frame.func == empty.recv then break end
            os.sleep(1)
        end
    end
elseif mode == "process_exit" then
    spawn(function() os.exit(23, true) end)
    channel():recv()
elseif mode == "main_exit" or mode == "main_close" then
    local ready = channel(1)
    local marker = quote(scratch .. ".escaped")
    main_exit_guard = setmetatable({}, {__gc = function()
        assert(io.open(scratch .. ".closed", "w")):close()
    end})
    spawn(function()
        local reader <close> = assert(io.popen("printf 'ready\\n'; sleep 1; : > " .. marker))
        assert(reader:read("l") == "ready")
        ready:send(true)
        reader:read("a")
    end)
    assert(ready:recv())
    os.exit(23, mode == "main_close")
elseif mode == "group_exit_at_ceiling" then
    local tasks = require("luthr.tasks")
    local ready = channel(1)
    group_exit_guard = setmetatable({}, {__gc = function()
        assert(io.open(scratch .. ".closed", "w")):close()
    end})
    tasks.run({
        function()
            ready:send(true)
            os.execute("sleep 1; : > " .. quote(scratch .. ".escaped"))
        end,
        function()
            assert(ready:recv())
            while tasks.snapshot().native_active == 0 do coroutine.yield() end
            os.exit(23, true)
        end,
    }, 1)
    error("task group returned after os.exit")
elseif mode == "group_exit" or mode == "group_exit_spawned" then
    local tasks = require("luthr.tasks")
    local ready, empty = channel(1), channel()
    local cleanup_thread, cleanup_finished
    group_exit_guard = setmetatable({}, {__gc = function()
        assert(cleanup_finished)
        assert(io.open(scratch .. ".closed", "w")):close()
    end})
    tasks.run({
        function()
            local suspended = coroutine.create(function()
                local cleanup <close> = setmetatable({}, {__close = function()
                    cleanup_thread = coroutine.running()
                    ready:send(true)
                    local ok, err = pcall(empty.recv, empty)
                    assert(not ok and err:find("channel wait cancelled", 1, true))
                    cleanup_finished = true
                end})
                coroutine.yield()
            end)
            assert(coroutine.resume(suspended))
            assert(coroutine.close(suspended))
        end,
        function()
            assert(ready:recv())
            while true do
                local frame = debug.getinfo(cleanup_thread, 0, "f")
                if frame and frame.func == empty.recv then break end
                os.sleep(1)
            end
            if mode == "group_exit_spawned" then
                spawn(os.exit, 23, true)
                empty:recv()
            else
                os.exit(23, true)
            end
        end,
    }, 2)
    error("task group returned after os.exit")
elseif mode == "terminal_stop" then
    local tasks = require("luthr.tasks")
    local function expect_io_error(ok, message, code)
        assert(not ok and type(message) == "string" and
            message ~= "exit" and message ~= "signal" and type(code) == "number")
    end
    tasks.run({function()
        -- SIGTTIN is the stop delivered for a background terminal read.
        expect_io_error(os.execute("kill -TTIN $$; exit 97"))
    end}, 1)
    local done = channel()
    spawn(function()
        local pipe <close> = assert(io.popen("kill -TTIN $$; exit 97"))
        expect_io_error(pipe:read("a"))
        expect_io_error(pipe:close())
        done:send(true)
    end)
    assert(done:recv())
elseif mode == "broken_write_pipe" then
    local ready, flushed, done = channel(1), channel(1), channel(1)
    local marker = scratch .. ".closed-stdin"
    local command = "exec 0<&-; : > " .. quote(marker)
    spawn(function()
        for _, flush in ipairs({"buffer mode", "all streams", "this stream", "close"}) do
            os.remove(marker)
            local file <close> = assert(io.popen(command, "w"))
            assert(file:setvbuf("full"))
            while true do
                local notice = io.open(marker)
                if notice then notice:close(); break end
                os.sleep(1)
            end
            assert(file:write("pending output"))
            if flush == "buffer mode" then
                -- Some libc implementations flush on a mode change.
                file:setvbuf("no")
            elseif flush == "all streams" then
                ready:send(true)
                assert(flushed:recv())
            elseif flush == "this stream" then
                local ok, message, code = file:flush()
                assert(not ok and type(message) == "string" and type(code) == "number")
            end
            local ok, message, code = file:close()
            if flush == "close" then
                assert(not ok and type(message) == "string" and type(code) == "number")
            end
        end
        os.remove(marker)
        done:send(true)
    end)
    assert(ready:recv())
    local reader <close> = assert(io.popen("printf ordinary"))
    assert(reader:read("a") == "ordinary" and reader:close())
    flushed:send(true)
    assert(done:recv())
elseif mode == "auto_reap" then
    local marker = scratch .. ".launched"
    os.remove(marker)
    local command = ": > " .. quote(marker)
    local result = channel(1)
    spawn(function()
        local executed, execute_error, execute_errno = os.execute(command)
        local pipe <close>, pipe_error, pipe_errno = io.popen(command)
        result:send({executed == nil and pipe == nil,
            type(execute_error) == "string" and type(pipe_error) == "string",
            execute_errno, pipe_errno})
    end)
    local outcome = assert(result:recv())
    assert(outcome[1] and outcome[2] and type(outcome[3]) == "number" and
        outcome[3] == outcome[4])
    assert(io.open(marker) == nil)
elseif mode == "interrupt_group" or mode == "interrupt_command" then
    local tasks = require("luthr.tasks")
    for round = 1, mode == "interrupt_group" and 2 or 1 do
        local ready = scratch .. (round == 1 and ".ready" or ".ready2")
        local closed = false
        local ok, err = pcall(tasks.run, {function()
            local cleanup <close> = setmetatable({}, {__close = function()
                closed = true
            end})
            if mode == "interrupt_command" then
                os.execute(": > " .. quote(ready) .. "; exec sleep 6")
            else
                assert(io.open(ready, "w")):close()
                os.sleep(60000)
            end
        end}, 1)
        assert(not ok and err:find("interrupted!", 1, true) and closed)
    end
    local completed = false
    tasks.run({function() completed = true end}, 1)
    assert(completed)
    print("next group completed")
elseif mode == "interrupt_pending" then
    local tasks = require("luthr.tasks")
    tasks.run({function()
        local cleanup <close> = setmetatable({}, {__close = function()
            assert(io.open(scratch .. ".ready2", "w")):close()
            while true do end
        end})
        assert(io.open(scratch .. ".ready", "w")):close()
        os.sleep(60000)
    end}, 1)
elseif mode == "system_signals" then
    assert(os.execute(": > " .. quote(scratch) .. "; sleep 0.2"))
elseif mode == "pipe_tmpdir" then
    local result = channel(1)
    spawn(function()
        local ok, err = pcall(function()
            local pipe, message = io.popen("printf ok")
            if scratch == "allowed" then
                assert(pipe, message)
                assert(pipe:read("a") == "ok" and pipe:close())
            else
                assert(pipe == nil and type(message) == "string")
            end
        end)
        result:send({ok, err})
    end)
    local outcome = result:recv()
    assert(outcome[1], outcome[2])
elseif mode == "pipe_umask" then
    local result = channel(1)
    spawn(function()
        local ok, err = pcall(function()
            local input <close> = assert(io.popen("printf ok"))
            assert(input:read("a") == "ok" and input:close())
            local output <close> = assert(io.popen("cat >/dev/null", "w"))
            assert(output:write("ok") and output:close())
        end)
        result:send({ok, err})
    end)
    local outcome = assert(result:recv())
    assert(outcome[1], outcome[2])
elseif mode:match("^interrupt_") then
    local main = coroutine.running()
    local mailbox = channel(mode == "interrupt_send" and 1 or 0)
    if mode == "interrupt_send" then mailbox:send("full") end
    local waiting = mode == "interrupt_sleep" and os.sleep or
        (mode == "interrupt_recv" and mailbox.recv or mailbox.send)
    local cleanup <close> = setmetatable({}, {__close = function()
        io.stderr:write("closed after interrupt\n")
    end})
    spawn(function()
        while true do
            local frame = debug.getinfo(main, 0, "f")
            if frame and frame.func == waiting then break end
            os.sleep(1)
        end
        assert(io.open(scratch .. ".ready", "w")):close()
    end)
    if waiting == os.sleep then waiting(60000) else waiting(mailbox, "message") end
else
    error("unknown spawn application mode: " .. tostring(mode))
end
