local View = {}
local format = "<I4I4I4I4BBBBBB"
local ansi = "\27["
local reset = ansi .. "0m"
local border = ansi .. "38;5;244m"
local highlight = ansi .. "1;38;5;159m"
local screen = ansi .. "?1049h" .. ansi .. "?25l" .. ansi .. "2J"
local restore = reset .. ansi .. "?25h" .. ansi .. "?1049l"
local palette = {39, 220, 42, 208, 171, 197, 45, 99}
local styles = {[0] = ansi .. "48;5;234m   "}
local ghost = ansi .. "38;5;246;48;5;236m · "
for i, color in ipairs(palette) do
    local background = ansi .. "48;5;" .. color .. "m"
    styles[i] = background .. "   "
    styles[i + #palette] = background .. ansi .. "38;5;16m · "
end

function View.snapshot(game, peak, piece, move, y)
    return string.pack(format, game.moves, game.lines, game.score, game.resets,
        peak, piece or 0, move and move.rotation or 0, move and move.x or 0,
        y or 0, move and move.y or 0) .. table.concat(game.colors)
end

local function edge(left, title, right, width)
    return border .. left .. "─ " .. highlight .. title .. border .. " "
        .. string.rep("─", width - #title - 5) .. right .. reset
end

local function contains(turn, dx, dy)
    return dx >= 0 and dx < turn.width and dy >= 0 and dy < #turn.rows
        and (turn.rows[dy + 1] & (1 << dx)) ~= 0
end

function View.panel(game, id, snapshot)
    local moves, lines, score, resets, peak, piece, rotation, x, y, landing, offset =
        string.unpack(format, snapshot)
    local turn = piece > 0 and game.pieces[piece][rotation]
    local width = game.width * 3 + 2
    local rows = {edge("┌", ("%02d   %06d PTS   %04d LN"):format(id,
        math.min(score, 999999), math.min(lines, 9999)), "┐", width)}
    for row = 1, game.height do
        local cells = {border .. "│"}
        for col = 1, game.width do
            local color = snapshot:byte(offset) - string.byte("0")
            if turn and contains(turn, col - x, row - y) then
                cells[col + 1] = styles[piece + #palette]
            elseif turn and contains(turn, col - x, row - landing) then
                cells[col + 1] = ghost
            else
                cells[col + 1] = styles[color]
            end
            offset = offset + 1
        end
        cells[game.width + 2] = reset .. border .. "│" .. reset
        rows[row + 1] = table.concat(cells)
    end
    rows[game.height + 2] = edge("└", ("%05d DROPS   %03d RESETS"):format(
        math.min(moves, 99999), math.min(resets, 999)), "┘", width)
    return {rows = rows, moves = moves, lines = lines, score = score, resets = resets, peak = peak}
end

function View.terminal(output)
    return setmetatable({output = output}, {
        __close = function(self)
            if self.entered then
                self.output:write(restore)
                self.output:flush()
            end
        end,
    })
end

local function position(row, column)
    return ansi .. row .. ";" .. column .. "H"
end

function View.paint(terminal, frames, previous, workers, peak)
    local writes = {}
    if not terminal.entered then
        terminal.entered = true
        writes[1] = screen
    end
    local title = ("STACK SIX    /    13 LUA TASKS    /    %d WORKER SLOT%s    /    %d PEAK ACTIVE")
        :format(workers, workers == 1 and "" or "S", peak)
    if title ~= previous.title then
        writes[#writes + 1] = position(1, 1) .. ansi .. "2K" .. highlight .. title .. reset
        previous.title = title
    end
    for id = 1, 6 do
        local panel = frames[id]
        local last = previous[id]
        if panel and panel ~= last then
            local column = 1 + ((id - 1) % 3) * 34
            local first = 2 + ((id - 1) // 3) * 25
            for i, row in ipairs(panel.rows) do
                if last == nil or row ~= last.rows[i] then
                    writes[#writes + 1] = position(first + i - 1, column) .. row
                end
            end
            previous[id] = panel
        end
    end
    if #writes > 0 then
        assert(terminal.output:write(table.concat(writes)))
        assert(terminal.output:flush())
    end
end

return View
