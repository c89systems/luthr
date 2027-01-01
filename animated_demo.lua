#!/usr/bin/env luthr
-- Run with Luthr. The benchmark runners are idle during ANSI playback.
local source = arg[0]:match("^(.*[/])") or "./"
local modules = source .. "demo/show/"
local Data = dofile(modules .. "data.lua")
local function absolute(path)
    return assert(Data.output(Data.command({"realpath","-m","--",path})), "cannot resolve " .. path)
end
local root = absolute(source)
local Results = assert(loadfile(modules .. "results.lua"))(Data,root)
local Show = assert(loadfile(modules .. "ansi.lua"))(Data,Results)
local Logo = assert(loadfile(modules .. "logo.lua"))(Data,root)
local Reports = assert(loadfile(modules .. "reports.lua"))(Data,Show,root)

local usage = [[
Luthr benchmark show (200×50 truecolor terminal)
Usage: luthr animated_demo.lua [--replay RECORDING | --recapture | --capture-only] [options]

  --recapture              Collect fresh measurements before playback
  --capture-only           Collect fresh measurements without playback
  --reports DIRECTORY      Saved reports to browse with Tab (default: benchmarks under the build directory)
  --embed-report FILE      Select an embedding summary.tsv
  --no-intro               Start at the dashboard
  --frame dashboard|intro Write one 200×50 ANSI frame; dashboard requires --replay
  --at SECONDS             Position for a single frame (default 4)
  --duration SECONDS       Stop playback after this interval
  --build-dir DIRECTORY    Prepared CMake build (default build/release)
  --output DIRECTORY       Where to save new recordings
  --samples N              Lua samples per lane (default BENCH_SAMPLES or 3)
  --warmups N              Lua warmups per runtime (default 2)
  --lua-work-divisor N     Reduce supported Lua workloads
]]

local function arguments()
    local options = {build_dir=root .. "/build/release", cmake="cmake", target="x86_64-linux-gnu",
        config="Release", samples=os.getenv("BENCH_SAMPLES") or 3, warmups=2,
        lua_work_divisor=os.getenv("BENCH_SHOW_LUA_DIVISOR") or 1, duration=0, at=4}
    local switches = {["capture-only"]=true, recapture=true, ["no-intro"]=true}
    local valued = {replay=true,reports=true,["embed-report"]=true,frame=true,
        cmake=true,["build-dir"]=true,target=true,config=true,luthr=true,library=true,
        clock=true,lua=true,upstream=true,["reference-library"]=true,output=true,
        duration=true,at=true,samples=true,warmups=true,["lua-work-divisor"]=true}
    local i = 1
    while i <= #arg do
        if arg[i] == "--help" or arg[i] == "-h" then return end
        local name = arg[i]:match("^%-%-(.+)$")
        assert(name and (switches[name] or valued[name]), "unknown option " .. arg[i])
        local key = name:gsub("-","_")
        if switches[name] then
            options[key],i = true,i+1
        else
            options[key],i = assert(arg[i+1],"missing value for " .. arg[i]),i+2
        end
    end
    assert(not (options.replay and (options.capture_only or options.recapture)), "choose capture or replay")
    if options.frame then
        assert(options.frame == "intro" or options.frame == "dashboard", "unknown frame type")
        assert(options.frame == "intro" or options.replay, "--frame dashboard requires --replay")
        assert(not (options.recapture or options.capture_only), "--frame only supports playback")
    end
    for _, name in ipairs({"samples","warmups","lua_work_divisor","duration","at"}) do
        local number = tonumber(options[name])
        local limited = name == "samples" or name == "warmups" or name == "lua_work_divisor"
        assert(number and number >= 0 and number < math.huge and
            (not limited or math.tointeger(number)), "invalid " .. name)
        options[name] = number
    end
    assert(options.samples >= 1 and options.lua_work_divisor >= 1, "samples and divisor must be positive")
    if not options.replay and not options.frame then
        local build = absolute(options.build_dir)
        local defaults = {luthr=build .. "/luthr", lua=build .. "/tests/e2e/benchmark_luthr",
            upstream=build .. "/tests/e2e/benchmark_upstream", clock=build .. "/tests/e2e/compat_fixture.so",
            library=build .. "/libluthr.so.0", output=build .. "/benchmarks/show",
            reference_library=build .. "/tests/e2e/libupstream_lua_reference.so"}
        for name,path in pairs(defaults) do options[name] = absolute(options[name] or path) end
    end
    if not options.reports then
        local build = absolute(options.build_dir)
        local parent, name = build:match("^(.*)/([^/]+)$")
        options.reports = build .. "/benchmarks"
        if parent then
            options.cms_report = parent .. "/cms-" .. name .. "/benchmarks/cms/summary.csv"
        end
    end
    for _,name in ipairs({"replay","reports","embed_report"}) do
        if options[name] then options[name] = absolute(options[name]) end
    end
    return options
end

local function intro(screen)
    local steps = Logo.sequence()
    local duration = .36
    for _,step in ipairs(steps) do duration = duration+step.duration end
    local started = Show.now()
    while true do
        local elapsed = Show.now()-started
        screen:draw(Show.intro(Logo.render(steps,elapsed),math.min(1,elapsed/duration)))
        if elapsed > duration+.65 then return true end
        local keys = screen:input(33)
        if keys:lower():find("q",1,true) then return false end
        if keys:find("[ \n\r]") then return true end
    end
end

local function cycle(index,delta,length)
    return (index+delta-1)%length+1
end

local function play(screen,record,options,pages)
    local widths = #record.widths>0 and record.widths or {1}
    local width,page = #widths,1
    local reports = false
    local started = Show.now()
    local last_cycle,paused = started,nil
    while true do
        local now = Show.now()
        if options.duration > 0 and now-started >= options.duration then return end
        local time = paused or now
        local elapsed = time-last_cycle
        if elapsed>9 and not paused then
            last_cycle,elapsed = now,0
            if reports then page = cycle(page,1,#pages)
            else width = cycle(width,1,#widths) end
        end
        local canvas = reports and Reports.view(pages[page],elapsed) or
            Show.dashboard(record,widths[width],elapsed,paused~=nil,(time-started)//4,#pages>0)
        screen:draw(canvas)
        local keys = screen:input(75):lower()
        for key in keys:gmatch(".") do
            local refresh = true
            if key == "q" then return
            elseif key == " " then
                if paused then
                    last_cycle,paused = last_cycle+Show.now()-paused,nil
                else
                    paused = Show.now()
                end
                refresh = false
            elseif key == "\t" and #pages>0 then
                reports = not reports
            elseif key == "h" or key == "l" then
                local step = key == "l" and 1 or -1
                if reports then page = cycle(page,step,#pages)
                else width = cycle(width,step,#widths) end
            else
                refresh = false
            end
            if refresh then
                last_cycle = Show.now()
                if paused then
                    paused = last_cycle
                    last_cycle = paused - Show.reveal_time
                end
            end
        end
    end
end

local function completion(record)
    local directory = Data.relative(record.directory,root)
    print("Recording: " .. directory)
    if Results.success(record) then return 0 end
    io.stderr:write("Capture has incomplete results. See the failed series and runner logs in ",
                   directory,".\n")
    return 1
end

local function interactive(record,options,pages)
    local screen <close> = Show.screen()
    while true do
        local cols,rows = screen:size()
        if cols>=Show.width and rows>=Show.height then break end
        screen:draw(Show.canvas())
        if screen:input(150):lower():find("q",1,true) then return end
    end
    if not options.no_intro and not intro(screen) then return end
    record = record or Results.capture(options,function(index,title,path)
        screen:draw(Show.progress(index,title,path))
    end)
    play(screen,record,options,pages)
    return record
end

local function main()
    local options = arguments()
    if not options then io.write(usage); return 0 end
    local record
    if options.replay then
        record = Results.load(options.replay)
    elseif not (options.frame or options.recapture or options.capture_only) then
        record = Results.latest(options.output,options.luthr)
    end
    if options.frame then
        local canvas = options.frame == "intro" and Show.intro(Logo.render(Logo.sequence(),options.at),1)
            or Show.dashboard(record,record.widths[#record.widths] or 1,options.at,false,0,false)
        io.write(table.concat(canvas:lines(),"\27[0m\n"),"\27[0m\n")
        return 0
    end
    if options.capture_only then
        record = Results.capture(options,function(index,title,path)
            print(("[%02d/%02d] %s  %s"):format(index+1,#Results.demos+1,title,path))
            io.stdout:flush()
        end)
    else
        record = interactive(record,options,Reports.pages(options.reports,options.embed_report,options.cms_report))
    end
    return record and completion(record) or 0
end

local ok,result = pcall(main)
if not ok then
    local message = tostring(result)
    if message:find("interrupted!",1,true) then os.exit(130,true) end
    io.stderr:write("animated_demo: ",message,"\n")
    os.exit(2,true)
end
os.exit(result,true)
