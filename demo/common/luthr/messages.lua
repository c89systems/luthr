local name, actors, slots, iterations, clock_path = ...
actors, slots, iterations = tonumber(actors), tonumber(slots), tonumber(iterations)
local clock = assert(package.loadlib(clock_path, "luaopen_compat_fixture"))().monotonic
local tasks = require("luthr.tasks")

-- A detached error must fail the process even if the coordinator is blocked.
local function worker(fn, ...)
    local ok, err = pcall(fn, ...)
    if not ok then
        io.stderr:write("Worker failed: ", tostring(err), "\n")
        os.exit(1)
    end
end

local function spawn(fn, ...)
    coroutine.spawn(worker, fn, ...)
end

local warmup = assert(({
    big={10, 1000}, thread_ring={31, 1000}, ping_pong={2, 1000},
    bounded_buffer={2, 1000}, snapshot={2, 2}, mandelbrot={32, 128},
})[name])
local root = assert(arg[0]:match("^(.*)common/luthr/messages%.lua$"))
local run = assert(loadfile(root .. name .. "/luthr/" .. name .. ".lua"))(spawn, clock)
run(warmup[1], warmup[2])
local actual = tasks.snapshot().slots
assert(actual == slots, ("requested %d slots, got %d"):format(slots, actual))
print(run(actors, iterations))
