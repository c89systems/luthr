local directory = arg[0]:match("^(.*[/\\])") or ""
local Game = dofile(directory .. "stack_six_game.lua")
local View = dofile(directory .. "stack_six_view.lua")

local usage = [[
Stack Six | Four falling-block versus matches (146×54 or 148×49 minimum)
Stats appear below the boards at 146×54 or alongside them at 172×49.

Usage: {luthr | lua} demo/stack_six/stack_six.lua [--seed N] [--latency-ms N] [--tick-ms N]

  --seed N        Seed piece bags, player decisions, and stall targets (default: 42)
  --latency-ms N  Set the maximum random stall duration (default: 10000, 0 disables)
  --tick-ms N     Set animation frame duration (default: 25)
]]

local options = {seed = 42, ["latency-ms"] = 10000, ["tick-ms"] = 25}
local limits = {seed = {0, 1000000000},
    ["latency-ms"] = {0, 10000}, ["tick-ms"] = {0, 1000}}
for i = 1, #arg, 2 do
    if arg[i] == "--help" then io.write(usage); return end
    local name = arg[i]:match("^%-%-(.+)$")
    local range, value = limits[name], math.tointeger(arg[i + 1])
    if not range or not value or value < range[1] or value > range[2] then
        io.stderr:write(("stack-six: invalid option or value for %s\n"):format(arg[i]), usage)
        os.exit(2)
    end
    options[name] = value
end

local function viewport()
    local columns = math.tointeger(os.getenv("COLUMNS"))
    local rows = math.tointeger(os.getenv("LINES"))
    if columns and columns > 0 and rows and rows > 0 then return columns, rows end
    local ok, pipe = pcall(io.popen, "stty size 2>/dev/null </dev/tty")
    if not ok or not pipe then return end
    local tty <close> = pipe
    local size = tty:read("l")
    if size then
        local height, width = size:match("^%s*(%d+)%s+(%d+)%s*$")
        columns, rows = tonumber(width), tonumber(height)
        if columns and rows and columns > 0 and rows > 0 then return columns, rows end
    end
end

local columns, rows = viewport()
if not columns then
    io.stderr:write("stack-six: cannot determine the terminal size. Set COLUMNS and LINES.\n")
    os.exit(2)
end
local layout, min_columns, min_rows, narrow_columns, tall_rows = View.layout(Game, columns, rows)
if not layout then
    io.stderr:write(("stack-six: requires at least %d columns and %d rows or %d columns and %d rows (detected %dx%d)\n")
        :format(min_columns, min_rows, narrow_columns, tall_rows, columns, rows))
    os.exit(2)
end

local loaded, socket = pcall(require, "socket")
if not loaded then
    io.stderr:write("stack-six: install LuaSocket for this interpreter.\n")
    os.exit(2)
end

local function play(game, bag, peer, publish, step, cooperative)
    local function wait_frames(count)
        for _ = 1, count do step() end
    end
    local function top_out(round)
        local snapshot = View.snapshot(game)
        snapshot.top_out = round
        publish(snapshot)
    end

    wait_frames(math.floor(game:random() * 8))
    while true do
        local piece = bag:draw()
        local pose = game:spawn(piece)
        if not pose then
            top_out(game.moves + 1)
            return
        end
        local function animate()
            publish(View.snapshot(game, piece, pose, game:landing(piece, pose)))
            wait_frames(5)
        end

        -- Think for 625–875 ms at the default frame rate while gravity runs.
        for _ = 1, 5 + math.floor(game:random() * 3) do
            if pose.grounded >= Game.lock_steps then break end
            animate()
            pose = game:advance(piece, pose)
        end
        if pose.grounded < Game.lock_steps then
            local move = game:choose(piece, pose)
            local action = 1
            while pose.grounded < Game.lock_steps do
                animate()
                pose = assert(game:advance(piece, pose, move.actions[action]))
                action = action + 1
            end
        end
        local cleared = game:lock(piece, pose)
        publish(View.snapshot(game))
        wait_frames(cleared > 0 and 10 or 4)

        assert(peer:send(("%d\n"):format(cleared)))
        local pending = View.snapshot(game)
        pending.waiting_since = socket.gettime()
        publish(pending)
        local reply = assert(peer:receive("*l"))
        if reply == "LAG" then
            local delayed = View.snapshot(game)
            delayed.waiting_since, delayed.lag = pending.waiting_since, true
            publish(delayed)
            if cooperative then step() end
            reply = assert(peer:receive("*l"))
        end
        local incoming = assert(math.tointeger(reply), "invalid match reply")
        game.sent = (game.sent or 0) + cleared
        game.received = (game.received or 0) + incoming
        if not game:garbage(incoming) then
            top_out(game.moves)
            return
        end
        game.survived = game.moves
        publish(View.snapshot(game))
        step()
    end
end

local function start_threaded(game, bag, peer, publish, diagnostics)
    local ticks, updates = coroutine.channel(1), coroutine.channel(2)
    local stopped = {}
    local ready, failure = false, nil
    coroutine.spawn(function()
        local ok, err = pcall(play, game, bag, peer, function(snapshot)
            if diagnostics then snapshot.placement = diagnostics.current() end
            updates:send(snapshot)
        end, function()
            ready = true
            local _, open = ticks:recv()
            if not open then error(stopped, 0) end
        end)
        peer:close()
        if not ok and err ~= stopped then failure = err end
        updates:close()
    end)
    coroutine.spawn(function()
        while true do
            local snapshot = updates:recv()
            if not snapshot then break end
            publish(snapshot)
        end
    end)
    local function advance()
        if failure then error(failure, 0) end
        if ready then
            ready = false
            ticks:send(true)
        end
    end
    return {advance = advance, stop = function() ticks:close() end}
end

local function start_cooperative(game, bag, peer, publish)
    local worker = coroutine.create(play)
    local function advance()
        local ok, err = coroutine.resume(worker, game, bag, peer, publish, coroutine.yield, true)
        if not ok then error(err, 0) end
        if coroutine.status(worker) == "dead" then peer:close() end
    end
    local function stop()
        coroutine.close(worker)
        peer:close()
    end
    return {advance = advance, stop = stop}
end

local function quote(argument)
    return "'" .. argument:gsub("'", "'\\''") .. "'"
end

local function stop(player)
    if player.stop then
        player.stop()
        player.stop = nil
    end
end

local function run()
    local index = -1
    while arg[index - 1] do index = index - 1 end
    local command = ("exec %s %s %d %d"):format(quote(assert(arg[index])),
        quote(directory .. "stack_six_relay.lua"), options["latency-ms"], options.seed)
    local relay <close> = assert(io.popen(command))
    local port = assert(math.tointeger(relay:read("l")), "match relay failed to start")
    local peers <close> = setmetatable({}, {__close = function(open)
        for _, peer in pairs(open) do peer:close() end
    end})
    for id = 1, 8 do
        local peer = assert(socket.tcp())
        peers[id] = peer
        assert(peer:settimeout(1 + options["latency-ms"] / 1000))
        assert(peer:connect("127.0.0.1", port))
        assert(peer:setoption("tcp-nodelay", true))
    end

    local players <close> = setmetatable({}, {__close = function(open)
        for _, player in ipairs(open) do stop(player) end
    end})
    local terminal <close> = View.terminal(io.stdout, layout, Game)
    local threaded = type(coroutine.spawn) == "function" and type(coroutine.channel) == "function"
    local diagnostics
    local show_stats = layout.sidebar_width or layout.footer_row
    if show_stats and threaded then
        local loaded, tasks = pcall(require, "luthr.tasks")
        if loaded and tasks.snapshot and tasks.current then diagnostics = tasks end
    end
    local start = threaded and start_threaded or start_cooperative
    local mode = threaded and "LUTHR WORKER THREADS" or "LUA COOPERATIVE COROUTINES"
    local frames, visible, previous = {}, {}, {matches = {}}
    local display = {mode = mode, threaded = threaded, latency = options["latency-ms"],
        winners = {}, completed = 0}
    for id = 1, 8 do
        local match = (id + 1) // 2
        local game = Game.new(options.seed + 104729 * id)
        local bag = Game.new(options.seed + 104729 * match)
        frames[id] = View.snapshot(game)
        players[id] = start(game, bag, peers[id], function(snapshot)
            if not display.winners[match] then frames[id] = snapshot end
        end, diagnostics)
        peers[id] = nil
    end
    local tick = options["tick-ms"]
    local ticks, next_sample = 0, 0
    while true do
        for match = 1, 4 do
            if not display.winners[match] then
                local left = 2 * match - 1
                visible[left], visible[left + 1] = frames[left], frames[left + 1]
                local winner = Game.winner(visible[left], visible[left + 1])
                if winner then
                    display.winners[match] = winner
                    display.completed = display.completed + 1
                    stop(players[left])
                    stop(players[left + 1])
                end
            end
        end
        display.now = socket.gettime()
        ticks = ticks + 1
        if show_stats and display.now >= next_sample then
            display.heartbeat = ticks
            if diagnostics then display.scheduler = diagnostics.snapshot() end
            next_sample = display.now + 0.15
        end
        View.paint(terminal, visible, previous, display)
        for id, player in ipairs(players) do
            if not display.winners[(id + 1) // 2] and not visible[id].top_out then
                player.advance()
            end
        end
        local delay = display.completed == 4 and 100 or tick
        if delay > 0 then
            if threaded then os.sleep(delay) else socket.sleep(delay / 1000) end
        end
    end
end

run()
