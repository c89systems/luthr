local View = {}
local ansi = "\27["
local reset = ansi .. "0m"
local border = ansi .. "38;5;244m"
local highlight = ansi .. "1;38;5;159m"
local screen = ansi .. "?1049h" .. ansi .. "?25l" .. ansi .. "2J"
local restore = reset .. ansi .. "?25h" .. ansi .. "?1049l"
local palette = {39, 220, 42, 208, 171, 197, 45, 99, 240}
local pair_gap, match_gap, row_gap = 6, 8, 2

function View.layout(game, columns, rows)
    local reserved_columns = 8 + 2 * pair_gap + match_gap
    local reserved_rows = 7 + row_gap
    local columns_per_cell = (columns - reserved_columns) // (game.width * 4)
    local rows_per_cell = (rows - reserved_rows) // (game.height * 2)
    if columns_per_cell < 3 or rows_per_cell < 1 then
        return nil, reserved_columns + 12 * game.width, reserved_rows + 2 * game.height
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
    local width = game.width * columns_per_cell + 2
    return {width = width, match_width = 2 * width + pair_gap,
        height = game.height * rows_per_cell + 2, cell_rows = rows_per_cell,
        styles = styles, ghost = ansi .. "38;5;246;48;5;236m" .. marker}
end

function View.snapshot(game, piece, pose, landing, status)
    return {moves = game.moves, lines = game.lines, score = game.score,
        confirmed = game.confirmed or 0, sent = game.sent or 0, received = game.received or 0,
        piece = piece, pose = pose, landing = landing, status = status,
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
    local moves, lines, score = snapshot.moves, snapshot.lines, snapshot.score
    local piece, pose, offset = snapshot.piece, snapshot.pose, 1
    local turn = pose and game.pieces[piece][pose.rotation]
    local width, styles = layout.width, layout.styles
    local rows = {edge("┌", ("P%d   %06d PTS   %04d LN"):format(id,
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
    local footer = snapshot.status or ("%02d ACK  +%02d / -%02d"):format(snapshot.confirmed,
        math.min(snapshot.sent, 99), math.min(snapshot.received, 99))
    rows[#rows + 1] = edge("└", footer, "┘", width)
    return {rows = rows, moves = moves, lines = lines, score = score,
        sent = snapshot.sent, received = snapshot.received,
        done = snapshot.status == "FINISHED" or snapshot.status == "TOPPED OUT",
        topped = snapshot.status == "TOPPED OUT"}
end

function View.result(left, right)
    if not left or not right then return "STARTING" end
    local finished = left.done and right.done
    local winner
    if left.topped ~= right.topped then winner = left.topped and 2 or 1
    elseif left.topped and left.moves ~= right.moves then winner = left.moves > right.moves and 1 or 2
    elseif left.score ~= right.score then winner = left.score > right.score and 1 or 2 end
    if not winner then return finished and "DRAW" or "TIED" end
    if finished then return ("P%d WINS / P%d LOSES"):format(winner, 3 - winner) end
    return ("P%d LEADS"):format(winner)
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
    local title = "STACK SIX    /    4 VERSUS MATCHES    /    " .. mode
    if title ~= previous.title then
        writes[#writes + 1] = position(1, 1) .. ansi .. "2K" .. highlight .. title .. reset
        previous.title = title
    end
    local layout = terminal.layout
    for match = 1, 4 do
        local left = 2 * match - 1
        local column = 1 + ((match - 1) % 2) * (layout.match_width + match_gap)
        local first = 2 + ((match - 1) // 2) * (layout.height + 1 + row_gap)
        local label = ("MATCH %02d   /   %s"):format(match, View.result(frames[left], frames[left + 1]))
        if label ~= previous.matches[match] then
            writes[#writes + 1] = position(first, column) .. edge("╔", label, "╗", layout.match_width)
            if not previous.matches[match] then
                writes[#writes + 1] = position(first + 1, column + layout.width + 2)
                    .. highlight .. "VS" .. reset
            end
            previous.matches[match] = label
        end
        for id = left, left + 1 do
            local panel, last = frames[id], previous[id]
            if panel and panel ~= last then
                local board_column = column + (id - left) * (layout.width + pair_gap)
                for i, row in ipairs(panel.rows) do
                    if last == nil or row ~= last.rows[i] then
                        writes[#writes + 1] = position(first + i, board_column) .. row
                    end
                end
                previous[id] = panel
            end
        end
    end
    if #writes > 0 then
        assert(terminal.output:write(table.concat(writes)))
        assert(terminal.output:flush())
    end
end

return View
