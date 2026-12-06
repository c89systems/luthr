local View = {}
local ansi = "\27["
local reset = ansi .. "0m"
local border = ansi .. "38;5;244m"
local highlight = ansi .. "1;38;5;159m"
local dim_highlight = ansi .. "2;38;5;250m"
local warning = ansi .. "1;91m"
local blinking_warning = ansi .. "1;5;91m"
local screen = ansi .. "?1049h" .. ansi .. "?25l" .. ansi .. "2J"
local restore = reset .. ansi .. "?25h" .. ansi .. "?1049l"
local palette = {39, 220, 42, 208, 171, 197, 45, 99, 240}
local pair_gap, match_gap, row_gap = 6, 8, 2

function View.layout(game, columns, rows)
    local reserved_columns = 8 + 2 * pair_gap + match_gap
    local minimum_rows = 5 + 2 * game.height
    local compact = rows < minimum_rows + 2 + row_gap
    local match_spacing = compact and 0 or row_gap
    local reserved_rows = compact and 5 or 7 + row_gap
    local columns_per_cell = (columns - reserved_columns) // (game.width * 4)
    local rows_per_cell = (rows - reserved_rows) // (game.height * 2)
    if columns_per_cell < 3 or rows_per_cell < 1 then
        return nil, reserved_columns + 12 * game.width, minimum_rows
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
        height = game.height * rows_per_cell + (compact and 1 or 2), cell_rows = rows_per_cell,
        compact = compact, match_spacing = match_spacing,
        styles = styles, ghost = ansi .. "38;5;246;48;5;236m" .. marker,
        dim_empty = ansi .. "48;5;232m" .. blank, dim_block = ansi .. "48;5;239m" .. blank}
end

function View.snapshot(game, piece, pose, landing)
    return {moves = game.moves, lines = game.lines, score = game.score,
        confirmed = game.confirmed or 0, sent = game.sent or 0, received = game.received or 0,
        piece = piece, pose = pose, landing = landing,
        colors = table.concat(game.colors)}
end

local function edge(left, title, right, width, accent)
    return border .. left .. "─ " .. (accent or highlight) .. title .. border .. " "
        .. string.rep("─", width - #title - 5) .. right .. reset
end

local function contains(turn, dx, dy)
    return dx >= 0 and dx < turn.width and dy >= 0 and dy < #turn.rows
        and (turn.rows[dy + 1] & (1 << dx)) ~= 0
end

function View.panel(game, id, snapshot, layout, status, dim)
    local piece, pose, offset = snapshot.piece, snapshot.pose, 1
    local turn = pose and game.pieces[piece][pose.rotation]
    local width, styles = layout.width, layout.styles
    local accent = dim and dim_highlight or highlight
    local rows = {}
    if not layout.compact then
        rows[1] = edge("┌", ("P%d   %06d PTS   %04d LN"):format(id,
            math.min(snapshot.score, 999999), math.min(snapshot.lines, 9999)), "┐", width, accent)
    end
    for row = 1, game.height do
        local cells = {border .. "│"}
        for col = 1, game.width do
            local color = snapshot.colors:byte(offset) - string.byte("0")
            if dim then
                cells[col + 1] = color == 0 and layout.dim_empty or layout.dim_block
            elseif turn and contains(turn, col - pose.x, row - pose.y) then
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
    local footer = status or ("%02d ACK  +%02d / -%02d"):format(math.min(snapshot.confirmed, 999),
        math.min(snapshot.sent, 99), math.min(snapshot.received, 99))
    rows[#rows + 1] = edge("└", footer, "┘", width, accent)
    return rows
end

function View.result(left, right, winner)
    if winner then return ("P%d WINS / P%d LOSES"):format(winner, 3 - winner) end
    if left.score == right.score then return "SCORES TIED" end
    return ("P%d SCORE LEAD"):format(left.score > right.score and 1 or 2)
end

function View.terminal(output, layout, game)
    return setmetatable({output = output, layout = layout, game = game}, {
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

function View.paint(terminal, frames, previous, display)
    local writes = {}
    if not terminal.entered then
        terminal.entered = true
        writes[1] = screen
    end
    local title = highlight .. "STACK SIX    /    4 VERSUS MATCHES    /    " .. display.mode
    if display.completed == 4 then
        title = title .. "    /    ALL MATCHES COMPLETE   CTRL-C TO EXIT"
    elseif display.latency > 0 then
        local stalled_match, stalled_seat
        for id, frame in ipairs(frames) do
            local match, seat = (id + 1) // 2, 2 - id % 2
            if frame.lag and not display.winners[match] then
                stalled_match, stalled_seat = match, seat
                break
            end
        end
        if stalled_match then
            title = blinking_warning .. "[ SIMULATED NETWORK STALL ]" .. reset .. warning
                .. ("  MATCH %02d / PLAYER %d WAITING FOR TCP REPLY"):format(stalled_match, stalled_seat)
                .. reset .. "  /  " .. title
        else
            title = title .. "    /    NETWORK STALL SIMULATION ON"
        end
    end
    if title ~= previous.title then
        writes[#writes + 1] = position(1, 1) .. ansi .. "2K" .. title .. reset
        previous.title = title
    end
    local layout = terminal.layout
    for match = 1, 4 do
        local left = 2 * match - 1
        local winner = display.winners[match]
        local column = 1 + ((match - 1) % 2) * (layout.match_width + match_gap)
        local first = 2 + ((match - 1) // 2) * (layout.height + 1 + layout.match_spacing)
        local label = ("MATCH %02d   /   %s"):format(match,
            View.result(frames[left], frames[left + 1], winner))
        if layout.compact then
            label = label .. ("   P1 %06d  P2 %06d PTS"):format(math.min(frames[left].score, 999999),
                math.min(frames[left + 1].score, 999999))
        end
        if label ~= previous.matches[match] then
            writes[#writes + 1] = position(first, column) .. edge("╔", label, "╗", layout.match_width)
            if not previous.matches[match] then
                writes[#writes + 1] = position(first + 1, column + layout.width + 2)
                    .. highlight .. "VS" .. reset
            end
            previous.matches[match] = label
        end
        for id = left, left + 1 do
            local snapshot, last = frames[id], previous[id]
            local seat = id - left + 1
            local status, dim
            if winner then
                status = winner == seat and "WINNER" or "TOPPED OUT"
            elseif snapshot.waiting_since and display.now - snapshot.waiting_since >= 0.3 then
                status, dim = "UNRESPONSIVE", true
            elseif snapshot.lag then
                status = "NETWORK WAIT"
            end
            if not last or last.snapshot ~= snapshot or last.status ~= status then
                local rows = View.panel(terminal.game, seat, snapshot, layout, status, dim)
                local board_column = column + (id - left) * (layout.width + pair_gap)
                for i, row in ipairs(rows) do
                    if last == nil or row ~= last.rows[i] then
                        writes[#writes + 1] = position(first + i, board_column) .. row
                    end
                end
                previous[id] = {snapshot = snapshot, status = status, rows = rows}
            end
        end
    end
    if #writes > 0 then
        assert(terminal.output:write(table.concat(writes)))
        assert(terminal.output:flush())
    end
end

return View
