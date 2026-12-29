local demo = assert(arg[1])
local Game = dofile(demo .. "/stack_six_game.lua")
local View = dofile(demo .. "/stack_six_view.lua")

do
    local requests = {}
    local function request(at, player, attack, ack_at, ack)
        local replies = ack_at and {{at, "LAG\n"}, {ack_at, (ack or "0") .. "\n"}} or {{at, "0\n"}}
        requests[#requests + 1] = {at = at, player = player, attack = attack, replies = replies}
    end
    local function stall(at, player, ack_at, ack, attack_p2, attack_p4)
        request(at, player, "0", ack_at, ack)
        request(at + 0.25, 2, attack_p2 or "0")
        request(at + 0.5, 4, attack_p4 or "0")
    end

    -- Let the first stall clear normally before starting a continuous stretch at t=6.
    stall(0, 1, 5)
    for at = 6, 27, 3 do stall(at, at % 6 == 0 and 1 or 3, at + 5) end
    stall(30, 1, 35, nil, nil, "2")
    stall(33, 3, 36, "2", "3")
    request(35.5, 1, "0", 36, "3")
    request(35.625, 2, "0")
    request(35.75, 4, "0")
    -- Both outstanding replies must flush at t=36 even with no incoming traffic.
    request(36.25, 5, "0")
    request(38, 6, "0")
    request(40.75, 5, "0")
    request(41, 6, "0", 46)
    request(46.25, 5, "0")

    local clock, cursor, accepted = 0, 1, 0
    local peers, listener = {}, {}
    local function ok() return true end
    for id = 1, 8 do
        peers[id] = {setoption = ok, settimeout = ok, close = ok,
            receive = function(peer)
                if peer.request then return peer.request.attack end
                return nil, "closed"
            end,
            send = function(peer, value)
                local reply = table.remove(assert(peer.request).replies, 1)
                assert(reply and reply[1] == clock and reply[2] == value,
                    ("unexpected reply to player %d at t=%g: %q"):format(id, clock, value))
                if #peer.request.replies == 0 then peer.request = nil end
                return #value
            end}
    end
    listener.settimeout, listener.close = ok, ok
    listener.getsockname = function() return "127.0.0.1", 12345 end
    listener.accept = function()
        accepted = accepted + 1
        return peers[accepted]
    end
    local socket = {
        bind = function() return listener end,
        gettime = function() return clock end,
        select = function(readers, _, timeout)
            local next_request = requests[cursor]
            if not next_request then
                for _, peer in ipairs(readers) do assert(not peer.request, "relay left a reply pending") end
                return readers
            end
            if next_request.at > clock + timeout then
                clock = clock + timeout
                return {}, nil, "timeout"
            end
            local peer = peers[next_request.player]
            assert(not peer.request, "relay missed a reply before the next request")
            clock, cursor, peer.request = next_request.at, cursor + 1, next_request
            return {peer}
        end,
    }
    local env = setmetatable({arg = {"10000", "42"}, io = {write = ok, flush = ok},
        require = function(name) assert(name == "socket"); return socket end,
        math = setmetatable({randomseed = ok, random = function() return 0 end}, {__index = math})}, {__index = _G})
    assert(loadfile(demo .. "/stack_six_relay.lua", "t", env))()
    assert(cursor == #requests + 1)
end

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

local spawn_rows = {"15", "3,3", "2,7", "1,7", "4,7", "6,3", "3,6"}
local turn_counts = {2, 1, 4, 4, 4, 2, 2}
assert(#Game.pieces == #spawn_rows)
for piece, turns in ipairs(Game.pieces) do
    assert(table.concat(turns[1].rows, ",") == spawn_rows[piece])
    assert(#turns == turn_counts[piece])
    for rotation in ipairs(turns) do
        assert(#footprint(piece, {x = 1, rotation = rotation}) == 4)
    end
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
assert(not game:spawn(1))
game:reset()
assert(game.resets == 1 and game.moves == 1 and board_count(game) == 0)

local attacked = Game.new(6)
attacked:lock(2, {rotation = 1, x = 1, y = bottom - 1})
assert(attacked:garbage(2))
assert(board_count(attacked) == 22)
assert(attacked.colors[bottom]:match("^8*08*$"))
assert(attacked.colors[bottom - 2] == "2200000000")
attacked.board[1], attacked.colors[1] = 1, "1000000000"
assert(not attacked:garbage(1))

local pose = assert(game:spawn(1))
assert(pose.x == 4 and pose.y == 1 and pose.rotation == 1)
pose = assert(game:advance(1, pose, "right"))
assert(pose.x == 5 and pose.y == 1 and pose.rotation == 1)
pose = assert(game:advance(1, pose, "clockwise"))
assert(pose.x == 5 and pose.y == 2 and pose.rotation == 2)
assert(not game:advance(1, {x = 10, y = 2, rotation = 2, phase = 0, grounded = 0}, "clockwise"))

local choices = {}
local resets = 0
for seed = 1, 6 do
    game = Game.new(seed * 12345)
    local first = game:choose(2, assert(game:spawn(2)))
    choices[first.x] = true
    game = Game.new(seed * 12345)
    local shifts, turns = 0, 0
    for _ = 1, 120 do
        local piece = game:draw()
        local position = game:spawn(piece)
        if not position then
            game:reset()
            position = assert(game:spawn(piece))
        end
        local function advance(input)
            local previous = position
            position = assert(game:advance(piece, previous, input))
            assert(position.y - previous.y >= 0 and position.y - previous.y <= 1)
            assert(fits(game, footprint(piece, position), position.y), "motion intersects a settled block")
            if position.rotation ~= previous.rotation then
                assert(input == "clockwise" or input == "counterclockwise")
                assert(math.abs(position.x - previous.x) <= 2)
                turns = turns + 1
            elseif position.x ~= previous.x then
                assert(input == "left" or input == "right")
                assert(math.abs(position.x - previous.x) == 1)
                shifts = shifts + 1
            end
        end
        for _ = 1, 5 + math.floor(game:random() * 3) do
            if position.grounded == Game.lock_steps then break end
            advance()
        end
        local move = game:choose(piece, position)
        for _, input in ipairs(move.actions) do
            assert(position.grounded < Game.lock_steps)
            advance(input)
        end
        while position.grounded < Game.lock_steps do advance() end
        assert(position.x == move.x and position.y == move.y and position.rotation == move.rotation)
        local cells = footprint(piece, move)
        assert(not fits(game, cells, move.y + 1), "placement floats")
        local before = board_count(game)
        local lines = game:lock(piece, move)
        assert(board_count(game) == before + #cells - Game.width * lines)
    end
    assert(game.moves == 120 and game.lines >= 20, "too few lines cleared")
    assert(game.resets <= 3, "undesirable top-out frequency")
    assert(shifts >= 120 and turns >= 35, "too few horizontal or rotation inputs")
    resets = resets + game.resets
end
assert(resets > 0, "all players survived every game")
local first_choice = next(choices)
assert(next(choices, first_choice), "placement sampling always chose the same column")

local function visible(row)
    return (row:gsub("\27%[[0-9;]*m", ""))
end
game = Game.new(3)
local active = assert(game:spawn(5))
local snapshot = View.snapshot(game, 5, active, game:landing(5, active))
assert(#snapshot.colors == Game.width * Game.height)
local too_small, min_columns, min_rows = View.layout(Game, 147, 49)
assert(not too_small and min_columns == 148 and min_rows == 49)
assert(not View.layout(Game, 174, 48))
assert(not View.layout(Game, 145, 54))
assert(not View.layout(Game, 146, 53))
local narrow = assert(View.layout(Game, 146, 54))
assert(narrow.footer_row == 50 and narrow.grid_width == 146 and not narrow.sidebar_width)
assert(View.layout(Game, 171, 54).footer_row)
assert(View.layout(Game, 172, 54).sidebar_width)
assert(View.layout(Game, 172, 64).footer_row)
assert(View.layout(Game, 188, 49).sidebar_width)
local compact = assert(View.layout(Game, 174, 49))
assert(compact.height == Game.height + 2 and compact.match_spacing == 0)
local layout = assert(View.layout(Game, 148, 53))
assert(layout.match_spacing == 2)
local panel = View.panel(Game, 1, snapshot, layout)
assert(#panel == 24)
assert(panel[1]:find("\27[1;38;5;229mP1", 1, true))
assert(panel[#panel]:find("\27[1;38;5;159mROUND 1  \27[1;38;5;120m+00\27[1;38;5;159m / \27[1;38;5;215m-00",
    1, true))
assert(visible(table.concat(panel)):find("·", 1, true))
for _, row in ipairs(panel) do
    assert(utf8.len(visible(row)) == 32)
end
local wide = assert(View.layout(Game, 213, 59))
local tall = assert(View.layout(Game, 268, 100))
assert(wide.width == 42 and wide.height == 24)
assert(tall.width == 62 and tall.height == 46)
local tall_panel = View.panel(Game, 1, snapshot, tall)
assert(#tall_panel == tall.height)
assert(utf8.len(visible(tall_panel[2])) == tall.width)
assert(tall_panel[2] == tall_panel[3])

local writes = {}
local output = {
    write = function(_, bytes) writes[#writes + 1] = bytes; return true end,
    flush = function() return true end,
}

local function check_score(frame, column, width, expected)
    local heading = visible(assert(frame:match("\27%[2;" .. column .. "H(.-)\27%[%d+;%d+H")))
    assert(heading:find("┌─ " .. expected, 1, true) == 1 and heading:sub(-#"┐") == "┐")
    assert(utf8.len(heading) == width)
end

local function check_versus_positions(frame, positions)
    for _, position in ipairs(positions) do
        assert(frame:find("\27[" .. position .. "H\27[1;38;5;159mVS\27[0m", 1, true))
    end
    local _, count = frame:gsub("\27%[1;38;5;159mVS\27%[0m", "")
    assert(count == #positions)
end

do
    local screen <close> = View.terminal(output, layout, Game)
    local frames = {snapshot, snapshot, snapshot, snapshot, snapshot, snapshot, snapshot, snapshot}
    local previous = {matches = {}}
    local display = {mode = "LUA COOPERATIVE COROUTINES", winners = {}, completed = 0, latency = 6500, now = 1}
    View.paint(screen, frames, previous, display)
    assert(#writes == 1)
    for _, position in ipairs({"2;1", "2;79", "3;39", "3;117", "28;1", "28;79", "51;117"}) do
        assert(writes[1]:find("\27[" .. position .. "H", 1, true))
    end
    check_score(writes[1], 1, layout.width, "P1  0 pts")
    check_score(writes[1], 39, layout.width, "P2  0 pts")
    check_versus_positions(writes[1], {"13;35", "13;113", "39;35", "39;113"})
    for match = 1, 4 do
        assert(writes[1]:find(("\27[1;38;5;159mM%02d\27[0m"):format(match), 1, true))
    end
    assert(writes[1]:find("NETWORK STALL SIMULATION ON", 1, true))
    View.paint(screen, frames, previous, display)
    assert(#writes == 1, "unchanged panels were repainted")

    local waiting_game = Game.new(3)
    waiting_game.moves, waiting_game.survived = 5, 4
    frames[1] = View.snapshot(waiting_game)
    frames[1].waiting_since, frames[1].lag = 1, true
    View.paint(screen, frames, previous, display)
    local alert = "\27[1;5;91m[ SIMULATED NETWORK STALL ]\27[0m\27[1;91m"
    local target = "  MATCH 01 / PLAYER 1 WAITING FOR TCP REPLY"
    assert(writes[2]:find("\27[1;1H\27[2K" .. alert .. target .. "\27[0m", 1, true))
    assert(#visible(writes[2]:match("^\27%[1;1H\27%[2K(.-)\27%[%d+;%d+H")) <= 148)
    assert(writes[2]:find("ROUND 5  \27[1;91mNETWORK WAIT\27[0m\27[38;5;244m", 1, true))
    display.now = 1.4
    View.paint(screen, frames, previous, display)
    assert(writes[3]:find("ROUND 5  \27[1;91mUNRESPONSIVE\27[0m\27[38;5;244m", 1, true))
    assert(writes[3]:find("\27[48;5;232m", 1, true))
    assert(not writes[3]:find("\27[3;39H", 1, true), "dimmed the opponent")

    frames[3] = View.snapshot(game)
    frames[3].waiting_since, frames[3].lag = 1, true
    View.paint(screen, frames, previous, display)
    assert(writes[4]:find("[ 2 SIMULATED NETWORK STALLS ]", 1, true))
    assert(writes[4]:find("M01/P1 + M02/P1 WAITING FOR TCP", 1, true))
    assert(writes[4]:find("UNRESPONSIVE", 1, true))
    assert(#visible(writes[4]:match("^\27%[1;1H\27%[2K(.-)\27%[%d+;%d+H")) <= 148)
    waiting_game.survived = 5
    frames[1], frames[3] = View.snapshot(waiting_game), snapshot
    View.paint(screen, frames, previous, display)
    assert(writes[5]:find("\27[48;5;234m", 1, true))
    assert(writes[5]:find("NETWORK STALL SIMULATION ON", 1, true))
    assert(writes[5]:find("ROUND 6  \27[1;38;5;120m+00", 1, true))
end
assert(writes[1]:find("\27[?1049h", 1, true))
assert(writes[6]:find("\27[?1049l", 1, true))
do
    local screen <close> = View.terminal(output, compact, Game)
    local frames = {snapshot, snapshot, snapshot, snapshot, snapshot, snapshot, snapshot, snapshot}
    local previous = {matches = {}}
    local display = {mode = "LUTHR WORKER THREADS", winners = {}, completed = 0, latency = 0, now = 1}
    View.paint(screen, frames, previous, display)
    local frame = writes[7]
    check_score(frame, 1, compact.width, "P1  0 pts")
    check_score(frame, 39, compact.width, "P2  0 pts")
    check_versus_positions(frame, {"13;35", "13;113", "37;35", "37;113"})
    assert(frame:find("\27[14;34H\27[1;38;5;159mTIED\27[0m", 1, true))
    for _, position in ipairs({"2;1", "2;79", "25;117", "26;1", "26;79", "49;117"}) do
        assert(frame:find("\27[" .. position .. "H", 1, true))
    end
    for row in frame:gmatch("\27%[(%d+);%d+H") do
        assert(tonumber(row) <= 49)
    end

    local badge = "\27[1;38;5;16;48;5;159m LEADS \27[0m"
    frames[1] = View.snapshot(game)
    frames[1].score = 615
    View.paint(screen, frames, previous, display)
    assert(writes[8]:find("\27[1;38;5;229mP1  615 pts  " .. badge, 1, true))
    assert(writes[8]:find("\27[14;34H\27[1;38;5;159m    \27[0m", 1, true))

    frames[2] = View.snapshot(game)
    frames[2].score = 920
    View.paint(screen, frames, previous, display)
    frame = writes[9]
    assert(frame:find("\27[1;38;5;229mP1  615 pts\27[0m", 1, true), "old lead badge persisted")
    assert(frame:find("\27[1;38;5;183mP2  920 pts  " .. badge, 1, true))

    frames[2] = View.snapshot(game)
    frames[2].score, frames[2].top_out = 920, 33
    View.paint(screen, frames, previous, display)
    assert(writes[10]:find("P1  615 pts  \27[1;38;5;159mNEEDS R33\27[0m", 1, true))
    assert(not writes[10]:find(badge, 1, true))

    frames[1] = View.snapshot(game)
    frames[1].score, frames[1].survived = 615, 33
    frames[3], frames[4] = View.snapshot(game), View.snapshot(game)
    frames[3].top_out, frames[4].top_out = 24, 24
    display.winners[1], display.winners[2], display.completed = 1, 0, 2
    View.paint(screen, frames, previous, display)
    frame = writes[11]
    assert(frame:find("\27[3;1H\27[92m│", 1, true))
    assert(frame:find("\27[25;1H\27[92m└─ \27[92mROUND 33  \27[1;5;92mWINNER\27[0m\27[92m", 1, true))
    assert(frame:find("\27[14;112H\27[1;38;5;159mDRAW\27[0m", 1, true))
    assert(writes[10]:find("\27[3;39H\27[91m│", 1, true))
    assert(writes[10]:find("\27[25;39H\27[91m└─ \27[1;91mROUND 33  TOPPED OUT\27[0m\27[91m", 1, true))
end

do
    local screen <close> = View.terminal(output, compact, Game)
    local frames = {View.snapshot(game), snapshot, snapshot, snapshot,
        snapshot, snapshot, snapshot, snapshot}
    frames[1].placement = {worker = 12, cpu = 0}
    frames[1].waiting_since = 1
    local stats = {tasks = 2, workers = 12, running = 0, slots = 8, native_active = 0,
        native_limit = 9992, runnable = 0, affinity_cpus = 8, cpu_capacity_milli = 8000}
    local display = {mode = "LUTHR WORKER THREADS", winners = {}, completed = 0, latency = 0,
        now = 2, threaded = true, heartbeat = 8911, scheduler = stats}
    local previous, first = {matches = {}}, #writes + 1
    local number, neutral, warning = "\27[1;38;5;222m", "\27[0m", "\27[1;91m"
    local function row(frame, text)
        local column = tostring(compact.sidebar_column)
        local start = 1
        while true do
            local _, body_start = frame:find("\27%[%d+;" .. column .. "H", start)
            assert(body_start, "missing scheduler row: " .. text)
            local body_end = frame:find("\27%[%d+;%d+H", body_start + 1)
            local body = frame:sub(body_start + 1, body_end and body_end - 1 or -1)
            if visible(body):find(text, 1, true) then
                assert(utf8.len(visible(body)) == compact.sidebar_width)
                return body
            end
            start = body_start + 1
        end
    end
    View.paint(screen, frames, previous, display)
    local frame = writes[first]
    assert(row(frame, "UI frames 8911"):find(neutral .. "UI frames " .. number .. "8911", 1, true))
    assert(row(frame, "2 tasks / 12 workers"):find(number .. "2" .. neutral .. " tasks / "
        .. number .. "12" .. neutral .. " workers", 1, true))
    assert(row(frame, "CPU capacity  8.00"):find(neutral .. "CPU capacity  " .. number .. "8.00", 1, true))
    assert(row(frame, "01/P1"):find(warning .. "01/P1 " .. number .. " 12    0" .. warning .. " WAIT", 1, true))
    assert(row(frame, "Sampled CPUs  1"):find(neutral .. "Sampled CPUs  " .. number .. "1", 1, true))

    stats.native_active = 1024
    View.paint(screen, frames, previous, display)
    assert(row(writes[first + 1], "Native 1024/9992"):find(number .. "1024/9992", 1, true))
end

do
    local screen <close> = View.terminal(output, narrow, Game)
    local frames = {}
    for id = 1, 8 do
        frames[id] = View.snapshot(game)
        frames[id].placement = {worker = id, cpu = id % 4}
    end
    frames[1].waiting_since, frames[1].lag, frames[8].lag = 1, true, true
    local stats = {tasks = 16, workers = 12, running = 1, slots = 8, native_active = 1024,
        native_limit = 9992, runnable = 3, online_cpus = 8, cpu_capacity_milli = 8000}
    local display = {mode = "LUTHR WORKER THREADS", winners = {}, completed = 0, latency = 6500,
        now = 2, threaded = true, heartbeat = 123456789, scheduler = stats}
    local previous = {matches = {}}
    local function paint()
        View.paint(screen, frames, previous, display)
        local frame = visible(writes[#writes]):gsub("\27%[2K", "")
        for r, c, body in frame:gmatch("\27%[(%d+);(%d+)H([^\27]*)") do
            assert(tonumber(r) <= 54 and tonumber(c) - 1 + utf8.len(body) <= 146, body)
            if tonumber(r) >= 50 then assert(c == "1" and utf8.len(body) == 146) end
        end
        return frame
    end
    local frame = paint()
    for _, text in ipairs({"\27[49;115H", "\27[54;1H", "2 SIMULATED NETWORK STALLS", "LUTHR SCHEDULER",
        "16 tasks / 12 workers", "Lua slots 1/8", "Native permits 1024/9992", "Runnable 3",
        "Online CPUs 8", "CPU capacity 8.00", "Sampled CPUs 4", "01/P1   1    1 WAIT"}) do
        assert(frame:find(text, 1, true), text)
    end
    for id = 1, 8 do
        local seat = ("%.2d/P%d %3d %4d"):format((id + 1) // 2, 2 - id % 2, id, id % 4)
        assert(frame:find(seat, 1, true), seat)
    end
    local count = #writes
    View.paint(screen, frames, previous, display)
    assert(#writes == count)
    stats.native_active, frames[1].waiting_since = 0, nil
    frame = paint()
    assert(frame:find("Native permits 0/9992", 1, true) and not frame:find("1 WAIT", 1, true))
    display.scheduler = nil
    assert(paint():find("Stats unavailable", 1, true))
    display.threaded, display.mode = false, "LUA COOPERATIVE COROUTINES"
    frame = paint()
    assert(frame:find("LUA SCHEDULER", 1, true) and frame:find("8 live coroutines", 1, true))
end

-- In cooperative mode a player exits at top-out, even when the other
-- player still needs several turns to decide the match.
for _, size in ipairs({compact, narrow}) do
    local screen <close> = View.terminal(output, size, Game)
    local frames, previous = {}, {matches = {}}
    for id = 1, 8 do frames[id] = View.snapshot(game) end
    local display = {mode = "LUA COOPERATIVE COROUTINES", threaded = false,
        winners = {}, completed = 0, latency = 0, now = 1, heartbeat = 1}
    local function expect(label)
        local count = #writes
        View.paint(screen, frames, previous, display)
        assert(#writes == count + 1 and visible(writes[#writes]):find(label .. " ", 1, true), label)
    end
    expect("8 live coroutines")
    frames[1].top_out = 26
    expect("7 live coroutines")
    frames[2].survived = 26
    display.winners[1], display.completed = 2, 1
    expect("6 live coroutines")
    for id = 3, 7 do frames[id].top_out = 5 end
    display.winners[2], display.winners[3], display.completed = 0, 0, 3
    expect("1 live coroutine")
    frames[8].top_out, display.winners[4], display.completed = 5, 0, 4
    expect("0 live coroutines")
end

assert(Game.winner({survived = 44}, {survived = 20}) == nil)
assert(Game.winner({top_out = 43}, {survived = 19}) == nil)
assert(Game.winner({survived = 20}, {top_out = 43}) == nil)
assert(Game.winner({top_out = 26}, {survived = 25}) == nil)
assert(Game.winner({top_out = 26}, {survived = 26}) == 2)
assert(Game.winner({survived = 26}, {top_out = 26}) == 1)
assert(Game.winner({top_out = 43}, {top_out = 44}) == 2)
assert(Game.winner({top_out = 43}, {top_out = 38}) == 1)
assert(Game.winner({top_out = 43}, {top_out = 43}) == 0)
