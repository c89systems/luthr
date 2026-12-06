local directory = arg[0]:match("^(.*[/\\])") or ""
local Game = dofile(directory .. "stack_six_game.lua")
local View = dofile(directory .. "stack_six_view.lua")

local usage = [[
Stack Six | Four falling-block versus matches (minimum 148×53)

Usage: {luthr | lua} demo/stack_six.lua [--seed N] [--pieces N] [--latency-ms N] [--tick-ms N]

  --seed N        Reproduce the piece bags and player decisions (default: 42)
  --pieces N      End each player's round after N placements (default: 16)
  --latency-ms N  Delay the first reply to match 1 player 1 (default: 6500)
  --tick-ms N     Set animation frame duration (default: 25)
]]

local options = {seed = 42, pieces = 16, ["latency-ms"] = 6500, ["tick-ms"] = 25}
local limits = {seed = {0, 1000000000}, pieces = {1, 99},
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
local layout, min_columns, min_rows = View.layout(Game, columns, rows)
if not layout then
    io.stderr:write(("stack-six: requires at least %d columns and %d rows (detected %dx%d)\n")
        :format(min_columns, min_rows, columns, rows))
    os.exit(2)
end

local loaded, socket = pcall(require, "socket")
if not loaded then
    io.stderr:write("stack-six: install LuaSocket for this interpreter.\n")
    os.exit(2)
end

local function play(game, bag, peer, publish, step)
    local function wait_frames(count)
        for _ = 1, count do step() end
    end

    wait_frames(math.floor(game:random() * 8))
    while game.moves < options.pieces do
        local piece = bag:draw()
        local pose = game:spawn(piece)
        if not pose then
            publish(View.snapshot(game, nil, nil, nil, "TOPPED OUT"))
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

        local attack = cleared
        assert(peer:send(("%d %d\n"):format(game.moves, attack)))
        publish(View.snapshot(game, nil, nil, nil, "NETWORK WAIT"))
        step()
        local incoming = assert(math.tointeger(assert(peer:receive("*l"))), "invalid match reply")
        game.confirmed = game.moves
        game.sent = (game.sent or 0) + attack
        game.received = (game.received or 0) + incoming
        if not game:garbage(incoming) then
            publish(View.snapshot(game, nil, nil, nil, "TOPPED OUT"))
            return
        end
    end
    publish(View.snapshot(game, nil, nil, nil, "FINISHED"))
end

local function start_threaded(game, bag, peer, publish)
    local ticks, updates = coroutine.channel(1), coroutine.channel(2)
    local ready, failure = false, nil
    coroutine.spawn(function()
        local ok, err = pcall(play, game, bag, peer, function(snapshot)
            updates:send(snapshot)
        end, function()
            ready = true
            ticks:recv()
        end)
        if not ok then failure = err end
        updates:close()
    end)
    coroutine.spawn(function()
        while true do
            local snapshot = updates:recv()
            if not snapshot then break end
            publish(snapshot)
        end
    end)
    return function()
        if failure then error(failure, 0) end
        if ready then
            ready = false
            ticks:send(true)
        end
    end
end

local function start_cooperative(game, bag, peer, publish)
    local worker = coroutine.create(play)
    return function()
        local ok, err = coroutine.resume(worker, game, bag, peer, publish, coroutine.yield)
        if not ok then error(err, 0) end
    end
end

local function quote(argument)
    return "'" .. argument:gsub("'", "'\\''") .. "'"
end

local function run()
    local index = -1
    while arg[index - 1] do index = index - 1 end
    local command = ("exec %s %s %d"):format(quote(assert(arg[index])),
        quote(directory .. "stack_six_relay.lua"), options["latency-ms"])
    local relay <close> = assert(io.popen(command))
    local port = assert(math.tointeger(relay:read("l")), "match relay failed to start")
    local peers <close> = setmetatable({}, {__close = function(open)
        for _, peer in ipairs(open) do peer:close() end
    end})
    for id = 1, 8 do
        local peer = assert(socket.tcp())
        peers[id] = peer
        assert(peer:settimeout(1 + options["latency-ms"] / 1000))
        assert(peer:connect("127.0.0.1", port))
        assert(peer:setoption("tcp-nodelay", true))
    end

    local terminal <close> = View.terminal(io.stdout, layout)
    local threaded = type(coroutine.spawn) == "function" and type(coroutine.channel) == "function"
    local start = threaded and start_threaded or start_cooperative
    local mode = threaded and "LUTHR WORKER THREADS" or "LUA COOPERATIVE COROUTINES"
    local frames, advances, previous = {}, {}, {matches = {}}
    for id, peer in ipairs(peers) do
        local match, seat = (id + 1) // 2, 2 - id % 2
        local game = Game.new(options.seed + 104729 * id)
        local bag = Game.new(options.seed + 104729 * match)
        frames[id] = View.panel(Game, seat, View.snapshot(game), layout)
        advances[id] = start(game, bag, peer, function(snapshot)
            frames[id] = View.panel(Game, seat, snapshot, layout)
        end)
    end
    local tick = options["tick-ms"]
    while true do
        local done = 0
        for id, advance in ipairs(advances) do
            if frames[id].done then done = done + 1 else advance() end
        end
        View.paint(terminal, frames, previous, mode)
        if done == #advances then
            if tick > 0 then socket.sleep(math.min(tick * 80, 2000) / 1000) end
            return frames
        end
        if tick > 0 then
            if threaded then os.sleep(tick) else socket.sleep(tick / 1000) end
        end
    end
end

local frames = run()
for match = 1, 4 do
    local left, right = frames[2 * match - 1], frames[2 * match]
    print(("Match %d  P1 %d pts (%d drops, %d sent, %d received)  "
        .. "P2 %d pts (%d drops, %d sent, %d received)  %s"):format(match,
        left.score, left.moves, left.sent, left.received, right.score, right.moves,
        right.sent, right.received, View.result(left, right)))
end
