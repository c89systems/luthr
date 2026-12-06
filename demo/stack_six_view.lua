local View = {}
local ansi = "\27["
local reset = ansi .. "0m"
local border = ansi .. "38;5;244m"
local highlight = ansi .. "1;38;5;159m"
local screen = ansi .. "?1049h" .. ansi .. "?25l" .. ansi .. "2J"
local restore = reset .. ansi .. "?25h" .. ansi .. "?1049l"
local palette = {39, 220, 42, 208, 171, 197, 45, 99}
local grid_columns, grid_rows = 3, 2
local column_gap, row_gap = 2, 1

function View.layout(game, columns, rows)
    local reserved_columns = grid_columns * 2 + (grid_columns - 1) * column_gap
    local reserved_rows = 1 + grid_rows * 2 + (grid_rows - 1) * row_gap
    local columns_per_cell = (columns - reserved_columns) // (game.width * grid_columns)
    local rows_per_cell = (rows - reserved_rows) // (game.height * grid_rows)
    if columns_per_cell < 3 or rows_per_cell < 1 then
        return nil, reserved_columns + 3 * game.width * grid_columns,
            reserved_rows + game.height * grid_rows
    end

    -- Keep cells roughly square in a terminal with narrow characters.
    rows_per_cell = math.min(rows_per_cell, columns_per_cell // 3)
    columns_per_cell = math.min(columns_per_cell, rows_per_cell * 4)
    local blank = string.rep(" ", columns_per_cell)
    local left = (columns_per_cell - 1) // 2
    local marker = string.rep(" ", left) .. "·" .. string.rep(" ", columns_per_cell - 1 - left)
    local styles = {[0] = ansi .. "48;5;234m" .. blank}
    for i, color in ipairs(palette) do
        local background = ansi .. "48;5;" .. color .. "m"
        styles[i] = background .. blank
        styles[i + #palette] = background .. ansi .. "38;5;16m" .. marker
    end
    return {width = game.width * columns_per_cell + 2,
        height = game.height * rows_per_cell + 2, cell_rows = rows_per_cell,
        styles = styles, ghost = ansi .. "38;5;246;48;5;236m" .. marker}
end

function View.snapshot(game, piece, pose, landing, waiting)
    return {moves = game.moves, lines = game.lines, score = game.score,
        resets = game.resets, piece = piece, pose = pose, landing = landing, waiting = waiting,
        colors = table.concat(game.colors)}
end

local function edge(left, title, right, width)
    return border .. left .. "─ " .. highlight .. title .. border .. " "
        .. string.rep("─", width - #title - 5) .. right .. reset
end

local function contains(turn, dx, dy)
    return dx >= 0 and dx < turn.width and dy >= 0 and dy < #turn.rows
        and (turn.rows[dy + 1] & (1 << dx)) ~= 0
end

function View.panel(game, id, snapshot, layout)
    local moves, lines, score, resets = snapshot.moves, snapshot.lines, snapshot.score, snapshot.resets
    local piece, pose, offset = snapshot.piece, snapshot.pose, 1
    local turn = pose and game.pieces[piece][pose.rotation]
    local width, styles = layout.width, layout.styles
    local rows = {edge("┌", ("%02d   %06d PTS   %04d LN"):format(id,
        math.min(score, 999999), math.min(lines, 9999)), "┐", width)}
    for row = 1, game.height do
        local cells = {border .. "│"}
        for col = 1, game.width do
            local color = snapshot.colors:byte(offset) - string.byte("0")
            if turn and contains(turn, col - pose.x, row - pose.y) then
                cells[col + 1] = styles[piece + #palette]
            elseif turn and contains(turn, col - pose.x, row - snapshot.landing) then
                cells[col + 1] = layout.ghost
            else
                cells[col + 1] = styles[color]
            end
            offset = offset + 1
        end
        cells[game.width + 2] = reset .. border .. "│" .. reset
        local rendered = table.concat(cells)
        for _ = 1, layout.cell_rows do
            rows[#rows + 1] = rendered
        end
    end
    local footer = snapshot.waiting and "WAITING FOR PIECES" or
        ("%05d DROPS   %03d RESETS"):format(math.min(moves, 99999), math.min(resets, 999))
    rows[#rows + 1] = edge("└", footer, "┘", width)
    return {rows = rows, moves = moves, lines = lines, score = score, resets = resets}
end

function View.terminal(output, layout)
    return setmetatable({output = output, layout = layout}, {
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

function View.paint(terminal, frames, previous, mode)
    local writes = {}
    if not terminal.entered then
        terminal.entered = true
        writes[1] = screen
    end
    local title = "STACK SIX    /    6 PLAYERS    /    " .. mode
    if title ~= previous.title then
        writes[#writes + 1] = position(1, 1) .. ansi .. "2K" .. highlight .. title .. reset
        previous.title = title
    end
    local layout = terminal.layout
    for id = 1, grid_columns * grid_rows do
        local panel = frames[id]
        local last = previous[id]
        if panel and panel ~= last then
            local column = 1 + ((id - 1) % grid_columns) * (layout.width + column_gap)
            local first = 2 + ((id - 1) // grid_columns) * (layout.height + row_gap)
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
