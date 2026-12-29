local debug=require('debug')
local chunk=assert(load('local b={10}\n_e2e_hook_value=b[1]\nb=4\n','=hook-lines'))
local expected={1,2,3}
local events=0
local function hook(event,line)
  events=events+1
  assert(event=='line' and line==expected[events],'unexpected line event')
end

-- Vary the entry phase across periodic VM polls, without GC perturbing it.
collectgarbage('stop')
for padding=0,2047 do
  for i=1,padding do end
  events=0
  debug.sethook(hook,'l'); chunk(); debug.sethook()
  assert(events==#expected)
end
collectgarbage('restart')

-- Compare the exact progression of a count hook with upstream, including
-- values visible while the loop is live and a write back into its frame.
do
  local function fold(value,first,last,step)
    for i=first,last,step do
      value=(value+i)*7
      value=value//3
      value=value%997
    end
    return value
  end
  for _,interval in ipairs{37,127,128,511,1023,1024,1025} do
    local ticks,trace,changed=0,0,false
    local function sample()
      if debug.getinfo(2,'f').func~=fold then return end
      local _,value=debug.getlocal(2,1)
      local name,index=debug.getlocal(2,7)
      ticks=ticks+1
      trace=trace*31+value
      if name=='i' then
        trace=trace*17+index
        if not changed then
          assert(debug.setlocal(2,1,-101)=='value')
          changed=true
        end
      end
    end
    debug.sethook(sample,'',interval)
    local down=fold(math.maxinteger,1700,-1700,-2)
    local up=fold(math.mininteger,-1700,1700,2)
    debug.sethook()
    assert(ticks>0 and changed)
    print(interval,ticks,trace,down,up)
  end
end

do
  local function target(a,b) return a,b end
  local function operands() return 'original',nil,'extra' end
  local first,second=target('first','second')
  assert(first=='first' and second=='second')

  local calls={}
  debug.sethook(function(event)
    if debug.getinfo(2,'f').func==target then
      calls[#calls+1]=event
      if event=='call' then assert(debug.setlocal(2,1,'rewritten')=='a') end
    end
  end,'cr')
  local a,b,c=target(operands())
  debug.sethook()
  assert(a=='rewritten' and b==nil and c==nil)
  assert(table.concat(calls,',')=='call,return')

  first,second=target('first')
  assert(first=='first' and second==nil)
end

do
  local target=assert(load([[return function(a, ...)
    coroutine.yield(a)
    return a
  end]], '=getinfo-source'))()
  local thread=coroutine.create(target)
  local ok, yielded=coroutine.resume(thread, 42)
  assert(ok and yielded==42)
  local info=debug.getinfo(thread,1,'SftuLLff')
  assert(info.func==target and info.source=='=getinfo-source' and info.what=='Lua')
  assert(info.nparams==1 and info.isvararg and not info.istailcall)
  assert(info.activelines[2] and info.activelines[3])
  local foreign=debug.getinfo(thread,target,'LSftu')
  assert(foreign.func==target and foreign.source==info.source)
  assert(foreign.nparams==info.nparams and foreign.isvararg==info.isvararg)
  assert(foreign.activelines[2] and foreign.activelines[3])
  assert(debug.getinfo(target,'f').func==target)
  assert(debug.getinfo(math.sin,'LS').activelines==nil)
  local current = coroutine.running()
  assert(debug.getinfo(current,0,'f').func==debug.getinfo)
  assert(debug.getinfo(current,0,nil).what=='C')
  assert(debug.getinfo('0','f').func==debug.getinfo)
  assert(debug.getinfo(0.0,'f').func==debug.getinfo)
  assert(next(debug.getinfo(target,''))==nil)
  assert(debug.getinfo(99999,'?')==nil)
  assert(debug.getinfo(-1)==nil)
  local accepted, message=pcall(debug.getinfo,target,'>f')
  assert(not accepted and message:find("invalid option '>'",1,true))
  assert(not pcall(debug.getinfo,thread,1,'f?'))
  local resumed, result=coroutine.resume(thread)
  assert(resumed and result==42)
end

do
  local getinfo=debug.getinfo
  local function inspect(target, options)
    return getinfo(target, options).func
  end
  local target=function() return 42 end
  assert(inspect(0,'f')==getinfo)
  assert(inspect(target,'f')==target and inspect(target,'fn')==target)
  assert(inspect(1,'f')==inspect)
  assert(not pcall(inspect,99999,'f'))
  local field_reads=0
  local function replacement()
    return setmetatable({}, {__index=function(_, key)
      assert(key=='func')
      field_reads=field_reads+1
      return target
    end})
  end
  getinfo=replacement
  assert(inspect(0,'f')==target and field_reads==1)
  getinfo=debug.getinfo

  local entries,exits=0,0
  debug.sethook(function(event)
    if debug.getinfo(2,'f').func==getinfo then
      if event=='call' then entries=entries+1
      elseif event=='return' then exits=exits+1 end
    end
  end,'cr')
  assert(inspect(target,'f')==target)
  debug.sethook()
  assert(entries==1 and exits==1)
  local count=0
  debug.sethook(function()
    if debug.getinfo(2,'f').func==inspect then count=count+1 end
  end,'',1)
  assert(inspect(target,'f')==target)
  local with_function=count
  count=0
  assert(inspect(target,'fn')==target)
  debug.sethook()
  assert(with_function>0 and count==with_function)
end

do
  local marker = {}
  local function target() return 42 end
  local function native_error()
    -- Enter a native library on the hook stack before raising an error.
    assert(type(debug.getregistry())=='table')
    error(marker,0)
  end
  debug.sethook(function(event)
    if event=='call' and debug.getinfo(2,'f').func==target then
      native_error()
    end
  end,'c')
  local ok, raised = pcall(target)
  debug.sethook()
  assert(not ok and raised==marker)
  collectgarbage('collect')
  assert(target()==42 and debug.getinfo(target,'f').func==target)
end

do
  local registry, thread = debug.getregistry(), coroutine.running()
  local meta = debug.getmetatable(registry)
  local calls = {0,0,0,0}
  local function target() return 42 end
  local function observer(index)
    return function(event)
      if event=='call' and debug.getinfo(2,'f').func==target then
        calls[index]=calls[index]+1
      end
    end
  end
  local replacement = {[thread]=observer(2)}
  local inherited = {[thread]=observer(3)}
  debug.sethook(observer(1),'c')
  local hooks = registry._HOOKKEY
  assert(target()==42)
  -- The registry binding stays the same while the weak table entry changes.
  hooks[thread]=observer(4)
  collectgarbage('collect')
  assert(target()==42)
  registry._HOOKKEY=replacement
  assert(target()==42)
  debug.setmetatable(registry,{__index=function(_,key)
    if key=='_HOOKKEY' then return inherited end
  end})
  registry._HOOKKEY=nil
  assert(target()==42)
  registry._HOOKKEY=hooks
  debug.setmetatable(registry,meta)
  debug.sethook()
  assert(calls[1]==1 and calls[2]==1 and calls[3]==1 and calls[4]==1)
end

do
  local registry = debug.getregistry()
  local old_meta, old_hooks = debug.getmetatable(registry), registry._HOOKKEY
  local calls = 0
  registry._HOOKKEY = nil
  debug.setmetatable(registry, {__newindex=function(table,key,value)
    assert(key=='_HOOKKEY' and next(value)==nil and debug.getmetatable(value)==nil)
    calls = calls + 1
    rawset(table,key,value)
  end})
  debug.sethook()
  local hooks = registry._HOOKKEY
  assert(calls==1 and debug.getmetatable(hooks)==hooks and hooks.__mode=='k')
  debug.setmetatable(registry,old_meta)
  registry._HOOKKEY = old_hooks
end

local gaps={1,124,127,128,255,256,1000}
local active=true
local finalized=0
local mt={}
mt.__gc=function(object)
  finalized=finalized+1
  if active then debug.setmetatable(object,mt) end
end
debug.setmetatable({},mt)
for _,a in ipairs(gaps) do
  for _,b in ipairs(gaps) do
    collectgarbage('collect')
    local source='local b={10}\n_e2e_hook_value=b[1]'..string.rep('\n',a)..
      '+'..string.rep('\n',b)..'b[1]\nb=4\n'
    chunk=assert(load(source,'=hook-gaps'))
    expected={1,2+a,2+a+b,2+a,2+a+b,3+a+b}
    events=0
    debug.sethook(hook,'l'); chunk(); debug.sethook()
    assert(events==#expected)
  end
end
active=false
collectgarbage('collect')
assert(finalized>0)
_e2e_hook_value=nil
print('hooks: vararg entry, periodic poll phases, large line gaps and finalization passed')
