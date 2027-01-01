local Data, Results = ...
local Show = {}
local W, H = 200, 50
local BG, PANEL, ALT, TRACK, DIVIDER = 0x070c18, 0x0d1728, 0x101d31, 0x1b2c42, 0x283e56
local TEXT, MUTED, CYAN, GREEN, ORANGE, PINK, INK =
    0xe2effb, 0x8ca6c0, 0x42ecff, 0x53f2ae, 0xffa85b, 0xff76a6, 0x061926
local ordered = Results.languages
local colors = {luthr=CYAN, go=GREEN, rust=ORANGE, dotnet=0xc194ff, python3=PINK}
local labels = {luthr="LUTHR", go="GO", rust="RUST", dotnet=".NET", python3="PYTHON"}
local bold_bit = 1<<48

Show.width, Show.height = W, H
Show.metrics = {
    {"wall", "TIMED WALL", "ms", false, 1e6}, {"cpu", "PROCESS CPU", "ms", false, 1e6},
    {"throughput", "THROUGHPUT", "/s", true, 1}, {"rss", "PEAK RSS", "MiB", false, 1024},
    {"p99", "ROUND P99", "ms", false, 1e6},
}
Show.palette = {bg=BG, panel=PANEL, alt=ALT, track=TRACK, text=TEXT, muted=MUTED,
                cyan=CYAN, green=GREEN, orange=ORANGE, pink=PINK, ink=INK}

local function style(fg, bg, bold)
    return (fg<<24) | bg | (bold and bold_bit or 0)
end

local function color(code)
    return code>>16&255, code>>8&255, code&255
end

local function sgr(code)
    local r,g,b = color(code>>24)
    local u,v,w = color(code)
    return ("\27[%d;38;2;%d;%d;%d;48;2;%d;%d;%dm")
        :format(code&bold_bit ~= 0 and 1 or 22,r,g,b,u,v,w)
end

local function lerp(a, b, t)
    local r,g,h = color(a)
    local x,y,z = color(b)
    return (math.floor(r+(x-r)*t)<<16) | (math.floor(g+(y-g)*t)<<8) | math.floor(h+(z-h)*t)
end

local Canvas = {}
Canvas.__index = Canvas

function Show.canvas()
    local chars, attrs = {}, {}
    local base = style(TEXT, BG)
    for i=1,W*H do chars[i], attrs[i] = " ", base end
    return setmetatable({chars=chars, attrs=attrs}, Canvas)
end

function Canvas:fill(x, y, width, height, bg)
    local cell = style(TEXT,bg)
    for row=y,y+height-1 do
        for i=row*W+x+1,row*W+x+width do self.chars[i],self.attrs[i] = " ",cell end
    end
end

function Canvas:text(x,y,value,fg,bg,bold,limit)
    local i, last = y*W+x+1,y*W+math.min(W,x+(limit or W))
    for _, code in utf8.codes(tostring(value), true) do
        if i > last then break end
        self.chars[i] = (code < 32 or code >= 127 and code < 160) and " " or utf8.char(code)
        self.attrs[i] = style(fg or TEXT,bg or self.attrs[i]&0xffffff,bold)
        i = i+1
    end
end

function Canvas:center(y,value,fg,bold)
    self:text(math.max(0,(W-assert(utf8.len(value)))//2),y,value,fg,nil,bold)
end

function Canvas:raster(pixels)
    for y=0,H-1 do
        for x=1,W do
            local top,bottom = pixels[2*y*W+x],pixels[(2*y+1)*W+x]
            if top or bottom then
                local i = y*W+x
                local bg = self.attrs[i]&0xffffff
                self.chars[i],self.attrs[i] = "▀",style(top or bg,bottom or bg)
            end
        end
    end
end

function Canvas:lines()
    local lines, styles = {}, {}
    for y=0,H-1 do
        local pieces, last = {}, nil
        for i=y*W+1,(y+1)*W do
            local glyph, attr = self.chars[i], self.attrs[i]
            if glyph == " " and last then attr = (last&~0xffffff) | (attr&0xffffff) end
            if attr ~= last then
                local code = styles[attr]
                if not code then code=sgr(attr); styles[attr]=code end
                pieces[#pieces+1],last = code,attr
            end
            pieces[#pieces+1] = glyph
        end
        lines[y+1] = table.concat(pieces)
    end
    return lines
end

function Show.now()
    -- Kernel boot time is monotonic and does not require a separate Lua module.
    local uptime <close> = assert(io.open("/proc/uptime","r"))
    return assert(uptime:read("n"))
end

local Screen = {}
Screen.__index = Screen

function Show.screen()
    assert(os.execute("test -t 0 && test -t 1"),
        "use a terminal for playback, or pass --capture-only or --frame")
    local saved = assert(Data.output("stty -g"), "cannot read terminal mode")
    assert(saved:match("^[%x:]+$"), "unrecognized terminal mode")
    local self = setmetatable({saved=saved, next_size=0, lines={}, keys=""},Screen)
    local ok, err = pcall(function()
        assert(os.execute("stty -icanon -echo min 0 time 0"), "cannot set terminal mode")
        assert(io.stdin:setvbuf("no"))
        self:send("\27[?1049h\27[?25l\27[?7l")
    end)
    if not ok then
        self:__close()
        error(err,0)
    end
    return self
end

function Screen:__close()
    pcall(self.send,self,"\27[0m\27[?7h\27[?25h\27[?1049l")
    os.execute("stty " .. Data.quote(self.saved))
end

function Screen:send(text)
    assert(io.stdout:write(text))
    assert(io.stdout:flush())
end

function Screen:size()
    local now = Show.now()
    if now >= self.next_size then
        local size = Data.output("stty size") or ""
        local rows, cols = size:match("^(%d+)%s+(%d+)$")
        self.rows,self.cols = tonumber(rows) or 0,tonumber(cols) or 0
        self.next_size = now+.12
    end
    return self.cols,self.rows
end

function Screen:draw(canvas)
    local cols,rows = self:size()
    local changed = self.drawcols ~= cols or self.drawrows ~= rows
    self.drawcols,self.drawrows = cols,rows
    if cols<W or rows<H then
        if changed then
            self.lines = {}
            self:send(("\27[0m\27[2J\27[HResize to at least 200 columns × 50 rows (%d × %d now).")
                :format(cols,rows) .. "\27[2;1HPress Q to quit.")
        end
        return
    end
    local left,top = (cols-W)//2+1,(rows-H)//2+1
    local output = {}
    if changed then
        output[1] = sgr(style(TEXT,BG)) .. "\27[2J"
        self.lines = {}
    end
    local lines = canvas:lines()
    for i,line in ipairs(lines) do
        if line ~= self.lines[i] then
            output[#output+1] = ("\27[%d;%dH"):format(top+i-1,left) .. line
        end
    end
    self.lines = lines
    if #output ~= 0 then self:send(table.concat(output)) end
end

function Screen:input(milliseconds)
    local entries = {}
    for i=1,64 do
        local byte = io.stdin:read(1)
        if not byte then break end
        entries[i] = byte
    end
    self.keys = self.keys .. table.concat(entries)
    if #entries == 0 then os.sleep(milliseconds) end
    if self.keys == "\27" or self.keys == "\27[" then return "" end
    local keys = self.keys
    self.keys = ""
    return (keys:gsub("\27%[D","h"):gsub("\27%[C","l"))
end

function Show.ease(time)
    local x = math.max(0,math.min(1,time))
    return 1-(1-x)^3
end

function Show.bar(canvas,x,y,width,fraction,progress,color_value)
    canvas:fill(x,y,width,1,TRACK)
    local cells = math.min(width,math.ceil(width*fraction*progress))
    for pos=0,cells-2 do
        canvas:fill(x+pos,y,1,1,lerp(color_value,INK,.60*(1-pos/math.max(1,cells-1))))
    end
    if cells > 0 then canvas:fill(x+cells-1,y,1,1,color_value) end
end

function Show.rule(canvas,x,y,width)
    canvas:text(x,y,("━"):rep(width),DIVIDER)
end

function Show.framing(canvas)
    for x=0,W-1 do
        local fill = x<100 and lerp(0x145ab6,CYAN,x/100) or lerp(CYAN,0x8b56fb,(x-100)/100)
        canvas:fill(x,0,1,1,fill)
    end
    canvas:fill(0,48,W,2,PANEL)
end

function Show.intro(pixels,progress)
    local canvas = Show.canvas()
    Show.framing(canvas)
    for y=3,46,2 do
        for x=3,W-4,4 do canvas:text(x,y,"·",DIVIDER) end
    end
    for _,x in ipairs({4,177}) do
        for _,y in ipairs({4,43}) do Show.rule(canvas,x,y,18) end
    end
    canvas:raster(pixels)
    canvas:text(5,6,"LUTHR",CYAN,nil,true)
    canvas:text(5,8,"PERFORMANCE",TEXT,nil,true)
    Show.rule(canvas,5,10,29)
    canvas:text(5,12,"Upstream Lua 5.5.1",MUTED)
    for y,runtime in ipairs(ordered) do canvas:text(5,13+y,labels[runtime],colors[runtime],nil,true) end
    canvas:center(48,"ENTER / SPACE  Skip intro      Q  Quit",MUTED)
    Show.bar(canvas,72,45,56,1,progress,CYAN)
    return canvas
end

function Show.progress(current,title,path)
    local canvas = Show.canvas()
    Show.framing(canvas)
    canvas:center(15,"LUTHR  /  BENCHMARKS",CYAN,true)
    canvas:center(19,("CAPTURING    %02d / %02d"):format(current+1,#Results.demos+1),MUTED)
    canvas:center(23,title,TEXT,true)
    Show.bar(canvas,48,27,104,(current+1)/(#Results.demos+1),1,CYAN)
    canvas:text(4,46,path,MUTED,nil,false,W-8)
    canvas:center(48,"Verified benchmark runners   /   Ctrl-C to stop",MUTED)
    return canvas
end

function Show.value(value,unit,divisor)
    value = value/divisor
    if unit == "/s" then
        if value >= 1e6 then return ("%.2fM"):format(value/1e6) end
        if value >= 1000 then return ("%.2fk"):format(value/1000) end
        return ("%.0f"):format(value)
    end
    return (value >= 100 and "%.1f" or value >= 1 and "%.2f" or "%.3f"):format(value)
end

local function lua_cell(canvas,x,y,pair,mode,progress)
    local half = 9
    canvas:fill(x,y,2*half+1,1,TRACK)
    local color_value,label = MUTED,"—"
    if pair then
        local ratio = pair[1][mode]/pair[2][mode]
        local length = math.min(half,math.ceil(half*math.abs(math.log(ratio,2))/2*progress))
        if length>0 and ratio<1 then canvas:fill(x+half-length,y,length,1,PINK)
        elseif length>0 then canvas:fill(x+half+1,y,length,1,CYAN) end
        color_value = ratio>1 and CYAN or ratio<1 and PINK or MUTED
        label = ("%.2f×"):format(ratio)
    end
    canvas:text(x+half,y,"│",TEXT,TRACK)
    canvas:text(x+20,y,string.rep(" ",math.max(0,7-assert(utf8.len(label)))) .. label,color_value,nil,true)
end

local function header(canvas,record,width,metric,paused)
    Show.framing(canvas)
    local info = record.info
    canvas:text(4,2," LUTHR ",INK,CYAN,true)
    canvas:text(13,2,"BENCHMARKS",TEXT,nil,true)
    local revision = info.revision .. (info.dirty_worktree and " + local edits" or "")
    local target = info.target .. (info.config and (" " .. info.config) or "")
    canvas:text(4,4,table.concat({revision,target,info.created_utc},"  •  "),MUTED,nil,false,87)
    local passed,attempted = 0,0
    for _,name in ipairs(Results.demos) do
        local demo = record.demos[name][width]
        if demo then
            for _ in pairs(demo.runs) do passed,attempted=passed+1,attempted+1 end
            for _ in pairs(demo.failed) do attempted=attempted+1 end
        end
    end
    local partial = record.lua_count ~= 38 or passed ~= attempted
    canvas:text(4,6,paused and "PLAYBACK PAUSED" or partial and "PARTIAL RECORDING" or "VERIFIED PLAYBACK",
        (paused or partial) and ORANGE or GREEN,nil,true)
    canvas:text(95,2,("%02d / 38  LUA LANES"):format(record.lua_count),CYAN,nil,true)
    canvas:text(123,2,("%02d / %02d  LANGUAGE SERIES"):format(passed,attempted),CYAN,nil,true)
    canvas:text(165,2,("CPU BUDGET  %02d"):format(width),GREEN,nil,true)
    canvas:text(95,4,"Timed inputs and raw samples from the normal runners",MUTED)
    canvas:text(95,6,"UPSTREAM LUA 5.5.1   /   " .. metric,TEXT,nil,true)
    Show.rule(canvas,4,7,W-8)
end

function Show.dashboard(record,width,metric,elapsed,paused,focus,extra)
    local mode,title,unit,higher,divisor = table.unpack(Show.metrics[metric])
    local canvas = Show.canvas()
    header(canvas,record,width,title,paused)
    canvas:fill(3,8,87,39,PANEL)
    canvas:fill(92,8,105,39,PANEL)
    local lua_mode = mode == "cpu" and "cpu" or "wall"
    canvas:text(5,8,"LUTHR vs LUA   /   1 CPU   /   " .. lua_mode:upper() .. " SPEEDUP",CYAN,nil,true)
    canvas:text(94,8,("CONCURRENCY DEMOS   /   MEDIAN %s (%s)"):format(title,unit),CYAN,nil,true)
    canvas:text(32,9,"INCREMENTAL",MUTED,nil,true)
    canvas:text(60,9,"GENERATIONAL",MUTED,nil,true)
    for i,runtime in ipairs(ordered) do canvas:text(113+(i-1)*16,9,labels[runtime],colors[runtime],nil,true) end
    for i,name in ipairs(Results.workloads) do
        local y = 8+2*i
        canvas:fill(3,y,87,1,i%2 == 1 and ALT or PANEL)
        canvas:text(5,y,name:gsub("_"," "),TEXT,nil,i%2 == 1)
        local reveal = Show.ease((elapsed-.04*(i-1))/.95)
        for column,collector in ipairs(Results.collectors) do
            lua_cell(canvas,32+28*(column-1),y,record.lua[name .. "/" .. collector],lua_mode,reveal)
        end
    end
    focus = focus%#Results.demos+1
    for i,name in ipairs(Results.demos) do
        local y,demo = 7+3*i,record.demos[name][width]
        local bg = i == focus and TRACK or i%2 == 1 and ALT or PANEL
        canvas:fill(92,y,105,2,bg)
        canvas:text(94,y,name:gsub("_"," "),i == focus and CYAN or TEXT,nil,true)
        if demo then
            local reveal,best = Show.ease((elapsed-.065*(i-1))/1.15),nil
            for _,run in pairs(demo.runs) do
                local v = run[mode]
                if v and v>0 then best = best and (higher and math.max(best,v) or math.min(best,v)) or v end
            end
            for column,runtime in ipairs(ordered) do
                local x = 113+16*(column-1)
                local run = demo.runs[runtime]
                local v = run and run[mode]
                if v then
                    if best and v>0 then
                        Show.bar(canvas,x,y,13,higher and v/best or best/v,reveal,colors[runtime])
                    end
                    canvas:text(x,y+1,Show.value(v,unit,divisor),colors[runtime],nil,v==best,14)
                elseif demo.failed[runtime] then
                    canvas:text(x,y+1,"FAILED",PINK)
                else
                    canvas:text(x,y+1,"—",MUTED)
                end
            end
        end
    end
    local name = Results.demos[focus]
    local demo = record.demos[name][width]
    if demo then
        canvas:text(94,44,name:gsub("_"," "):upper(),CYAN,nil,true)
        canvas:text(94,45,demo.inputs,TEXT,nil,false,100)
        canvas:text(94,46,("CPU mask %s   •   %d runs per language   •   %s for throughput")
            :format(demo.cpus,demo.samples,demo.unit),MUTED,nil,false,100)
    end
    canvas:text(5,47,"Left of │ slower    Right faster    Log₂ scale, capped at 0.25×–4×",MUTED)
    canvas:text(94,47,"Bar length relative to best in row   •   Python uses one event loop",MUTED)
    canvas:text(4,48,"←/→ CPU budget   M Metric   SPACE Pause   Q Quit",TEXT,nil,true)
    if extra then canvas:text(94,48,"TAB Saved reports",TEXT,nil,true) end
    if record.info.dotnet_roll_forward and record.info.dotnet_roll_forward ~= "" then
        canvas:text(164,48,".NET roll-forward " .. record.info.dotnet_roll_forward,MUTED,nil,false,33)
    end
    canvas:text(4,49,("Lua: %d runs per lane, CPU %d, work divisor %d")
        :format(record.info.lua_samples,record.info.lua_cpu,record.info.lua_work_divisor),MUTED)
    local context = (mode=="cpu" or mode=="rss") and "CPU/RSS includes setup and warmup" or
        mode=="p99" and "Round p99 shown only with ≥100 rounds per run" or
        mode=="throughput" and "Throughput uses each workload’s own units" or
        "Lower wall time is faster for the same verified work"
    canvas:text(94,49,context,MUTED)
    return canvas
end

return Show
