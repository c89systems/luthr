local path=e2e_workdir..'/io.bin'
local file=assert(io.open(path,'w+b'))
local data='first\nsecond\0binary\nlast'
assert(file:write(data))
assert(file:seek('set',0)==0)
assert(file:read('l')=='first')
assert(file:read('l')=='second\0binary')
assert(file:read('a')=='last')
assert(file:read('a')=='')
assert(file:seek('set',0)==0)
local lines=0
local expected_lines={'first','second\0binary','last'}
for line in file:lines() do
  lines=lines+1
  assert(line==expected_lines[lines])
end
assert(lines==3)
assert(file:close())
assert(io.type(file)=='closed file')
assert(not pcall(function() file:read('a') end))
assert(os.remove(path))

do
  local output <close> = assert(io.open(path, 'w+b'))
  local embedded = 'a\0b'
  for i = 1, 200 do
    assert(output:write(i, embedded, math.mininteger, '\n') == output)
  end
  local payload = ('long\0'):rep(100)
  assert(output:write(payload, 2.5) == output)
  assert(not pcall(output.write, output, 'partial', {}, 'unwritten'))
  assert(output:seek('set') == 0)
  local read = 0
  for line in output:lines() do
    read=read+1
    assert(line == read .. embedded .. tostring(math.mininteger))
    if read==200 then break end
  end
  assert(read==200)
  assert(output:read('a') == payload .. '2.5partial')
end
do
  local input <close> = assert(io.open(path, 'rb'))
  local ok, message, code, written = input:write('x', 1)
  assert(not ok and type(message) == 'string' and type(code) == 'number'
         and written == 0)
end
assert(os.remove(path))

for _, buffering in ipairs({'full', 'no'}) do
  local stream <close> = assert(io.tmpfile())
  local first, second = 'line', 'next\0record'
  assert(stream:setvbuf(buffering, 128))
  assert(stream:write('>', first, '\n', second, '\n', 'tail'))
  assert(stream:seek('set') == 0 and stream:read(1) == '>')
  local next_line = stream:lines()
  assert(next_line() == first and stream:seek() == #first + 2)
  assert(stream:read(4) == 'next' and next_line() == '\0record')
  assert(stream:seek() == #first + #second + 3)
  assert(next_line() == 'tail' and select('#', next_line()) == 0)
end

local long=('segment\0'):rep(8192)
file=assert(io.open(path,'w+b'))
assert(file:write('\n',long,'\n','last\0line'))
assert(file:seek('set')==0)
local next_line=file:lines()
assert(next_line()=='')
assert(file:seek()==1)
assert(next_line()==long)
assert(file:seek()==#long+2)
assert(next_line()=='last\0line')
assert(select('#',next_line())==0)
assert(file:close())

local closing, _, _, handle=io.lines(path)
local calls,returns=0,0
debug.sethook(function(event)
  if debug.getinfo(2,'f').func==closing then
    if event=='call' then calls=calls+1 else returns=returns+1 end
  end
end,'cr')
local hooked_lines={}
for line in closing do hooked_lines[#hooked_lines+1]=line end
debug.sethook()
assert(#hooked_lines==3 and hooked_lines[1]=='' and hooked_lines[2]==long
       and hooked_lines[3]=='last\0line')
assert(calls==4 and returns==4 and io.type(handle)=='closed file')
assert(os.remove(path))

local directory=assert(io.open(e2e_workdir,'r'))
local read_ok,read_error=pcall(directory:lines())
assert(not read_ok and type(read_error)=='string')
assert(directory:close())

local loads=0
package.preload['portable_e2e_module']=function(name,where)
  assert(name=='portable_e2e_module' and where==':preload:')
  loads=loads+1
  return {answer=42}
end
local first,where=require('portable_e2e_module')
assert(first.answer==42 and where==':preload:')
assert(require('portable_e2e_module')==first and loads==1)
package.loaded['portable_e2e_module']=nil
assert(require('portable_e2e_module').answer==42 and loads==2)
assert(select('#',require('portable_e2e_module'))==1)

local registry=debug.getregistry()
local loaded=registry._LOADED
local misses=0
registry._LOADED=setmetatable({},{
  __index=function(_,name)
    assert(name=='portable_e2e_module')
    misses=misses+1
    return 'registry result'
  end
})
assert(require('portable_e2e_module')=='registry result' and misses==1)
registry._LOADED={portable_e2e_module=false}
local reloaded, origin=require('portable_e2e_module')
assert(reloaded.answer==42 and origin==':preload:' and loads==3)
assert(registry._LOADED.portable_e2e_module==reloaded)
registry._LOADED=loaded

local require_calls, require_returns=0,0
debug.sethook(function(event)
  if debug.getinfo(2,'f').func==require then
    if event=='call' then require_calls=require_calls+1
    else require_returns=require_returns+1 end
  end
end,'cr')
local cached, extra=require('portable_e2e_module')
debug.sethook()
assert(cached==loaded.portable_e2e_module and extra==nil)
assert(require_calls==1 and require_returns==1)

local replacing='portable_e2e_replace_loaded'
local next_loaded={}
package.preload[replacing]=function()
  registry._LOADED=next_loaded
  collectgarbage('collect')
  return 'original registry'
end
local from_original,original_origin=require(replacing)
assert(from_original=='original registry' and original_origin==':preload:')
assert(loaded[replacing]==from_original and next_loaded[replacing]==nil)
registry._LOADED=loaded
package.preload[replacing],loaded[replacing]=nil,nil

local binary='portable_e2e_binary\0suffix'
package.preload.portable_e2e_binary=function(name,data)
  assert(name==binary and data==':preload:')
end
local implicit, origin=require(binary, 'discarded')
assert(implicit==true and origin==':preload:')
assert(package.loaded.portable_e2e_binary==true and package.loaded[binary]==nil)
assert(select('#',require(binary))==1)

local searchers=package.searchers
package.searchers={
  function() return 'first searcher declined' end,
  function(name)
    if name~='portable_e2e_custom' then return 'second searcher declined' end
    return function(loader_name,data)
      assert(loader_name==name and data==searchers)
      return false
    end, searchers
  end
}
local result, data=require('portable_e2e_custom')
assert(result==false and data==searchers)
local missing, message=pcall(require, 'portable_e2e_missing')
assert(not missing and message:find('first searcher declined',1,true)
                   and message:find('second searcher declined',1,true))
package.searchers=searchers

do
  local original={}
  package.searchers=original
  original[1]=function(name)
    original[2]=function(next_name)
      assert(name==next_name)
      return function() return 42 end, 'updated searcher'
    end
    package.searchers={function() error('replacement searcher table') end}
    collectgarbage('collect')
    return 'first searcher declined'
  end
  local value,source=require('portable_e2e_searcher_update')
  assert(value==42 and source=='updated searcher')
  package.searchers=searchers
  package.loaded.portable_e2e_searcher_update=nil
end

local name='portable_preload_lookup'
local original_preload=registry._PRELOAD
local preload_searcher=searchers[1]
local function loader(n,origin)
  assert(n==name and origin==':preload:')
  return 'original preload'
end
original_preload[name]=loader
for i=1,4 do
  package.loaded[name]=nil
  assert(require(name)=='original preload')
end

do
  -- The searcher list can itself be supplied by a metamethod. A probe
  -- must not run it twice or bypass a replacement made during lookup.
  local reads=0
  package.searchers=nil
  setmetatable(package,{__index=function(t,key)
    assert(key=='searchers')
    reads=reads+1
    rawset(t,key,searchers)
    collectgarbage('collect')
    return {function(request)
      assert(request==name)
      return function() return 'temporary loader' end, 'temporary origin'
    end}
  end})
  package.loaded[name]=nil
  local value,source=require(name)
  assert(reads==1 and value=='temporary loader' and source=='temporary origin')
  setmetatable(package,nil)
  package.loaded[name]=nil
  value,source=require(name)
  assert(value=='original preload' and source==':preload:')
end

local calls,returns=0,0
debug.sethook(function(event)
  if debug.getinfo(2,'f').func==preload_searcher then
    if event=='call' then calls=calls+1 else returns=returns+1 end
  end
end,'cr')
package.loaded[name]=nil
local hooked=require(name)
debug.sethook()
assert(hooked=='original preload' and calls==1 and returns==1)

local lookups=0
registry._PRELOAD=setmetatable({}, {__index=function(_,key)
  assert(key==name)
  collectgarbage('collect')
  lookups=lookups+1
  return function(n,origin)
    assert(n==name and origin==':preload:')
    return 'registry preload'
  end
end})
package.loaded[name]=nil
assert(require(name)=='registry preload' and lookups==1)
registry._PRELOAD=original_preload

searchers[1]=function(key)
  assert(key==name)
  return function() return 'replacement searcher' end
end
package.loaded[name]=nil
assert(require(name)=='replacement searcher')
searchers[1]=preload_searcher
package.loaded[name]=nil
original_preload[name]=nil

do
  local cache={}
  local names={'portable_reload_a','portable_reload_b'}
  local generation=0
  registry._LOADED=cache
  for _,key in ipairs(names) do
    package.preload[key]=function(module,where)
      assert(module==key and where==':preload:')
      return {generation=generation}
    end
  end
  for i=1,64 do
    generation=i
    local key=names[i%2+1]
    cache[key]=nil
    local value,origin=require(key)
    assert(value.generation==i and origin==':preload:')
    assert(cache[key]==value and require(key)==value)
    cache['filler_'..i]=i
  end
  setmetatable(cache,{__mode='v'})
  collectgarbage('collect')
  for _,key in ipairs(names) do
    assert(cache[key]==nil and require(key).generation==generation)
    package.preload[key]=nil
  end
  registry._LOADED=loaded
end

local ok,failure=xpcall(function() error({answer=42}) end,function(value)
  assert(value.answer==42)
  return 'handled'
end)
assert(not ok and failure=='handled')
print('files/modules: binary IO, EOF, close, preload cache, xpcall passed')
