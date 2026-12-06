local directory = arg[0]:match("^(.*[/\\])") or ""
local Game = dofile(directory .. "stack_six_game.lua")
local View = dofile(directory .. "stack_six_view.lua")

local usage = [[
Stack Six | Six computer players in a 3×2 ANSI display (100×50)

Usage: luthr demo/stack_six.lua [--seed N] [--pieces N] [--block-board N] [--tick-ms N]

  --seed N      Reproduce a session's moves and piece sequences
  --pieces N    Stop after N placements on each board (default: play until Ctrl-C)
  --block-board N  Block player N in a three-second shell read after 12 drops
  --tick-ms N   Set animation tick in milliseconds (default: 40)
]]

local options = {seed = os.time(), pieces = math.huge, ["block-board"] = 0, ["tick-ms"] = 40}
local limits = {seed = math.maxinteger, pieces = 1000000, ["block-board"] = 6, ["tick-ms"] = 1000}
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

local function play(game, id, ticks, clock_ready, updates, limit)
    local function step()
        clock_ready[id] = true
        ticks:recv()
    end

    updates:send(View.snapshot(game))
    for _ = 1, math.floor(game:random() * 8) do
        step()
    end
    while game.moves < limit do
        if id == options["block-board"] and game.moves == 12 then
            updates:send(View.snapshot(game, nil, nil, nil, true))
            local pipe <close> = assert(io.popen("sleep 3; printf 'continue\\n'"))
            assert(pipe:read("l") == "continue")
        end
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
            updates:send(View.snapshot(game, piece, move, y))
            step()
            y = math.min(y + (y < 4 and 1 or 2), move.y)
        end
        local cleared = game:lock(piece, move)
        updates:send(View.snapshot(game))
        for _ = 1, cleared > 0 and 4 or 1 do
            step()
        end
    end
    updates:close()
end

local function render(id, updates, frames)
    local panel
    while true do
        local snapshot = updates:recv()
        if not snapshot then
            break
        end
        panel = View.panel(Game, id, snapshot)
        frames[id] = panel
    end
    -- Publish completion with an immutable reference to the final panel.
    frames[id] = {rows = panel.rows, moves = panel.moves, lines = panel.lines,
        score = panel.score, resets = panel.resets, done = true}
end

local function composite(terminal, frames, clocks, clock_ready, delay)
    local shown, previous = {}, {}
    while true do
        local done = 0
        for id, ticks in ipairs(clocks) do
            local panel = frames[id]
            shown[id] = panel
            if panel and panel.done then
                done = done + 1
            elseif clock_ready[id] then
                -- A player requests one tick only after consuming the last.
                clock_ready[id] = false
                ticks:send(true)
            end
        end
        View.paint(terminal, shown, previous)
        if done == #clocks then
            return
        end
        os.sleep(delay)
    end
end

local function run()
    local terminal <close> = View.terminal(io.stdout)
    local frames, clocks, clock_ready = {}, {}, {}
    for id = 1, 6 do
        local ticks, updates = coroutine.channel(1), coroutine.channel(2)
        local game = Game.new(options.seed + 104729 * id)
        clocks[id] = ticks
        coroutine.spawn(play, game, id, ticks, clock_ready, updates, options.pieces)
        coroutine.spawn(render, id, updates, frames)
    end
    composite(terminal, frames, clocks, clock_ready, options["tick-ms"])
    return frames
end

local frames = run()
for id, panel in ipairs(frames) do
    print(("Board %d  %d drops  %d lines  %d resets  %d pts"):format(
        id, panel.moves, panel.lines, panel.resets, panel.score))
end
