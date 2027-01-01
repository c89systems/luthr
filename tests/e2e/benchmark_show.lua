local root, luthr, build = table.unpack(arg)
local Data = dofile(root .. "/demo/show/data.lua")
local Results = assert(loadfile(root .. "/demo/show/results.lua"))(Data,root)
local Show = assert(loadfile(root .. "/demo/show/ansi.lua"))(Data,Results)
local Reports = assert(loadfile(root .. "/demo/show/reports.lua"))(Data,Show,root)
local work = assert(Data.output(Data.command({"mktemp","-d",build .. "/show-data-XXXXXX"})))

local function mkdir(path)
    assert(os.execute(Data.command({"mkdir","-p",path})))
end

local function recording(directory,widths,durations)
    mkdir(directory .. "/demo")
    mkdir(directory .. "/lua")
    durations = durations or {{1001000000},{1009000000},{200000000000},
                              {250000000000},{500000000000}}
    local demos = {}
    for _,name in ipairs(Results.demos) do
        demos[name] = {widths=widths,samples=#durations[1],runtimes=Results.languages,path="demo",status=0}
    end
    Data.write(directory .. "/recording.json",Data.encode({version=1,demos=demos,
        lua_status=0,revision="test",created_utc="2027-01-01 00:00:00 UTC"}))
    Data.write(directory .. "/lua/metadata.json",'{"samples":1}')
    local lua = {"workload,collector,runtime,sample,repetitions,checksum,wall_ns,cpu_ns"}
    for _,name in ipairs(Results.workloads) do
        for _,collector in ipairs(Results.collectors) do
            for _,runtime in ipairs({"luthr","upstream"}) do
                lua[#lua+1] = table.concat({name,collector,runtime,1,1,42,1000,1000},",")
            end
        end
    end
    Data.write(directory .. "/lua/samples.csv",table.concat(lua,"\n") .. "\n")
    local rows = {"runtime\tworkers\tprobes\trounds\tslots\tcpus\tsample\tstatus\tsum\twork_ns\tprobes_per_s\tprocess_s\tuser_s\tsystem_s\tpeak_kib"}
    for _,width in ipairs(widths) do
        for i,runtime in ipairs(Results.languages) do
            for sample,ns in ipairs(durations[i]) do
                rows[#rows+1] = table.concat({runtime,4,100,100,width,width == 1 and "0" or "0,1",sample,0,
                    42,ns,100000000000//ns,.2,.1,.1,1000},"\t")
            end
        end
    end
    Data.write(directory .. "/demo/samples.tsv",table.concat(rows,"\n") .. "\n")
end

local function reduced_capacity(threads)
    -- Run the real scheduler with a smaller ceiling while keeping its affinity.
    local launcher = work .. "/luthr-" .. threads
    Data.write(launcher,"#!/bin/sh\nexec " ..
        Data.command({luthr,"-E","--max-threads",threads,root .. "/demo/common/luthr/slots.lua"}) .. "\n")
    assert(os.execute(Data.command({"chmod","+x",launcher})))
    return launcher
end

local function check()
    local older,newer = work .. "/recordings/01",work .. "/recordings/02"
    recording(older,{1,2})
    recording(newer,{1})
    local record = assert(Results.latest(work .. "/recordings",reduced_capacity(2)))
    assert(record.directory == newer)
    local launcher = reduced_capacity(3)
    if tonumber(Data.output(Data.quote(launcher))) == 2 then
        assert(Results.latest(work .. "/recordings",launcher).directory == older)
    end
    local runs = record.demos.fairness[1].runs
    assert(math.floor(runs.luthr.throughput) == math.floor(runs.go.throughput))
    assert(runs.luthr.throughput > runs.go.throughput)
    assert(runs.rust.throughput == .5)
    assert(Show.value(runs.rust.throughput,"/s",1) == "0.5")

    local even = work .. "/paired"
    recording(even,{1},{{1000000000,9000000000},{4000000000,4000000000},
                        {200000000000,200000000000},{250000000000,250000000000},
                        {500000000000,500000000000}})
    runs = Results.load(even).demos.fairness[1].runs
    assert(runs.luthr.throughput == 20 and runs.go.throughput == 25)

    local default = work .. "/release/benchmarks"
    local cms = work .. "/cms-release/benchmarks/cms"
    mkdir(default)
    mkdir(cms)
    local summary = cms .. "/summary.csv"
    Data.write(summary,"workload,execution_wall_ns\nchurn,1234\n")
    local pages = Reports.pages(default,nil,summary)
    assert(#pages == 1 and pages[1].report.rows[1].actual == 1234)
    assert(pages[1].report.path == Data.relative(summary,root))
    assert(#Reports.pages(default) == 0)

    local conditions = work .. "/conditions"
    mkdir(conditions .. "/scheduler")
    local scheduler = {
        "runtime,workload,collector,slots_requested,native_requested,tasks,iterations,delay_us,wall_ns,upstream_wall_ns"
    }
    for delay=0,100000,5000 do
        scheduler[#scheduler+1] = ("luthr,independent_tables,generational,12,2,512,20000000,%d,1000,2000"):format(delay)
    end
    Data.write(conditions .. "/scheduler/summary.csv",table.concat(scheduler,"\n") .. "\n")
    local found = {}
    pages = Reports.pages(conditions)
    assert(#pages > 1)
    for _, page in ipairs(pages) do
        local frame = table.concat(Reports.view(page,Show.reveal_time).chars)
        for delay in frame:gmatch("delay us (%d+)") do
            assert(not found[delay])
            found[delay] = true
        end
    end
    for delay=0,100000,5000 do assert(found[tostring(delay)]) end

    local embedding = work .. "/summary.tsv"
    local cases = {"case\truntime\toperation\tmode\treaders\troutes\tvaried\tupdates\tmetered\tcollector\trequests_s"}
    for _, test in ipairs({{24,100,150},{45,200,250}}) do
        local id, upstream, measured = table.unpack(test)
        local values = "\tlookup\treuse\t1\t16384\t1\t0\t0\tgenerational\t"
        cases[#cases+1] = id .. "\tupstream" .. values .. upstream
        cases[#cases+1] = id .. "\tluthr" .. values .. measured
    end
    Data.write(embedding,table.concat(cases,"\n") .. "\n")
    pages = Reports.pages(nil,embedding)
    local rows = pages[1].report.rows
    assert(#rows == 2 and rows[1].baseline == 100 and rows[2].baseline == 200)
    local embedded = table.concat(Reports.view(pages[1],Show.reveal_time).chars)
    assert(embedded:find("case 24",1,true) and embedded:find("case 45",1,true))

    if Data.output("command -v script") then
        local parallel = default .. "/parallel"
        mkdir(parallel)
        Data.write(parallel .. "/summary.csv",
            "workload,wall_ns,upstream_wall_ns\nchurn,1000000,2000000\n")
        local report = assert(Reports.pages(default)[1])
        local expected = Reports.view(report,Show.reveal_time):lines()[12]
        local player = Data.command({luthr,"-E",root .. "/animated_demo.lua",
            "--no-intro","--duration","3","--replay",older,"--reports",default})
        local terminal = Data.command({"script","-qefc","stty rows 50 cols 200; exec " ..
            player,"/dev/null"})
        local pipe = assert(io.popen("(sleep .4; printf ' \\t'; sleep .4; printf 'q') | " .. terminal))
        local frames = pipe:read("a")
        local ok = pipe:close()
        assert(ok,frames:sub(-800))
        assert(frames:find(expected,1,true),"saved report did not reveal its bar while paused")
    end
end

local ok, failure = pcall(check)
assert(os.execute(Data.command({"rm","-r","--",work})))
assert(ok,failure)
