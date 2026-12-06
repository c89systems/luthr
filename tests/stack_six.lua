local demo = assert(arg[1])
local Game = dofile(demo .. "/stack_six_game.lua")
local View = dofile(demo .. "/stack_six_view.lua")

local function occupied(row)
    local _, count = row:gsub("[1-8]", "")
    return count
end

local function board_count(game)
    local count = 0
    for y, row in ipairs(game.colors) do
        assert(#row == Game.width and occupied(row) < Game.width)
        local mask = 0
        for x = 1, Game.width do
            if row:sub(x, x) ~= "0" then
                mask = mask | (1 << (x - 1))
            end
        end
        assert(game.board[y] == mask)
        count = count + occupied(row)
    end
    return count
end

local function footprint(piece, move)
    local turn = Game.pieces[piece][move.rotation]
    local cells = {}
    for dy, mask in ipairs(turn.rows) do
        for dx = 0, turn.width - 1 do
            if mask & (1 << dx) ~= 0 then
                cells[#cells + 1] = {move.x + dx, dy - 1}
            end
        end
    end
    return cells
end

local function fits(game, cells, top)
    for _, cell in ipairs(cells) do
        local x, y = cell[1], top + cell[2]
        if x < 1 or x > Game.width or y > Game.height or game.colors[y]:sub(x, x) ~= "0" then
            return false
        end
    end
    return true
end

local bag = Game.new(42)
local twin = Game.new(42)
for _ = 1, 8 do
    local seen = {}
    for _ = 1, #Game.pieces do
        local piece = bag:draw()
        assert(piece == twin:draw() and not seen[piece])
        seen[piece] = true
    end
end

local game = Game.new(1)
local bottom = Game.height
for y = bottom - 1, bottom do
    game.board[y], game.colors[y] = 0x3fc, "0011111111"
end
game.board[bottom - 2], game.colors[bottom - 2] = 4, "0030000000"
assert(game:lock(2, {rotation = 1, x = 1, y = bottom - 1}) == 2)
assert(game.colors[bottom] == "0030000000" and board_count(game) == 1)
assert(game.moves == 1 and game.lines == 2 and game.score == 401)
for y = 1, 3 do
    game.board[y], game.colors[y] = 0x3ff, "2222222222"
end
assert(not game:choose(1))
game:reset()
assert(game.resets == 1 and game.moves == 1 and board_count(game) == 0)

local choices = {}
for seed = 1, 8 do
    game = Game.new(seed * 12345)
    local first = game:choose(2)
    choices[first.x] = true
    game = Game.new(seed * 12345)
    for _ = 1, 400 do
        local piece = game:draw()
        local move = game:choose(piece)
        if not move then
            game:reset()
            move = assert(game:choose(piece))
        end
        local cells = footprint(piece, move)
        for y = 1, move.y do
            assert(fits(game, cells, y), "placement intersects a settled block")
        end
        assert(not fits(game, cells, move.y + 1), "placement floats")
        local before = board_count(game)
        local lines = game:lock(piece, move)
        assert(board_count(game) == before + #cells - Game.width * lines)
    end
    assert(game.moves == 400 and game.lines >= 80, "too few lines cleared")
    assert(game.resets >= 1 and game.resets <= 5, "undesirable top-out frequency")
end
local first_choice = next(choices)
assert(next(choices, first_choice), "placement sampling always chose the same column")

local function visible(row)
    return (row:gsub("\27%[[0-9;]*m", ""))
end
game = Game.new(3)
local move = assert(game:choose(5))
local snapshot = View.snapshot(game, 5, move, 1)
assert(#snapshot.colors == Game.width * Game.height)
local too_small, min_columns, min_rows = View.layout(Game, 99, 50)
assert(not too_small and min_columns == 100 and min_rows == 50)
assert(not View.layout(Game, 100, 49))
local layout = assert(View.layout(Game, 100, 50))
local panel = View.panel(Game, 1, snapshot, layout)
assert(#panel.rows == 24)
assert(visible(table.concat(panel.rows)):find("·", 1, true))
for _, row in ipairs(panel.rows) do
    assert(utf8.len(visible(row)) == 32)
end
local wide = assert(View.layout(Game, 213, 59))
local tall = assert(View.layout(Game, 213, 100))
assert(wide.width == 42 and wide.height == 24)
assert(tall.width == 62 and tall.height == 46)
local tall_panel = View.panel(Game, 1, snapshot, tall)
assert(#tall_panel.rows == tall.height)
assert(utf8.len(visible(tall_panel.rows[2])) == tall.width)
assert(tall_panel.rows[2] == tall_panel.rows[3])

local writes = {}
local output = {
    write = function(_, bytes) writes[#writes + 1] = bytes; return true end,
    flush = function() return true end,
}
do
    local screen <close> = View.terminal(output, layout)
    local frames = {panel, panel, panel, panel, panel, panel}
    local previous = {}
    View.paint(screen, frames, previous, "LUA COOPERATIVE COROUTINES")
    assert(#writes == 1)
    for _, position in ipairs({"2;1", "2;35", "2;69", "27;1", "27;35", "27;69", "50;69"}) do
        assert(writes[1]:find("\27[" .. position .. "H", 1, true))
    end
    View.paint(screen, frames, previous, "LUA COOPERATIVE COROUTINES")
    assert(#writes == 1, "unchanged panels were repainted")
end
assert(writes[1]:find("\27[?1049h", 1, true))
assert(writes[2]:find("\27[?1049l", 1, true))
