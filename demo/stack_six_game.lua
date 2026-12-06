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
    {"###"}, {"##", "##"}, {"#.", "##"}, {"#..", "###"},
    {"##.", ".##"}, {".#.", "###", ".#."}, {"#.#", "###"}, {"####"},
}) do
    pieces[i] = rotations(shape)
end

local Game = {width = width, height = height, pieces = pieces}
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

local function fits(board, rows, shift, y)
    if y + #rows - 1 > height then
        return false
    end
    for i, mask in ipairs(rows) do
        if board[y + i - 1] & (mask << shift) ~= 0 then
            return false
        end
    end
    return true
end

local function landing(board, rows, shift)
    if not fits(board, rows, shift, 1) then
        return nil
    end
    local y = 1
    while fits(board, rows, shift, y + 1) do
        y = y + 1
    end
    return y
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

function Game:choose(piece)
    local candidates, trial = {}, {}
    for rotation, turn in ipairs(pieces[piece]) do
        for x = 1, width + 1 - turn.width do
            local y = landing(self.board, turn.rows, x - 1)
            if y then
                table.move(self.board, 1, height, 1, trial)
                for dy, mask in ipairs(turn.rows) do
                    local row = y + dy - 1
                    trial[row] = trial[row] | (mask << (x - 1))
                end
                local clears = collapse(trial)
                candidates[#candidates + 1] = {
                    x = x, y = y, rotation = rotation,
                    value = evaluate(trial, clears), order = #candidates + 1,
                }
            end
        end
    end
    if #candidates == 0 then
        return nil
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
            return candidates[i]
        end
    end
    return candidates[1]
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

return Game
