local source = arg[0]:match("^(.*[/\\])") or ""
local Game = dofile(source .. "stack_six_game.lua")
local directory, seed, count, delay = arg[1], tonumber(arg[2]), tonumber(arg[3]), tonumber(arg[4])
local targets, batches = {}, {}

for id = 1, 6 do
    targets[id] = assert(io.open(directory .. "/board-" .. id, "w"))
    local randomizer = Game.new(seed + 104729 * id)
    local pieces = {}
    for i = 1, count do pieces[i] = randomizer:draw() end
    batches[id] = table.concat(pieces)
end

for id = 2, 6 do
    assert(targets[id]:write(batches[id], "\n"))
    assert(targets[id]:close())
end

local delayed <close> = targets[1]
assert(delayed:write(batches[1]:sub(1, 1), "+\n"))
assert(delayed:flush())
do
    local request <close> = assert(io.open(directory .. "/next", "r"))
    assert(request:read("l") == "next")
end
os.sleep(delay)
assert(delayed:write(batches[1]:sub(2), "\n"))
