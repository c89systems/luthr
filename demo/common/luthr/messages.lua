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
    policy_engine={2, 2, 20041728}, fairness={2, 4, 36},
    wakeup_storm={32, 4, 8256}, allocation_churn={2, 2, 31494016},
})[name])
local root = assert(arg[0]:match("^(.*)common/luthr/messages%.lua$"))
local rounds = assert(loadfile(root .. "common/luthr/rounds.lua"))(spawn, clock)
local run = assert(loadfile(root .. name .. "/luthr/" .. name .. ".lua"))(spawn, clock, rounds)
local check = run(warmup[1], warmup[2])
if warmup[3] then assert(check == warmup[3], "wrong warmup checksum") end
local actual = tasks.snapshot().slots
assert(actual == slots, ("requested %d slots, got %d"):format(slots, actual))
local result, elapsed, samples = run(actors, iterations)
local path = os.getenv("BENCH_LATENCY_FILE")
if path and samples then
    local file = assert(io.open(path, "w"))
    for _, ns in ipairs(samples) do assert(file:write(ns, "\n")) end
    assert(file:close())
end
print(result, elapsed)
