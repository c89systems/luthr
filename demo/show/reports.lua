local Data, Show, repository = ...
local Reports = {}
local palette = Show.palette
local rows_per_page, label_width = 36, 100

local formats = {
    {"Host pool", "parallel/summary.csv", "wall_ns", "upstream_wall_ns"},
    {"Scheduler", "scheduler/summary.csv", "wall_ns", "upstream_wall_ns"},
    {"Native modules", "native/summary.csv", "wall_ns", "upstream_wall_ns"},
    {"PSLog", "pslog/summary.csv", "wall_ns", "upstream_wall_ns"},
    {"GC comparison", "gc/summary.csv", "wall_ns"},
    {"Scale", "scale/scaling.csv", "wall_ns"},
    {"CMS phases", "cms/summary.csv", "execution_wall_ns"},
    {"Lua applications", "performance-gate/apps/summary.csv", "wall_ns", "upstream_wall_ns"},
}
local dimensions = {"case","axis","workload","collector","automatic_gc","gc","mode","build","workers",
    "slots_requested","native_requested","slots","tasks","iterations","delay_us","operation",
    "readers","routes","varied","updates","metered"}
local bare = {workload=true, operation=true, collector=true}

local function wrap(parts)
    local lines, line = {}, ""
    for _, part in ipairs(parts) do
        if line ~= "" then
            local joined = line .. "  ·  " .. part
            if utf8.len(joined) <= label_width then
                part = joined
            else
                lines[#lines+1] = line
            end
        end
        local split = utf8.offset(part,label_width+1)
        while split and split <= #part do
            lines[#lines+1] = part:sub(1,split-1)
            part = part:sub(split)
            split = utf8.offset(part,label_width+1)
        end
        line = part
    end
    lines[#lines+1] = line
    return lines
end

local function label(row)
    local key, display = {}, {}
    for _, name in ipairs(dimensions) do
        local value = row[name]
        if value and value ~= "" then
            key[#key+1] = name .. "=" .. value
            display[#display+1] = bare[name] and (value:gsub("_"," ")) or
                name:gsub("_"," ") .. " " .. value
        end
    end
    return table.concat(key,"\0"),wrap(display)
end

local function report_file(title,path,field,reference,higher)
    local modified = tonumber(Data.output(Data.command({"stat","-c","%Y","--",path}) .. " 2>/dev/null"))
    if not modified then return end
    local groups, order, rows = {}, {}, {}
    for _, row in ipairs(Data.table(path,path:match("%.tsv$") and "\t" or ",")) do
        local key, display = label(row)
        local entry = {label=display, runtime=row.runtime or row.build or row.mode or "luthr",
                       actual=Data.positive(row[field])}
        if reference then
            if row.runtime ~= "upstream" then
                entry.baseline = Data.positive(row[reference])
                rows[#rows+1] = entry
            end
        elseif row.runtime then
            local series = groups[key]
            if not series then
                series = {order={}}
                groups[key],order[#order+1] = series,key
            end
            if not series[row.runtime] then
                series[row.runtime],series.order[#series.order+1] = {},row.runtime
            end
            local list = series[row.runtime]
            list[#list+1] = entry
        else
            rows[#rows+1] = entry
        end
    end
    for _, key in ipairs(order) do
        local series = groups[key]
        local upstream = series.upstream or {}
        for _, name in ipairs(series.order) do
            local entries = series[name]
            for _, entry in ipairs(entries) do
                if name ~= "upstream" or not series.luthr or #series.luthr ~= #entries then
                    if name ~= "upstream" and #entries == 1 and #upstream == 1 then
                        entry.baseline = upstream[1].actual
                    end
                    rows[#rows+1] = entry
                end
            end
        end
    end
    if #rows == 0 then return end
    return {title=title,path=Data.relative(path,repository),higher=higher,rows=rows,
            modified=os.date("!%Y-%m-%d %H:%M UTC",modified)}
end

function Reports.pages(root, embedding, cms)
    local reports,pages = {},{}
    if root then
        for _, format in ipairs(formats) do
            local title,relative,value,reference = table.unpack(format)
            local report = relative == "cms/summary.csv" and cms and
                report_file(title,cms,value,reference) or
                report_file(title,root .. "/" .. relative,value,reference)
            if report then reports[#reports+1] = report end
        end
        if not embedding then
            embedding = Data.output("find " .. Data.quote(root .. "/embed") ..
                " -mindepth 2 -maxdepth 2 -name summary.tsv -type f 2>/dev/null | LC_ALL=C sort -r | head -n 1")
            if embedding == "" then embedding = nil end
        end
    end
    if embedding then
        local report = report_file("C embedding",embedding,"requests_s",nil,true)
        if report then reports[#reports+1] = report end
    end
    for _, report in ipairs(reports) do
        local page
        for i, row in ipairs(report.rows) do
            local height = #row.label
            if page and height <= rows_per_page and #page.lines+height > rows_per_page then
                page = nil
            end
            for _, line in ipairs(row.label) do
                if not page or #page.lines == rows_per_page then
                    page = {report=report,start=i,lines={}}
                    pages[#pages+1] = page
                end
                local previous = page.lines[#page.lines]
                page.lines[#page.lines+1] = {index=i,text=line,measure=not previous or previous.index~=i}
                page.last = i
            end
        end
    end
    return pages
end

function Reports.view(page,elapsed)
    local report,start = page.report,page.start
    local canvas = Show.canvas()
    Show.framing(canvas)
    canvas:text(4,2," SAVED REPORT ",palette.bg,palette.cyan,true)
    canvas:text(20,2,report.title:upper(),palette.text,nil,true)
    canvas:text(4,4,report.path,palette.muted,nil,false,Show.width-8)
    canvas:text(4,5,"Source file modified " .. report.modified .. "   •   Separate recording from the main dashboard",palette.muted)
    canvas:text(160,2,("CASE  %03d–%03d / %03d"):format(start,page.last,#report.rows),palette.green,nil,true)
    Show.rule(canvas,4,7,Show.width-8)
    local unit,divisor = report.higher and "/s" or "ms",report.higher and 1 or 1e6
    canvas:text(5,9,"WORKLOAD AND RUN CONDITIONS",palette.cyan,nil,true)
    canvas:text(107,9,("RUNTIME     RESULT (%s)     LUA REFERENCE"):format(unit),palette.cyan,nil,true)
    canvas:text(156,9,"SPEEDUP   /   LUA AT CENTER",palette.cyan,nil,true)
    for index, line in ipairs(page.lines) do
        local row, y = report.rows[line.index],10+index
        canvas:fill(3,y,194,1,line.index%2 == 1 and palette.alt or palette.panel)
        canvas:text(5,y,line.text,palette.text,nil,false,label_width)
        if line.measure then
            canvas:text(107,y,row.runtime == "upstream" and "Lua" or row.runtime:upper(),palette.muted,nil,false,10)
            canvas:text(119,y,row.actual and Show.value(row.actual,unit,divisor) or "—",palette.text,nil,true)
            if row.actual and row.baseline then
                canvas:text(135,y,Show.value(row.baseline,unit,divisor),palette.muted)
                local ratio = report.higher and row.actual/row.baseline or row.baseline/row.actual
                local length = math.min(12,math.abs(math.log(ratio,2))*6)
                canvas:text(166,y,"│",palette.text)
                if length > 0 then
                    local reveal = Show.ease((elapsed-(index-1)*.018)/.9)
                    if ratio>1 then
                        Show.bar(canvas,167,y,12,length/12,reveal,palette.cyan)
                    else
                        local cells = math.ceil(length*reveal)
                        canvas:fill(166-cells,y,cells,1,palette.pink)
                    end
                end
                canvas:text(182,y,("%.2f×"):format(ratio),ratio>=1 and palette.cyan or palette.pink,nil,false,14)
            end
        end
    end
    canvas:text(4,48,"←/→ Page   TAB Main dashboard   SPACE Pause   Q Quit",palette.text,nil,true)
    canvas:text(4,49,"Lua reference follows the source report's runner and CPU budget. Blank comparisons have no matched Lua reference.",palette.muted)
    return canvas
end

return Reports
