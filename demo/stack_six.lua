local directory = arg[0]:match("^(.*[/\\])") or ""
local Game = dofile(directory .. "stack_six_game.lua")
local View = dofile(directory .. "stack_six_view.lua")

local usage = [[
Stack Six | Six computer players in a 3×2 ANSI display (minimum 100×50)

Usage: {luthr | lua} demo/stack_six.lua [--seed N] [--pieces N] [--tick-ms N]

  --seed N      Reproduce a session's moves and piece sequences
  --pieces N    Stop after N placements on each board (default: play until Ctrl-C)
  --tick-ms N   Set animation tick in milliseconds (default: 40)
]]

local options = {seed = os.time(), pieces = math.huge, ["tick-ms"] = 40}
local limits = {seed = math.maxinteger, pieces = 1000000, ["tick-ms"] = 1000}
local i = 1
while i <= #arg do
    if arg[i] == "--help" then
        io.write(usage)
        return
    end
    local name = arg[i]:match("^%-%-(.+)$")
    local value = math.tointeger(arg[i + 1])
    if not limits[name] or not value or value < (name == "pieces" and 1 or 0)
            or value > limits[name] then
        io.stderr:write(("stack-six: invalid option or value for %s\n"):format(arg[i]), usage)
        os.exit(2)
    end
    options[name] = value
    i = i + 2
end

local function play(game, publish, step, limit)
    publish(View.snapshot(game))
    for _ = 1, math.floor(game:random() * 8) do
        step()
    end
    while game.moves < limit do
        local piece = game:draw()
        local move = game:choose(piece)
        if not move then
            for _ = 1, 8 do
                step()
            end
            game:reset()
            move = assert(game:choose(piece))
        end
        local y = 1
        while y < move.y do
            publish(View.snapshot(game, piece, move, y))
            step()
            y = math.min(y + (y < 4 and 1 or 2), move.y)
        end
        local cleared = game:lock(piece, move)
        publish(View.snapshot(game))
        for _ = 1, cleared > 0 and 4 or 1 do
            step()
        end
    end
end

local function finish(frames, id)
    local panel = frames[id]
    -- Publish completion with an immutable reference to the final panel.
    frames[id] = {rows = panel.rows, moves = panel.moves, lines = panel.lines,
        score = panel.score, resets = panel.resets, done = true}
end

local function start_threaded(game, frames, id, layout)
    local ticks, updates = coroutine.channel(1), coroutine.channel(2)
    local ready = false
    coroutine.spawn(function()
        play(game, function(snapshot) updates:send(snapshot) end, function()
            ready = true
            ticks:recv()
        end, options.pieces)
        updates:close()
    end)
    coroutine.spawn(function()
        while true do
            local snapshot = updates:recv()
            if not snapshot then break end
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

local function start_cooperative(game, frames, id, layout)
    local player = coroutine.create(function()
        play(game, function(snapshot)
            frames[id] = View.panel(Game, id, snapshot, layout)
        end, coroutine.yield, options.pieces)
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

local function run(layout)
    local terminal <close> = View.terminal(io.stdout, layout)
    local threaded = type(coroutine.spawn) == "function" and type(coroutine.channel) == "function"
    local start = threaded and start_threaded or start_cooperative
    local mode = threaded and "LUTHR WORKER THREADS" or "LUA COOPERATIVE COROUTINES"
    local frames, advances, previous = {}, {}, {}
    for id = 1, 6 do
        local game = Game.new(options.seed + 104729 * id)
        advances[id] = start(game, frames, id, layout)
    end
    while true do
        local done = 0
        for id, advance in ipairs(advances) do
            local panel = frames[id]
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
