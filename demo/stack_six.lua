local directory = arg[0]:match("^(.*[/\\])") or ""
local Game = dofile(directory .. "stack_six_game.lua")
local View = dofile(directory .. "stack_six_view.lua")

local usage = [[
Stack Six | Six computer players in a 3×2 ANSI display (minimum 100×50)

Usage: {luthr | lua} demo/stack_six.lua [--seed N] [--pieces N] [--tick-ms N] [--feed DIR]

  --seed N      Reproduce a session's moves and piece sequences
  --pieces N    Stop after N placements on each board (default: play until Ctrl-C)
  --tick-ms N   Set animation tick in milliseconds (default: 25)
  --feed DIR    Read piece batches from a running Stack Six feeder
]]

local options = {seed = os.time(), pieces = math.huge, ["tick-ms"] = 25}
local limits = {seed = math.maxinteger, pieces = 1000000, ["tick-ms"] = 1000}
local i = 1
while i <= #arg do
    if arg[i] == "--help" then
        io.write(usage)
        return
    end
    local name = arg[i]:match("^%-%-(.+)$")
    local argument = arg[i + 1]
    local value = name == "feed" and argument or math.tointeger(argument)
    if name == "feed" and argument and #argument > 0 then
        options.feed = argument
    elseif limits[name] and value and value >= (name == "pieces" and 1 or 0)
            and value <= limits[name] then
        options[name] = value
    else
        io.stderr:write(("stack-six: invalid option or value for %s\n"):format(arg[i]), usage)
        os.exit(2)
    end
    i = i + 2
end

local function play(game, publish, step, limit, next_piece)
    local function wait_frames(count)
        for _ = 1, count do step() end
    end

    local function waiting()
        publish(View.snapshot(game, nil, nil, nil, true))
        step()
    end

    publish(View.snapshot(game))
    wait_frames(math.floor(game:random() * 8))
    while game.moves < limit do
        local piece
        if next_piece then piece = next_piece(waiting)
        else piece = game:draw() end
        if not piece then break end

        local pose = game:spawn(piece)
        if not pose then
            wait_frames(24)
            game:reset()
            pose = assert(game:spawn(piece))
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
    end
end

local function finish(frames, id)
    local panel = frames[id]
    -- Publish completion with an immutable reference to the final panel.
    frames[id] = {rows = panel.rows, moves = panel.moves, lines = panel.lines,
        score = panel.score, resets = panel.resets, done = true}
end

local function start_threaded(game, frames, id, layout, next_piece)
    local ticks, updates = coroutine.channel(1), coroutine.channel(2)
    local ready = false
    coroutine.spawn(function()
        local ok, err = pcall(play, game, function(snapshot) updates:send(snapshot) end, function()
            ready = true
            ticks:recv()
        end, options.pieces, next_piece)
        if not ok then updates:send({error = tostring(err)}) end
        updates:close()
    end)
    coroutine.spawn(function()
        while true do
            local snapshot = updates:recv()
            if not snapshot then break end
            if snapshot.error then
                frames[id] = snapshot
                return
            end
            frames[id] = View.panel(Game, id, snapshot, layout)
        end
        finish(frames, id)
    end)
    return function()
        -- A player requests one tick only after consuming the last.
        if ready then
            ready = false
            ticks:send(true)
        end
    end
end

local function start_cooperative(game, frames, id, layout, next_piece)
    local player = coroutine.create(function()
        play(game, function(snapshot)
            frames[id] = View.panel(Game, id, snapshot, layout)
        end, coroutine.yield, options.pieces, next_piece)
        finish(frames, id)
    end)
    return function()
        local ok, err = coroutine.resume(player)
        if not ok then error(err, 0) end
    end
end

local function pace(delay)
    if delay == 0 then return end
    if type(os.sleep) == "function" then
        os.sleep(delay)
    else
        -- The standard Lua library has a CPU clock and no subsecond sleep.
        local deadline = os.clock() + delay / 1000
        while os.clock() < deadline do end
    end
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
        if columns and columns > 0 and rows > 0 then return columns, rows end
    end
end

local function piece_reader(file, gate)
    local batch, cursor, gated = "", 1, false
    return function(waiting)
        if cursor > #batch then
            if gated then
                waiting()
                local ready <close> = assert(io.open(gate, "w"))
                assert(ready:write("next\n"))
                assert(ready:close())
            end
            local line, err = file:read("l")
            if err then error(err, 0) end
            if not line then return nil end
            local continuation
            batch, continuation = line:match("^(%d+)(%+?)$")
            assert(batch, "invalid piece batch")
            cursor, gated = 1, continuation == "+"
        end
        local piece = tonumber(batch:sub(cursor, cursor))
        assert(Game.pieces[piece], "invalid piece in feed")
        cursor = cursor + 1
        return piece
    end
end

local function run(layout)
    local files <close> = setmetatable({}, {__close = function(open)
        for _, file in ipairs(open) do file:close() end
    end})
    if options.feed then
        for id = 1, 6 do
            files[id] = assert(io.open(options.feed .. "/board-" .. id, "r"))
        end
    end
    local terminal <close> = View.terminal(io.stdout, layout)
    local threaded = type(coroutine.spawn) == "function" and type(coroutine.channel) == "function"
    local start = threaded and start_threaded or start_cooperative
    local mode = threaded and "LUTHR WORKER THREADS" or "LUA COOPERATIVE COROUTINES"
    local frames, advances, previous = {}, {}, {}
    for id = 1, 6 do
        local game = Game.new(options.seed + 104729 * id)
        local next_piece = files[id] and piece_reader(files[id], options.feed .. "/next")
        advances[id] = start(game, frames, id, layout, next_piece)
    end
    while true do
        local done = 0
        for id, advance in ipairs(advances) do
            local panel = frames[id]
            if panel and panel.error then error(panel.error, 0) end
            if panel and panel.done then
                done = done + 1
            else
                advance()
            end
        end
        View.paint(terminal, frames, previous, mode)
        if done == #advances then return frames end
        pace(options["tick-ms"])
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

local frames = run(layout)
for id, panel in ipairs(frames) do
    print(("Board %d  %d drops  %d lines  %d resets  %d pts"):format(
        id, panel.moves, panel.lines, panel.resets, panel.score))
end
