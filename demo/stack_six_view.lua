local View = {}
local ansi = "\27["
local reset = ansi .. "0m"
local border = ansi .. "38;5;244m"
local highlight = ansi .. "1;38;5;159m"
local player_colors = {ansi .. "1;38;5;229m", ansi .. "1;38;5;183m"}
local sent_color = ansi .. "1;38;5;120m"
local received_color = ansi .. "1;38;5;215m"
local dim_highlight = ansi .. "2;38;5;250m"
local warning = ansi .. "1;91m"
local blinking_warning = ansi .. "1;5;91m"
local winner_border = ansi .. "92m"
local loser_border = ansi .. "91m"
local blinking_winner = ansi .. "1;5;92m"
local screen = ansi .. "?1049h" .. ansi .. "?25l" .. ansi .. "2J"
local restore = reset .. ansi .. "?25h" .. ansi .. "?1049l"
local palette = {45, 220, 129, 27, 208, 42, 196, 240}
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
    local match_width = 2 * width + pair_gap
    local grid_width = 2 * match_width + match_gap
    local sidebar_width = columns - grid_width - 2
    return {width = width, match_width = match_width,
        height = game.height * rows_per_cell + (compact and 1 or 2), cell_rows = rows_per_cell,
        compact = compact, match_spacing = match_spacing,
        sidebar_column = grid_width + 3, sidebar_width = sidebar_width >= 22 and sidebar_width or nil,
        styles = styles, ghost = ansi .. "38;5;246;48;5;236m" .. marker,
        dim_empty = ansi .. "48;5;232m" .. blank, dim_block = ansi .. "48;5;239m" .. blank}
end

function View.snapshot(game, piece, pose, landing)
    return {moves = game.moves, lines = game.lines, score = game.score, survived = game.survived or 0,
        confirmed = game.confirmed or 0, sent = game.sent or 0, received = game.received or 0,
        piece = piece, pose = pose, landing = landing,
        colors = table.concat(game.colors)}
end

local function edge(left, title, right, width, accent, frame)
    frame = frame or border
    local text_width = #(title:gsub("\27%[[0-9;]*m", ""))
    return frame .. left .. "─ " .. (accent or highlight) .. title .. reset .. frame .. " "
        .. string.rep("─", width - text_width - 5) .. right .. reset
end

local function contains(turn, dx, dy)
    return dx >= 0 and dx < turn.width and dy >= 0 and dy < #turn.rows
        and (turn.rows[dy + 1] & (1 << dx)) ~= 0
end

function View.panel(game, id, snapshot, layout, status, dim, won)
    local piece, pose, offset = snapshot.piece, snapshot.pose, 1
    local turn = pose and game.pieces[piece][pose.rotation]
    local width, styles = layout.width, layout.styles
    local frame, accent, footer_accent = border, dim and dim_highlight or highlight
    if won then
        frame, accent, footer_accent = winner_border, winner_border, blinking_winner
    elseif snapshot.top_out then
        frame, accent = loser_border, warning
    elseif snapshot.lag or dim then
        footer_accent = warning
    end
    local rows = {}
    if not layout.compact then
        local score_color = dim and dim_highlight or player_colors[id]
        rows[1] = edge("┌", ("P%d   %06d PTS   %04d LN"):format(id,
            math.min(snapshot.score, 999999), math.min(snapshot.lines, 9999)), "┐", width, score_color, frame)
    end
    for row = 1, game.height do
        local cells = {frame .. "│"}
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
        cells[game.width + 2] = reset .. frame .. "│" .. reset
        local rendered = table.concat(cells)
        for _ = 1, layout.cell_rows do
            rows[#rows + 1] = rendered
        end
    end
    local footer = status or ("%02d ACK  %s+%02d%s / %s-%02d"):format(math.min(snapshot.confirmed, 999),
        sent_color, math.min(snapshot.sent, 99), highlight, received_color, math.min(snapshot.received, 99))
    rows[#rows + 1] = edge("└", footer, "┘", width, footer_accent or accent, frame)
    return rows
end

function View.result(left, right, winner)
    if winner == 0 then return "DRAW" end
    if winner then return ("P%d WINS / P%d LOSES"):format(winner, 3 - winner) end
    if left.top_out then return ("P1 OUT R%d / P2 AT R%d"):format(left.top_out, right.survived + 1) end
    if right.top_out then return ("P2 OUT R%d / P1 AT R%d"):format(right.top_out, left.survived + 1) end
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

local function unresponsive(frame, now)
    return frame.waiting_since and now - frame.waiting_since >= 0.3
end

local function paint_sidebar(terminal, frames, previous, display, writes)
    local layout = terminal.layout
    local width = layout.sidebar_width
    if not width or not display.heartbeat then return end
    local stats = display.scheduler
    local title = display.threaded and "LUTHR SCHEDULER" or "LUA SCHEDULER"
    local rows = {edge("┌", title, "┐", width)}
    local function line(value, accent)
        local text = " " .. value:sub(1, width - 3)
        rows[#rows + 1] = border .. "│" .. (accent or reset) .. text
            .. string.rep(" ", width - 2 - #text) .. reset .. border .. "│" .. reset
    end
    line(("UI frames %d"):format(display.heartbeat))
    if stats then
        line("M:N TASKS / THREADS")
        line(("%d tasks / %d workers"):format(stats.tasks, stats.workers))
        line(("Lua slots     %d/%d"):format(stats.running, stats.slots))
        line(("Native permits %d/%d"):format(stats.native_active, stats.native_limit))
        line(("Runnable      %d"):format(stats.runnable))
        if stats.affinity_cpus then line(("Affinity CPUs %d"):format(stats.affinity_cpus)) end
        if stats.online_cpus then line(("Online CPUs   %d"):format(stats.online_cpus)) end
        if stats.cpu_capacity_milli > 0 then
            line(("CPU capacity  %.2f"):format(stats.cpu_capacity_milli / 1000))
        end
        line("")
        line("LAST PLAYER SAMPLE")
        line("GAME    W  CPU STATE")
        local cpus, samples = {}, 0
        for id, frame in ipairs(frames) do
            local sample = frame.placement
            local worker, cpu = sample and sample.worker, sample and sample.cpu
            if cpu and not cpus[cpu] then cpus[cpu], samples = true, samples + 1 end
            local match, seat = (id + 1) // 2, 2 - id % 2
            local waiting = not display.winners[match] and unresponsive(frame, display.now)
            line(("%02d/P%d %3s %4s %s"):format(match, seat, worker or "--", cpu or "--",
                waiting and "WAIT" or ""), waiting and warning or nil)
        end
        line(("Sampled CPUs  %d"):format(samples))
    elseif display.threaded then
        line("Stats unavailable")
    else
        line("1 VM thread")
        line(("%d live coroutines"):format(8 - 2 * display.completed))
        line("")
        line("One runs per resume")
        line("Blocking TCP reads")
        line("pause the whole VM")
    end
    rows[#rows + 1] = border .. "└" .. string.rep("─", width - 2) .. "┘" .. reset
    local last = previous.sidebar or {}
    for row, text in ipairs(rows) do
        if text ~= last[row] then
            writes[#writes + 1] = position(row + 1, layout.sidebar_column) .. text
        end
    end
    previous.sidebar = rows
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
        local stalled = {}
        for id, frame in ipairs(frames) do
            local match, seat = (id + 1) // 2, 2 - id % 2
            if frame.lag and not display.winners[match] then
                stalled[#stalled + 1] = {match, seat}
            end
        end
        if #stalled > 0 then
            local label, detail = "[ SIMULATED NETWORK STALL ]",
                ("  MATCH %02d / PLAYER %d WAITING FOR TCP REPLY"):format(table.unpack(stalled[1]))
            if #stalled == 2 then
                label = "[ 2 SIMULATED NETWORK STALLS ]"
                detail = ("  M%02d/P%d + M%02d/P%d WAITING FOR TCP"):format(stalled[1][1], stalled[1][2],
                    stalled[2][1], stalled[2][2])
            end
            title = blinking_warning .. label .. reset .. warning .. detail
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
            label = label .. ("   %sP1 %06d  %sP2 %06d%s PTS"):format(
                player_colors[1], math.min(frames[left].score, 999999),
                player_colors[2], math.min(frames[left + 1].score, 999999), highlight)
        end
        if label ~= previous.matches[match] then
            local left_edge, right_edge = "─", "─"
            if layout.compact then
                left_edge, right_edge = "┌", "┐"
            end
            writes[#writes + 1] = position(first, column) .. edge(left_edge, label, right_edge, layout.match_width)
            if not previous.matches[match] then
                writes[#writes + 1] = position(first + layout.height // 2, column + layout.width + (pair_gap - 2) // 2)
                    .. highlight .. "VS" .. reset
            end
            previous.matches[match] = label
        end
        for id = left, left + 1 do
            local snapshot, last = frames[id], previous[id]
            local seat = id - left + 1
            local status, dim
            if winner == seat then
                status = "WINNER"
            elseif snapshot.top_out then
                status = ("TOPPED OUT R%d"):format(snapshot.top_out)
            elseif unresponsive(snapshot, display.now) then
                status, dim = "UNRESPONSIVE", true
            elseif snapshot.lag then
                status = "NETWORK WAIT"
            end
            if not last or last.snapshot ~= snapshot or last.status ~= status then
                local rows = View.panel(terminal.game, seat, snapshot, layout, status, dim, winner == seat)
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
    paint_sidebar(terminal, frames, previous, display, writes)
    if #writes > 0 then
        assert(terminal.output:write(table.concat(writes)))
        assert(terminal.output:flush())
    end
end

return View
