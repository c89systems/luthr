local tasks = require("luthr.tasks")
local directory = arg[0]:match("^(.*[/\\])") or ""
local Game = dofile(directory .. "stack_six_game.lua")
local View = dofile(directory .. "stack_six_view.lua")

local usage = [[
Stack Six | Six computer players in a 3×2 ANSI display (100×50)

Usage: luthr demo/stack_six.lua [--seed N] [--pieces N] [--workers N] [--tick-ms N]

  --seed N      Reproduce a session's moves and piece sequences
  --pieces N    Stop after N placements on each board (default: play until Ctrl-C)
  --workers N   Set Luthr worker slots (default: detected CPU capacity)
  --tick-ms N   Set animation tick in milliseconds (default: 40)
]]

local options = {seed = os.time(), pieces = math.huge, workers = 0, ["tick-ms"] = 40}
local limits = {seed = math.maxinteger, pieces = 1000000, workers = 64, ["tick-ms"] = 1000}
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

local function play(game, ticks, updates, limit)
    local peak = 0
    updates:send(View.snapshot(game, peak))
    for _ = 1, math.floor(game:random() * 8) do
        ticks:recv()
    end
    while game.moves < limit do
        local piece = game:draw()
        local move = game:choose(piece)
        local _, active = tasks.workers()
        peak = math.max(peak, active)
        if not move then
            for _ = 1, 8 do
                ticks:recv()
            end
            game:reset()
            move = assert(game:choose(piece))
        end
        local y = 1
        while y < move.y do
            updates:send(View.snapshot(game, peak, piece, move, y))
            ticks:recv()
            y = math.min(y + (y < 4 and 1 or 2), move.y)
        end
        local cleared = game:lock(piece, move)
        updates:send(View.snapshot(game, peak))
        for _ = 1, cleared > 0 and 4 or 1 do
            ticks:recv()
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
        score = panel.score, resets = panel.resets, peak = panel.peak, done = true}
end

local function composite(terminal, frames, clocks, delay)
    local shown, previous, peak = {}, {}, 0
    while true do
        local done = 0
        local slots, active = tasks.workers()
        peak = math.max(peak, active)
        for id, ticks in ipairs(clocks) do
            local panel = frames[id]
            shown[id] = panel
            if panel then
                peak = math.max(peak, panel.peak)
            end
            if panel and panel.done then
                done = done + 1
            elseif ticks:stats().buffered_bytes == 0 then
                -- Each clock has one sender. A slow board can skip ticks.
                ticks:send(".")
            end
        end
        View.paint(terminal, shown, previous, slots, peak)
        if done == #clocks then
            return
        end
        if delay == 0 then
            coroutine.yield()
        else
            tasks.sleep(delay)
        end
    end
end

local function run()
    local terminal <close> = View.terminal(io.stdout)
    local jobs, frames, clocks = {}, {}, {}
    for id = 1, 6 do
        local ticks, updates = tasks.pipe(), tasks.pipe(2)
        local game = Game.new(options.seed + 104729 * id)
        clocks[id] = ticks
        jobs[#jobs + 1] = function() play(game, ticks, updates, options.pieces) end
        jobs[#jobs + 1] = function() render(id, updates, frames) end
    end
    jobs[#jobs + 1] = function() composite(terminal, frames, clocks, options["tick-ms"]) end
    tasks.run(jobs, options.workers)
    return frames
end

local frames = run()
for id, panel in ipairs(frames) do
    print(("Board %d  %d drops  %d lines  %d resets  %d pts"):format(
        id, panel.moves, panel.lines, panel.resets, panel.score))
end
