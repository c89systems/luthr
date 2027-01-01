local Data, root = ...
local Results = {}

Results.languages = {"luthr", "go", "rust", "dotnet", "python3"}
Results.demos = {"skynet", "big", "thread_ring", "ping_pong", "bounded_buffer",
    "snapshot", "mandelbrot", "policy_engine", "fairness", "wakeup_storm", "allocation_churn"}
Results.workloads = {"integers", "floating_point", "tables", "closures", "strings",
    "metamethods", "coroutines", "skynet_serial", "protected_calls", "load_chunks",
    "utf8_binary", "buffered_io", "math_library", "module_loading", "calendar",
    "debug_hooks", "allocation_gc", "native_callbacks", "streaming"}
Results.collectors = {"incremental", "generational"}
local default_runtimes = table.concat(Results.languages, " ")

local function complete(rows, count)
    if #rows ~= count then return false end
    local seen = {}
    for _, row in ipairs(rows) do
        local sample = math.tointeger(row.sample)
        if not sample or sample < 1 or sample > count or seen[sample] then return false end
        seen[sample] = true
    end
    return true
end

local function median(rows, key)
    return Data.median(rows, function(row) return Data.positive(row[key]) end)
end

local function load_lua(path)
    local metadata = Data.read(path .. "/metadata.json")
    if not metadata then return {}, 0 end
    local samples = Data.json(metadata).samples
    local result, count, groups = {}, 0, {}
    for _, row in ipairs(Data.table(path .. "/samples.csv")) do
        local key = table.concat({row.workload, row.collector, row.runtime}, "/")
        local group = groups[key] or {}
        group[#group+1], groups[key] = row, group
    end
    for _, workload in ipairs(Results.workloads) do
        for _, collector in ipairs(Results.collectors) do
            local key = workload .. "/" .. collector
            local upstream, luthr = groups[key .. "/upstream"] or {}, groups[key .. "/luthr"] or {}
            if complete(upstream, samples) and complete(luthr, samples) then
                local expected, comparable = upstream[1], true
                local measures = {}
                for i, group in ipairs({upstream, luthr}) do
                    for _, row in ipairs(group) do
                        comparable = comparable and row.repetitions == expected.repetitions and
                            row.checksum == expected.checksum
                    end
                    local wall, cpu = median(group, "wall_ns"), median(group, "cpu_ns")
                    comparable = comparable and wall and cpu
                    measures[i] = {wall=wall, cpu=cpu}
                end
                if comparable then result[key], count = measures, count+1 end
            end
        end
    end
    return result, count
end

local function measurement(rows, unit, tails, count)
    local wall = median(rows, "work_ns")
    local cpu = Data.median(rows, function(row)
        local user, system = tonumber(row.user_s), tonumber(row.system_s)
        if user and system then return (user+system)*1e9 end
    end)
    local rss = median(rows, "peak_kib")
    local throughput = Data.median(rows, function(row)
        local units, ns = Data.positive(row[unit]), Data.positive(row.work_ns)
        if units and ns then return units*1e9/ns end
    end)
    if not wall or not cpu or not rss or not throughput then return end
    local p99
    if complete(tails, count) then
        p99 = Data.median(tails, function(row)
            if row.status == "0" and (tonumber(row.rounds) or 0) >= 100 then
                return Data.positive(row.p99_ns)
            end
        end)
    end
    return {wall=wall, cpu=cpu, rss=rss, throughput=throughput, p99=p99}
end

local function load_demo(path, spec)
    local rows, fields = Data.table(path .. "/samples.tsv", "\t")
    local tails = Data.table(path .. "/latency.tsv", "\t")
    local answer, rate, parameters = nil, "units_per_s", {}
    for i, key in ipairs(fields) do
        if key == "slots" then
            for j=2,i-1 do parameters[#parameters+1] = fields[j] end
        elseif key == "status" then answer = fields[i+1]
        elseif key == "work_ns" then rate = fields[i+1]
        end
    end
    local unit = rate:gsub("_per_s$", "")
    local result = {}
    for _, width in ipairs(spec.widths) do
        local demo = {inputs="", cpus="—", unit=unit .. "/s",
                      runs={}, failed={}, samples=spec.samples}
        local first, identity, matches, groups, round = nil, nil, true, {}, {}
        for _, row in ipairs(rows) do
            if tonumber(row.slots) == width then
                first = first or row
                local name = row.runtime
                local list = groups[name] or {}
                list[#list+1], groups[name] = row, list
                if row.status == "0" then
                    local values = {row.cpus, assert(row[answer])}
                    for _, key in ipairs(parameters) do values[#values+1] = row[key] end
                    local fingerprint = table.concat(values, "\0")
                    identity = identity or fingerprint
                    matches = matches and (identity == fingerprint)
                end
            end
        end
        for _, row in ipairs(tails) do
            if tonumber(row.slots) == width then
                local list = round[row.runtime] or {}
                list[#list+1], round[row.runtime] = row, list
            end
        end
        if first then
            local inputs = {}
            for _, key in ipairs(parameters) do
                inputs[#inputs+1] = first[key] .. " " .. key:gsub("_", " ")
            end
            demo.inputs, demo.cpus = table.concat(inputs, " / "), first.cpus
        end
        for _, name in ipairs(spec.runtimes) do
            local group = groups[name] or {}
            local valid = matches and identity and complete(group, spec.samples)
            for _, row in ipairs(group) do valid = valid and row.status == "0" end
            if valid then demo.runs[name] = measurement(group, unit, round[name] or {}, spec.samples) end
            if not demo.runs[name] then demo.failed[name] = true end
        end
        result[width] = demo
    end
    return result
end

function Results.load(directory)
    local path = directory .. "/recording.json"
    local manifest = Data.read(path)
    if not manifest then error("cannot read " .. Data.relative(path,root),0) end
    local info = Data.json(manifest)
    assert(info.version == 1, "unsupported benchmark recording version")
    local data = {directory=directory, info=info, demos={}, widths={}}
    local widths = {}
    for _, name in ipairs(Results.demos) do
        local spec = assert(info.demos[name], "missing demo " .. name)
        data.demos[name] = load_demo(directory .. "/" .. spec.path, spec)
        for width in pairs(data.demos[name]) do widths[width] = true end
    end
    for width in pairs(widths) do data.widths[#data.widths+1] = width end
    table.sort(data.widths)
    data.lua, data.lua_count = load_lua(directory .. "/lua")
    return data
end

local function output(arguments)
    return assert(Data.output(Data.command(arguments)), arguments[1] .. " failed")
end

local function cpu_list()
    local allowed = assert(Data.read("/proc/self/status")):match("Cpus_allowed_list:%s*([^\n]+)")
    local cpus = {}
    for range in assert(allowed):gmatch("[^,]+") do
        local first, last = range:match("^(%d+)%-(%d+)$")
        first = tonumber(first or range)
        for cpu=first,tonumber(last) or first do cpus[#cpus+1] = cpu end
    end
    return cpus
end

local function default_slots(luthr)
    local slots = math.tointeger(output({"env","-u","LD_PRELOAD","-u","LD_LIBRARY_PATH",
        luthr,"-E","--max-threads","4",root .. "/demo/common/luthr/slots.lua"}))
    assert(slots and slots >= 1 and slots <= 3,"invalid benchmark scheduler capacity")
    return slots == 1 and "1" or "1 " .. slots
end

local function variables(name, fallback)
    local result = {}
    for token in (os.getenv(name) or fallback):gmatch("%S+") do result[#result+1] = token end
    return result
end

local function demo_runtimes(name)
    return variables(name:upper() .. "_RUNTIMES", os.getenv("BENCH_RUNTIMES") or default_runtimes)
end

local function demo_widths(name, defaults)
    return variables(name:upper() .. "_SLOTS", defaults)
end

local function valid_unique(values, allowed)
    local seen = {}
    if #values == 0 then return false end
    for _, value in ipairs(values) do
        if not allowed(value) or seen[value] then return false end
        seen[value] = true
    end
    return true
end

local function measure(arguments, env, log)
    local command = Data.command(arguments)
    Data.write(log, command .. "\n")
    local runner = {"env", "-u", "LD_PRELOAD", "-u", "LD_LIBRARY_PATH"}
    for key, value in pairs(env) do runner[#runner+1] = key .. "=" .. value end
    local ok, reason, status = os.execute(Data.command(runner) .. " " .. command ..
        " </dev/null >>" .. Data.quote(log) .. " 2>&1")
    return ok and 0 or (reason == "signal" and 128+status or status)
end

local function dotnet_policy()
    local policy = os.getenv("DOTNET_ROLL_FORWARD")
    local installed = Data.output("dotnet --list-runtimes 2>/dev/null") or ""
    local newer = false
    for major in installed:gmatch("Microsoft%.NETCore%.App (%d+)%.") do
        if tonumber(major) == 10 then return policy end
        newer = newer or tonumber(major) > 10
    end
    assert(newer, "the .NET benchmarks need Microsoft.NETCore.App 10.x or newer (dotnet --list-runtimes)")
    return policy and policy ~= "" and policy or "Major"
end

function Results.capture(args, progress)
    local cpus = cpu_list()
    assert(#cpus > 0, "no CPUs available")
    local directory = args.output
    local env = {BENCH_RUNTIMES=os.getenv("BENCH_RUNTIMES") or default_runtimes,
        BENCH_SLOTS=os.getenv("BENCH_SLOTS") or default_slots(args.luthr),
        BENCH_SAMPLES=os.getenv("BENCH_SAMPLES") or tostring(args.samples)}
    local supported, specs, uses_dotnet = {}, {}, false
    for _, runtime in ipairs(Results.languages) do supported[runtime] = true end
    for _, name in ipairs(Results.demos) do
        local prefix = name:upper()
        local runtimes = demo_runtimes(name)
        local widths = demo_widths(name,env.BENCH_SLOTS)
        local samples = math.tointeger(os.getenv(prefix .. "_SAMPLES") or env.BENCH_SAMPLES)
        assert(samples and samples >= 1 and samples <= 9999 and
            valid_unique(runtimes, function(runtime) return supported[runtime] end) and
            valid_unique(widths, function(w) return w:match("^[1-9]%d*$") and tonumber(w) <= #cpus end),
            "invalid samples, CPU budgets, or runtimes for " .. name)
        for i, width in ipairs(widths) do widths[i] = tonumber(width) end
        for _, runtime in ipairs(runtimes) do uses_dotnet = uses_dotnet or runtime == "dotnet" end
        specs[name] = {widths=widths, samples=samples, runtimes=runtimes}
    end
    if uses_dotnet then env.DOTNET_ROLL_FORWARD = dotnet_policy() end
    local digests = {}
    for _, path in ipairs({args.lua, args.luthr, args.upstream, args.clock, args.library,
                           args.reference_library}) do
        local sum = Data.output(Data.command({"sha256sum","--",path}) .. " 2>/dev/null")
        if not sum then error("cannot read benchmark executable or library " .. Data.relative(path,root),0) end
        digests[path:match("[^/]+$")] = assert(sum:match("^%x+"))
    end
    assert(os.execute(Data.command({"mkdir", "-p", "--", directory})))
    local out = output({"mktemp", "-d", directory .. "/" .. os.date("!%Y%m%dT%H%M%SZ") .. "-XXXXXX"})
    local display = Data.relative(out,root)
    local meta = {version=1, created_utc=os.date("!%Y-%m-%d %H:%M:%S UTC"),
        revision=output({"git", "-C", root, "rev-parse", "--short", "HEAD"}),
        dirty_worktree=Data.output(Data.command({"git", "-C", root, "status", "--porcelain"})) ~= "",
        target=args.target, config=args.config, lua_samples=args.samples,
        lua_cpu=cpus[1], lua_work_divisor=args.lua_work_divisor, artifact_sha256=digests,
        dotnet_roll_forward=env.DOTNET_ROLL_FORWARD or "", demos={}}
    progress(0, "Upstream Lua comparison", display)
    meta.lua_status = measure({args.cmake, "-Dupstream=" .. args.upstream, "-Dluthr=" .. args.lua,
        "-Dscript=" .. root .. "/tests/e2e/benchmark.lua", "-Dmodule_dir=" .. args.clock:match("^(.*)/"),
        "-Drunner=taskset;-c;" .. cpus[1], "-Dtarget=" .. args.target, "-Dconfig=" .. args.config,
        "-Dsamples=" .. args.samples, "-Dwarmups=" .. args.warmups,
        "-Dwork_divisor=" .. args.lua_work_divisor, "-Dpaired=ON", "-Doutput_dir=" .. out .. "/lua",
        "-P", root .. "/tests/e2e/BenchmarkLua.cmake"},
        {GLIBC_TUNABLES="glibc.pthread.stack_cache_size=0"}, out .. "/lua.log")
    for i, name in ipairs(Results.demos) do
        progress(i, name:gsub("_", " "):gsub("(%a)(%w*)", function(a, b) return a:upper() .. b end), display)
        local demo_dir, log = out .. "/" .. name, out .. "/" .. name .. ".log"
        local spec = specs[name]
        spec.status = measure({"bash", root .. "/demo/" .. name .. "/run.sh",
            args.luthr, args.clock, demo_dir}, env, log)
        local path = (Data.read(log) or ""):match("\n[^\n]* results: ([^\r\n]+)")
        spec.path = path and path:sub(1, #out+1) == out .. "/" and path:sub(#out+2) or name
        meta.demos[name] = spec
    end
    Data.write(out .. "/recording.json", Data.encode(meta) .. "\n")
    return Results.load(out)
end

function Results.success(data)
    if data.lua_count ~= #Results.workloads * #Results.collectors or data.info.lua_status ~= 0 then return false end
    for _, name in ipairs(Results.demos) do
        local lanes = data.demos[name]
        if data.info.demos[name].status ~= 0 or not next(lanes) then return false end
        for _, demo in pairs(lanes) do
            if not next(demo.runs) or next(demo.failed) then return false end
        end
    end
    return true
end

local function covers(record, required)
    for name, spec in pairs(required) do
        for _, width in ipairs(spec.widths) do
            local lane = record.demos[name][tonumber(width)]
            if not lane then return false end
            for _, runtime in ipairs(spec.runtimes) do
                if not lane.runs[runtime] then return false end
            end
        end
    end
    return true
end

function Results.latest(directory,luthr)
    local found = Data.output(Data.command({"find",directory,"-mindepth","2","-maxdepth","2",
        "-name","recording.json","-type","f","-printf","%h\\0"}) .. " 2>/dev/null") or ""
    local candidates = {}
    for path in found:gmatch("[^%z]+") do candidates[#candidates+1] = path end
    if #candidates == 0 then return end
    table.sort(candidates, function(a,b) return a>b end)
    local required = {}
    local slots = os.getenv("BENCH_SLOTS") or default_slots(luthr)
    for _, name in ipairs(Results.demos) do
        required[name] = {widths=demo_widths(name,slots), runtimes=demo_runtimes(name)}
    end
    for _, path in ipairs(candidates) do
        local ok, record = pcall(Results.load,path)
        if ok and Results.success(record) and covers(record, required) then return record end
    end
end

return Results
