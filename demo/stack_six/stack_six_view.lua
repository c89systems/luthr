local View = {}
local ansi = "\27["
local reset = ansi .. "0m"
local border = ansi .. "38;5;244m"
local highlight = ansi .. "1;38;5;159m"
local counter_color = ansi .. "1;38;5;222m"
local player_colors = {ansi .. "1;38;5;229m", ansi .. "1;38;5;183m"}
local lead_badge = ansi .. "1;38;5;16;48;5;159m LEADS "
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
local pair_gap, row_gap = 6, 2
local sidebar_min, footer_rows = 22, 5

function View.layout(game, columns, rows)
    local boards = 8 + 2 * pair_gap + 12 * game.width
    local wide, narrow = boards + 8, boards + 6
    local minimum_rows = 5 + 2 * game.height
    local tall_rows = minimum_rows + footer_rows
    local side_columns = wide + 2 + sidebar_min
    -- Compare terminal proportions only when both stats panels fit.
    local bottom = columns >= narrow and rows >= tall_rows and
        (columns < side_columns or columns / rows < (narrow / tall_rows + side_columns / minimum_rows) / 2)
    if not bottom and (columns < wide or rows < minimum_rows) then
        return nil, wide, minimum_rows, narrow, tall_rows
    end
    local side = not bottom and columns >= side_columns
    local match_gap = columns < wide and 6 or 8
    local board_rows = rows - (bottom and footer_rows or 0)
    local match_spacing = board_rows >= minimum_rows + row_gap and row_gap or 0
    local reserved_columns = 8 + 2 * pair_gap + match_gap
    if side then reserved_columns = reserved_columns + 2 + sidebar_min end
    local columns_per_cell = (columns - reserved_columns) // (game.width * 4)
    local rows_per_cell = (board_rows - 5 - match_spacing) // (game.height * 2)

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
    local height = game.height * rows_per_cell + 2
    return {width = width, match_width = match_width, match_gap = match_gap,
        height = height, cell_rows = rows_per_cell, match_spacing = match_spacing,
        sidebar_column = grid_width + 3, sidebar_width = side and columns - grid_width - 2 or nil,
        footer_row = bottom and 2 + 2 * height + match_spacing or nil, grid_width = grid_width,
        styles = styles, ghost = ansi .. "38;5;246;48;5;236m" .. marker,
        dim_empty = ansi .. "48;5;232m" .. blank, dim_block = ansi .. "48;5;239m" .. blank}
end

function View.snapshot(game, piece, pose, landing)
    return {score = game.score, survived = game.survived or 0,
        sent = game.sent or 0, received = game.received or 0,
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

function View.panel(game, id, snapshot, layout, status, dim, won, badge)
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
    local score = ("P%d  %d pts"):format(id, math.min(snapshot.score, 999999))
    if badge then score = score .. "  " .. badge end
    local score_color = dim and dim_highlight or player_colors[id]
    local rows = {edge("┌", score, "┐", width, score_color, frame)}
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
    local round = snapshot.top_out or (won and snapshot.survived or snapshot.survived + 1)
    local footer = ("ROUND %d  "):format(round)
    if status then
        footer = footer .. (footer_accent or "") .. status
    else
        footer = footer .. ("%s+%02d%s / %s-%02d"):format(sent_color, math.min(snapshot.sent, 99),
            highlight, received_color, math.min(snapshot.received, 99))
    end
    rows[#rows + 1] = edge("└", footer, "┘", width, accent, frame)
    return rows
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

-- Pad the visible text before joining fields so shorter updates erase old values.
local function field(remaining, ...)
    local text = ""
    for i = 1, select("#", ...), 2 do
        local value, accent = select(i, ...)
        value = value:sub(1, remaining)
        text = text .. (accent or reset) .. value
        remaining = remaining - #value
    end
    return text .. reset .. string.rep(" ", remaining)
end

local function player_sample(width, id, frame, display)
    local sample = frame.placement
    local worker, cpu = sample and sample.worker, sample and sample.cpu
    local match, seat = (id + 1) // 2, 2 - id % 2
    local waiting = not display.winners[match] and unresponsive(frame, display.now)
    return field(width, ("%02d/P%d "):format(match, seat), waiting and warning or reset,
        ("%3s %4s"):format(worker or "--", cpu or "--"), counter_color,
        waiting and " WAIT" or "", warning)
end

local function framed(text)
    return border .. "│ " .. text .. border .. "│" .. reset
end

local function bottom_edge(width)
    return border .. "└" .. string.rep("─", width - 2) .. "┘" .. reset
end

local function live_coroutines(frames, display)
    local count = 0
    for id, frame in ipairs(frames) do
        if not frame.top_out and not display.winners[(id + 1) // 2] then
            count = count + 1
        end
    end
    return tostring(count), count == 1 and " live coroutine" or " live coroutines"
end

local function footer(width, title, frames, display, samples)
    local stats = display.scheduler
    local sample_width = 21
    local players = 4 * sample_width + 3
    local scheduler = stats and width - players or width
    local heading = title .. (display.threaded and "  1 shared Lua VM" or "")
    local progress = "  UI frames "
    if #heading + #progress + #tostring(display.heartbeat) > scheduler - 5 then heading = title end
    heading = heading .. progress .. counter_color .. display.heartbeat
    if not stats then
        local message = "Stats unavailable"
        if not display.threaded then
            local count, label = live_coroutines(frames, display)
            message = "1 VM thread    " .. count .. label
                .. "    One runs per resume    Blocking TCP reads pause the whole VM"
        end
        local blank = framed(field(width - 3))
        return {edge("┌", heading, "┐", width), blank, framed(field(width - 3, message)), blank, bottom_edge(width)}
    end

    -- One sample column per match, with the two seats directly above each other.
    local column = (scheduler - 3) // 2
    local rows = {edge("┌", heading, "┐", scheduler) ..
        edge("┌", "LAST PLAYER SAMPLE    Sampled CPUs " .. counter_color .. samples, "┐", players)}
    local function metric(label, value)
        return field(scheduler - 3 - column, label, reset, tostring(value), counter_color)
    end
    local capacity = stats.cpu_capacity_milli > 0 and ("%.2f"):format(stats.cpu_capacity_milli / 1000) or "--"
    local info = {
        field(column, tostring(stats.tasks), counter_color, " tasks / ", reset,
            tostring(stats.workers), counter_color, " workers", reset) ..
            metric("Lua slots ", ("%d/%d"):format(stats.running, stats.slots)),
        field(column, "Runnable ", reset, tostring(stats.runnable), counter_color) ..
            metric("Native permits ", ("%d/%d"):format(stats.native_active, stats.native_limit)),
        field(column, stats.affinity_cpus and "Affinity CPUs " or "Online CPUs ", reset,
            tostring(stats.affinity_cpus or stats.online_cpus or "--"), counter_color) ..
            metric("CPU capacity ", capacity),
    }
    for seat = 0, 2 do
        local cells = {}
        for match = 1, 4 do
            local id = 2 * (match - 1) + seat
            cells[match] = seat == 0 and field(sample_width, "GAME    W  CPU STATE", highlight)
                or player_sample(sample_width, id, frames[id], display)
        end
        rows[#rows + 1] = framed(info[seat + 1]) .. framed(table.concat(cells))
    end
    rows[#rows + 1] = bottom_edge(scheduler) .. bottom_edge(players)
    return rows
end

local function sidebar(width, title, frames, display, samples)
    local stats = display.scheduler
    local rows = {edge("┌", title, "┐", width)}
    local function line(...)
        rows[#rows + 1] = framed(field(width - 3, ...))
    end
    local function metric(label, value, short_label)
        value = tostring(value)
        if short_label and #label + #value > width - 3 then label = short_label end
        line(label, reset, value, counter_color)
    end
    if display.threaded then line("1", counter_color, " shared Lua VM", highlight) end
    metric("UI frames ", display.heartbeat)
    if stats then
        line("M:N TASKS / THREADS")
        local tasks, workers = tostring(stats.tasks), tostring(stats.workers)
        if #(tasks .. " tasks / " .. workers .. " workers") <= width - 3 then
            line(tasks, counter_color, " tasks / ", reset, workers, counter_color, " workers", reset)
        else
            line(tasks, counter_color, " / ", reset, workers, counter_color)
        end
        metric("Lua slots     ", ("%d/%d"):format(stats.running, stats.slots), "Lua slots ")
        metric("Native permits ", ("%d/%d"):format(stats.native_active, stats.native_limit), "Native ")
        metric("Runnable      ", stats.runnable, "Runnable ")
        if stats.affinity_cpus then metric("Affinity CPUs ", stats.affinity_cpus) end
        if stats.online_cpus then metric("Online CPUs   ", stats.online_cpus) end
        if stats.cpu_capacity_milli > 0 then
            metric("CPU capacity  ", ("%.2f"):format(stats.cpu_capacity_milli / 1000))
        end
        line()
        line("LAST PLAYER SAMPLE")
        line("GAME    W  CPU STATE")
        for id, frame in ipairs(frames) do
            rows[#rows + 1] = framed(player_sample(width - 3, id, frame, display))
        end
        metric("Sampled CPUs  ", samples)
    elseif display.threaded then
        line("Stats unavailable")
    else
        local count, label = live_coroutines(frames, display)
        line("1", counter_color, " VM thread", reset)
        line(count, counter_color, label, reset)
        line()
        line("One runs per resume")
        line("Blocking TCP reads")
        line("pause the whole VM")
    end
    rows[#rows + 1] = bottom_edge(width)
    return rows
end

local function paint_stats(layout, frames, previous, display, writes)
    if not display.heartbeat then return end
    local cpus, samples = {}, 0
    for _, frame in ipairs(frames) do
        local cpu = frame.placement and frame.placement.cpu
        if cpu and not cpus[cpu] then cpus[cpu], samples = true, samples + 1 end
    end
    local title = display.threaded and "LUTHR SCHEDULER" or "LUA SCHEDULER"
    local rows, first, column
    if layout.footer_row then
        first, column = layout.footer_row, 1
        rows = footer(layout.grid_width, title, frames, display, samples)
    elseif layout.sidebar_width then
        first, column = 2, layout.sidebar_column
        rows = sidebar(layout.sidebar_width, title, frames, display, samples)
    else return end
    local last = previous.stats or {}
    for row, text in ipairs(rows) do
        if text ~= last[row] then
            writes[#writes + 1] = position(first + row - 1, column) .. text
        end
    end
    previous.stats = rows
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
        local p1, p2 = frames[left], frames[left + 1]
        local column = 1 + ((match - 1) % 2) * (layout.match_width + layout.match_gap)
        local first = 2 + ((match - 1) // 2) * (layout.height + layout.match_spacing)
        local middle, gap_column = first + layout.height // 2 - 1, column + layout.width
        local leader, marker = nil, "    "
        if winner == 0 then
            marker = "DRAW"
        elseif not winner and not p1.top_out and not p2.top_out then
            if p1.score == p2.score then
                marker = "TIED"
            else
                leader = p1.score > p2.score and 1 or 2
            end
        end
        local last_marker = previous.matches[match]
        if not last_marker then
            writes[#writes + 1] = position(first, gap_column + 1) .. highlight .. ("M%02d"):format(match) .. reset
            writes[#writes + 1] = position(middle, gap_column + 2) .. highlight .. "VS" .. reset
        end
        if marker ~= last_marker then
            writes[#writes + 1] = position(middle + 1, gap_column + 1) .. highlight .. marker .. reset
            previous.matches[match] = marker
        end
        for id = left, left + 1 do
            local snapshot, last = frames[id], previous[id]
            local seat = id - left + 1
            local status, dim
            if winner == seat then
                status = "WINNER"
            elseif snapshot.top_out then
                status = "TOPPED OUT"
            elseif unresponsive(snapshot, display.now) then
                status, dim = "UNRESPONSIVE", true
            elseif snapshot.lag then
                status = "NETWORK WAIT"
            end
            local badge
            local opponent = seat == 1 and p2 or p1
            if leader == seat then
                badge = lead_badge
            elseif not winner and opponent.top_out then
                badge = highlight .. ("NEEDS R%d"):format(opponent.top_out)
            end
            if not last or last.snapshot ~= snapshot or last.status ~= status or last.badge ~= badge then
                local rows = View.panel(terminal.game, seat, snapshot, layout, status, dim, winner == seat, badge)
                local board_column = column + (id - left) * (layout.width + pair_gap)
                for i, row in ipairs(rows) do
                    if last == nil or row ~= last.rows[i] then
                        writes[#writes + 1] = position(first + i - 1, board_column) .. row
                    end
                end
                previous[id] = {snapshot = snapshot, status = status, badge = badge, rows = rows}
            end
        end
    end
    paint_stats(terminal.layout, frames, previous, display, writes)
    if #writes > 0 then
        assert(terminal.output:write(table.concat(writes)))
        assert(terminal.output:flush())
    end
end

return View
