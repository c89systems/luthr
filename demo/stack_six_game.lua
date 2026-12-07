local width, height = 10, 22
local full = (1 << width) - 1
local empty = string.rep("0", width)
local population = {[0] = 0}
for mask = 1, full do
    population[mask] = population[mask >> 1] + (mask & 1)
end

local function rotations(shape)
    local cells, turns, seen = {}, {}, {}
    for y, row in ipairs(shape) do
        for x in row:gmatch("()#") do
            cells[#cells + 1] = {x, y}
        end
    end
    for _ = 1, 4 do
        local rows, w, h = {}, 0, 0
        for _, cell in ipairs(cells) do
            local x, y = cell[1], cell[2]
            rows[y] = (rows[y] or 0) | (1 << (x - 1))
            w, h = math.max(w, x), math.max(h, y)
        end
        local key = table.concat(rows, ",")
        if not seen[key] then
            turns[#turns + 1] = {width = w, rows = rows}
            seen[key] = true
        end
        for _, cell in ipairs(cells) do
            cell[1], cell[2] = h + 1 - cell[2], cell[1]
        end
    end
    return turns
end

local pieces = {}
for i, shape in ipairs({
    {"####"},         -- I
    {"##", "##"},     -- O
    {".#.", "###"},   -- T
    {"#..", "###"},   -- J
    {"..#", "###"},   -- L
    {".##", "##."},   -- S
    {"##.", ".##"},   -- Z
}) do
    pieces[i] = rotations(shape)
end

local garbage_color = tostring(#pieces + 1)
local lock_steps = 4
local inputs = {"left", "right", "clockwise", "counterclockwise", "wait"}
local kicks = {0, -1, 1, -2, 2}
local Game = {width = width, height = height, pieces = pieces, lock_steps = lock_steps}
Game.__index = Game

local function clear(game)
    for y = 1, height do
        game.board[y], game.colors[y] = 0, empty
    end
end

function Game.new(seed)
    local game = setmetatable({
        board = {}, colors = {}, bag = {}, rng = seed % 2147483646 + 1,
        moves = 0, lines = 0, score = 0, resets = 0,
    }, Game)
    clear(game)
    return game
end

function Game:random()
    self.rng = self.rng * 48271 % 2147483647
    return self.rng / 2147483647
end

function Game:draw()
    local bag = self.bag
    if #bag == 0 then
        for i = 1, #pieces do
            bag[i] = i
        end
        for i = #bag, 2, -1 do
            local j = math.floor(self:random() * i) + 1
            bag[i], bag[j] = bag[j], bag[i]
        end
    end
    return table.remove(bag)
end

local function fits(board, turn, x, y)
    local rows = turn.rows
    if x < 1 or x + turn.width - 1 > width or y + #rows - 1 > height then
        return false
    end
    for i, mask in ipairs(rows) do
        if board[y + i - 1] & (mask << (x - 1)) ~= 0 then
            return false
        end
    end
    return true
end

local function landing(board, turn, x, y)
    while fits(board, turn, x, y + 1) do
        y = y + 1
    end
    return y
end

function Game:spawn(piece)
    local turn = pieces[piece][1]
    local x = (width - turn.width) // 2 + 1
    if fits(self.board, turn, x, 1) then
        return {x = x, y = 1, rotation = 1, phase = 0, grounded = 0}
    end
end

function Game:landing(piece, pose)
    return landing(self.board, pieces[piece][pose.rotation], pose.x, pose.y)
end

-- Apply one control input followed by the regular gravity clock.
function Game:advance(piece, pose, input)
    local turns = pieces[piece]
    local x, y, rotation = pose.x, pose.y, pose.rotation
    if input == "left" or input == "right" then
        x = x + (input == "left" and -1 or 1)
        if not fits(self.board, turns[rotation], x, y) then return nil end
    elseif input == "clockwise" or input == "counterclockwise" then
        if #turns == 1 then return nil end
        local direction = input == "clockwise" and 1 or -1
        rotation = (rotation - 1 + direction) % #turns + 1
        local placed = false
        for _, kick in ipairs(kicks) do
            if fits(self.board, turns[rotation], x + kick, y) then
                x, placed = x + kick, true
                break
            end
        end
        if not placed then return nil end
    end
    local phase = 1 - pose.phase
    if phase == 0 and fits(self.board, turns[rotation], x, y + 1) then
        y = y + 1
    end
    local grounded = fits(self.board, turns[rotation], x, y + 1) and 0 or pose.grounded + 1
    return {x = x, y = y, rotation = rotation, phase = phase, grounded = grounded}
end

-- Compact occupied rows toward the floor. Apply the same move to both layers.
local function collapse(board, colors)
    local write = height
    for y = height, 1, -1 do
        if board[y] ~= full then
            board[write] = board[y]
            if colors then
                colors[write] = colors[y]
            end
            write = write - 1
        end
    end
    for y = 1, write do
        board[y] = 0
        if colors then
            colors[y] = empty
        end
    end
    return write
end

local function evaluate(board, clears)
    local covered, holes, total, peak = 0, 0, 0, 0
    local depths = {}
    for y = 1, height do
        local row = board[y]
        if covered ~= full then
            local surface = row & ~covered
            if surface ~= 0 then
                local depth = height + 1 - y
                peak = math.max(peak, depth)
                for col = 1, width do
                    if surface & (1 << (col - 1)) ~= 0 then
                        depths[col] = depth
                    end
                end
            end
            covered = covered | row
        end
        total = total + population[covered]
        holes = holes + population[covered & ~row]
    end
    local roughness = 0
    for col = 2, width do
        roughness = roughness + math.abs((depths[col] or 0) - (depths[col - 1] or 0))
    end
    local risk = math.max(0, peak - 15)
    return 7.8 * clears - 0.46 * total - 1.9 * holes - 0.30 * roughness
        - 0.22 * peak - 0.21 * risk * risk
end

local function position_key(x, y, rotation)
    return ((rotation - 1) * width + x - 1) * height + y
end

local function state_key(pose)
    return (position_key(pose.x, pose.y, pose.rotation) * (lock_steps + 1)
        + pose.grounded) * 2 + pose.phase
end

local function score_landing(game, trial, turn, x, y)
    table.move(game.board, 1, height, 1, trial)
    for dy, mask in ipairs(turn.rows) do
        local row = y + dy - 1
        trial[row] = trial[row] | (mask << (x - 1))
    end
    return evaluate(trial, collapse(trial))
end

local function with_actions(candidate)
    local actions = {}
    local node = candidate.node
    while node.parent do
        actions[node.depth] = node.input
        node = node.parent
    end
    return {x = candidate.x, y = candidate.y, rotation = candidate.rotation, actions = actions}
end

function Game:choose(piece, start)
    local candidates, trial, landings = {}, {}, {}
    local queue = {{pose = start, depth = 0}}
    local seen = {[state_key(start)] = true}
    local index = 1
    -- Search through a bounded sequence of inputs. At each position, score
    -- the landing reached by releasing the controls and letting gravity run.
    while index <= #queue do
        local node = queue[index]
        index = index + 1
        local pose = node.pose
        local turn = pieces[piece][pose.rotation]
        local y = landing(self.board, turn, pose.x, pose.y)
        local key = position_key(pose.x, y, pose.rotation)
        if not landings[key] then
            candidates[#candidates + 1] = {x = pose.x, y = y, rotation = pose.rotation,
                value = score_landing(self, trial, turn, pose.x, y),
                order = #candidates + 1, node = node}
            landings[key] = true
        end
        if pose.grounded < lock_steps and node.depth < width + 2 then
            for _, input in ipairs(inputs) do
                local next_pose = self:advance(piece, pose, input)
                if next_pose and not seen[state_key(next_pose)] then
                    seen[state_key(next_pose)] = true
                    queue[#queue + 1] = {pose = next_pose, depth = node.depth + 1,
                        parent = node, input = input}
                end
            end
        end
    end
    table.sort(candidates, function(a, b)
        if a.value == b.value then
            return a.order < b.order
        end
        return a.value > b.value
    end)
    -- Sample only the strongest few moves. A larger score loss is less likely.
    local best, total = candidates[1].value, 0
    local shortlist = math.min(5, #candidates)
    for i = 1, shortlist do
        local candidate = candidates[i]
        local loss = best - candidate.value
        local weight = loss <= 4 and 1 / (i * (1 + loss)) or 0
        total = total + weight
        candidate.cutoff = total
    end
    local choice = self:random() * total
    for i = 1, shortlist do
        if choice < candidates[i].cutoff then
            return with_actions(candidates[i])
        end
    end
    return with_actions(candidates[1])
end

function Game:lock(piece, move)
    local turn = pieces[piece][move.rotation]
    local digit = tostring(piece)
    for dy, mask in ipairs(turn.rows) do
        local y = move.y + dy - 1
        self.board[y] = self.board[y] | (mask << (move.x - 1))
        local row = self.colors[y]
        for dx = 0, turn.width - 1 do
            if mask & (1 << dx) ~= 0 then
                local x = move.x + dx
                row = row:sub(1, x - 1) .. digit .. row:sub(x + 1)
            end
        end
        self.colors[y] = row
    end
    local lines = collapse(self.board, self.colors)
    self.moves = self.moves + 1
    self.lines = self.lines + lines
    self.score = self.score + 1 + 100 * lines * lines
    return lines
end

function Game:reset()
    self.resets = self.resets + 1
    clear(self)
end

function Game:garbage(count)
    for _ = 1, count do
        if self.board[1] ~= 0 then return false end
        local hole = math.floor(self:random() * width) + 1
        table.move(self.board, 2, height, 1)
        table.move(self.colors, 2, height, 1)
        self.board[height] = full ~ (1 << (hole - 1))
        self.colors[height] = string.rep(garbage_color, hole - 1) .. "0"
            .. string.rep(garbage_color, width - hole)
    end
    return true
end

-- A live player still has a chance to equal or pass a toppled opponent's round.
-- Zero means both players topped out on the same round. Nil means keep playing.
function Game.winner(left, right)
    if left.top_out and right.top_out then
        if left.top_out == right.top_out then return 0 end
        return left.top_out > right.top_out and 1 or 2
    end
    if left.top_out and right.survived >= left.top_out then return 2 end
    if right.top_out and left.survived >= right.top_out then return 1 end
end

return Game
