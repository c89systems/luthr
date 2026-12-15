local leaves, slots, batch, clock_path = ...
leaves, slots, batch = tonumber(leaves), tonumber(slots), tonumber(batch)
assert(leaves and tostring(leaves):match("^10*$") and leaves <= 1000000, "invalid leaf count")
assert(batch and batch > 0 and 10 % batch == 0, "root batch must divide 10")
local monotonic = assert(package.loadlib(clock_path, "luaopen_compat_fixture"))().monotonic
local tasks = require("luthr.tasks")
local spawn, channel = coroutine.spawn, coroutine.channel

local node
local function branch(first, size, width)
    local replies = channel(0)
    local step = size // 10
    local sum = 0
    for start = 0, 9, width do
        for i = start, start + width - 1 do
            spawn(node, replies, first + i * step, step, 10)
        end
        for _ = 1, width do
            sum = sum + replies:recv()
        end
    end
    return sum
end

function node(parent, first, size, width)
    if size == 1 then
        parent:send(first)
        return
    end
    -- A failed detached task would otherwise leave its parent waiting forever.
    local ok, sum = pcall(branch, first, size, width)
    if not ok then
        io.stderr:write("Skynet worker failed: ", tostring(sum), "\n")
        os.exit(1)
    end
    parent:send(sum)
end

local function run(size)
    local root = channel(0)
    local start = monotonic()
    spawn(node, root, 0, size, batch)
    local result = root:recv()
    local elapsed = monotonic() - start
    assert(result == size * (size - 1) // 2, "wrong Skynet sum")
    return result, elapsed
end

run(1000)
local actual = tasks.snapshot().slots
assert(actual == slots, ("requested %d slots, got %d"):format(slots, actual))
print(run(leaves))
