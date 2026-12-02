local native = require('compat_fixture')
local before=native.monotonic()
assert(math.type(before)=='integer' and native.monotonic()>=before)
assert(native.callback(function(value) return value+1 end,41)==42)
assert(native.callback(function(value)
  return native.callback(function(inner) return inner*2 end,value)
end,21)==42)

do
  local inspect, first = native.inspect_pair, function() end
  local total = 0
  for i = -256, 256 do total = total + inspect(first, i) end
  assert(total == 0)
  local limit = 1 << 21
  for _, value in ipairs({-limit - 1, -limit, limit - 1, limit,
                          math.mininteger, math.maxinteger}) do
    assert(inspect(first, value) == value)
    assert(inspect('two\0bytes', value) == value)
    assert(inspect(nil, value) == value)
  end
end

do
  local function affine(value) return 3 * value + 7 end
  for i = -16, 16 do
    assert(native.callback(affine, i) == 3 * i + 7)
  end
  assert(native.callback(affine, math.maxinteger) == math.mininteger + 4)
  local float = native.callback(affine, 2.5)
  assert(float == 14.5 and math.type(float) == 'float')
  local object = setmetatable({}, {__mul=function() return 5 end})
  assert(native.callback(affine, object) == 12)
  assert(native.callback(affine, -2) == 1)
  assert(native.callback(affine, -3) == -2)

  local calls = 0
  debug.sethook(function(event)
    if event == 'call' and debug.getinfo(2, 'f').func == affine then
      calls = calls + 1
      assert(debug.setlocal(2, 1, 11))
    end
  end, 'c')
  local result = native.callback(affine, 0)
  debug.sethook()
  assert(result == 40 and calls == 1)
  assert(native.callback(affine, 0) == 7)
end

do
  local expected, count, limit = string.rep('x', 128), 0, 130
  local environment = {assert = assert}
  local receive
  do
    local _ENV = environment
    receive = function(value)
      assert(value == expected)
      if count == limit then return nil end
      count = count + 1
      return expected
    end
  end
  for i = 1, 128 do
    assert(native.callback(receive, expected) == expected and count == i)
  end
  assert(not pcall(native.callback, receive, 'unexpected') and count == 128)
  assert(select('#', native.call(0, receive, expected)) == 0 and count == 129)
  count = 128
  local all = table.pack(native.call(-1, receive, expected))
  assert(all.n == 1 and all[1] == expected and count == 129)
  count = 128
  local result, second, third = native.call(3, receive, expected)
  assert(result == expected and second == nil and third == nil and count == 129)
  local calls = 0
  debug.sethook(function()
    if debug.getinfo(2, 'f').func == receive then calls = calls + 1 end
  end, 'c')
  result = native.callback(receive, expected)
  debug.sethook()
  assert(result == expected and count == limit and calls == 1)
  assert(native.callback(receive, expected) == nil and count == limit)

  count = 0
  expected = 'short\0string'
  assert(native.callback(receive, 'short' .. string.char(0) .. 'string') == expected)
  expected = string.rep('different allocations', 8)
  local equivalent = string.rep('different allocations', 7) .. 'different allocations'
  assert(native.callback(receive, equivalent) == expected and count == 2)
  expected = 0x20000000000000
  assert(native.callback(receive, expected + 0.0) == expected and count == 3)
  expected = expected + 1
  assert(not pcall(native.callback, receive, 0x20000000000000 + 0.0) and count == 3)

  local checked, compared = 0, 0
  environment.assert = function(passed)
    assert(passed)
    checked = checked + 1
  end
  count = 2.5
  assert(native.callback(receive, expected) == expected and count == 3.5 and checked == 1)
  environment.assert = assert
  assert(native.callback(receive, expected) == expected and count == 4.5)
  local mt = {__eq = function()
    compared = compared + 1
    return true
  end}
  expected = setmetatable({}, mt)
  count = 0
  assert(rawequal(native.callback(receive, setmetatable({}, mt)), expected))
  assert(count == 1 and compared == 1)

  local indices = {}
  for i = 1, debug.getinfo(receive, 'u').nups do
    indices[debug.getupvalue(receive, i)] = i
  end
  debug.upvaluejoin(receive, indices.expected, receive, indices.count)
  count = math.maxinteger
  assert(native.callback(receive, count) == math.mininteger and count == math.mininteger)
end

do
  local value = math.maxinteger
  local function increment()
    value = value + 1
    return value
  end
  for i = 0, 129 do
    assert(native.callback(increment) == math.mininteger + i)
  end
  value = 2.5
  assert(native.callback(increment) == 3.5)

  local function receive(chunk)
    assert(chunk)
    value = value + #chunk
    return value
  end
  value = 0
  for i = 1, 130 do
    assert(native.callback(receive, 'abc') == 3 * i)
  end
  local calls = 0
  local chunk = setmetatable({}, {__len = function(input)
    local name, argument = debug.getlocal(2, 1)
    assert(name == 'chunk' and argument == input)
    collectgarbage('collect')
    calls = calls + 1
    return 17
  end})
  assert(native.callback(receive, chunk) == 407 and calls == 1)
  assert(native.callback(receive, 'abc') == 410)
  assert(native.callback(increment) == 411)
  assert(native.callback(receive, 'abc') == 414)
  assert(native.callback(function(n) return 3 * n end, 14) == 42)
end
local marker={}
local ok, failure=pcall(native.callback,function() error(marker) end,0)
assert(not ok and failure==marker)
assert(not pcall(native.callback,17,0))
for _,value in ipairs({true,42,'binary\0value',{},function() return 42 end}) do
  assert(rawequal(native.reference(value),value))
end
assert(native.reference(nil)==nil)

do
  local name='compat_fixture.userdata'
  local registry=debug.getregistry()
  local function equal() error('userdata checks use raw equality') end
  local mt={__eq=equal}
  local value=native.new_userdata(mt)
  registry[name]=mt
  assert(native.test_userdata(value,name))
  assert(native.test_userdata(value,name,true))
  assert(not native.test_userdata({},name))
  assert(not native.test_userdata(nil,name))
  assert(not pcall(native.test_userdata,42,name,true))
  debug.setmetatable(value,nil)
  assert(not native.test_userdata(value,name))
  debug.setmetatable(value,mt)
  registry[name]={__eq=equal}
  assert(not native.test_userdata(value,name))
  local passed,message=pcall(native.test_userdata,value,name,true)
  assert(not passed and message:find(name,1,true))

  local capture={}
  local function captured() return capture end
  local light=debug.upvalueid(captured,1)
  local oldlight=debug.getmetatable(light)
  debug.setmetatable(light,mt)
  registry[name]=mt
  assert(native.test_userdata(light,name))
  debug.setmetatable(light,oldlight)

  registry[name]=nil
  local oldregistry=debug.getmetatable(registry)
  debug.setmetatable(registry,{__index=function(table,key)
    assert(table==registry and key==name)
    return native.frame(setmetatable({}, {__close=function() end}),function()
      collectgarbage('collect')
      return mt
    end,8192)
  end})
  assert(native.test_userdata(value,name))
  debug.setmetatable(registry,{__index=function() error(marker) end})
  passed,message=pcall(native.test_userdata,value,name)
  assert(not passed and message==marker)
  debug.setmetatable(registry,oldregistry)
end

do
  local functions={assert,type,string.byte,string.sub,next,select,rawget,
                   rawequal,tonumber,math.abs}
  local encoded,original={},{}
  for i,f in ipairs(functions) do
    local copy=native.rebox(f)
    assert(f==copy and rawequal(f,copy))
    encoded[f]=i
    original[copy]=i
  end
  collectgarbage('collect')
  for i,f in ipairs(functions) do
    local copy=native.rebox(f)
    assert(encoded[copy]==i and original[f]==i)
  end
  assert(native.rebox(type)(false)=='boolean')
  local capture=true
  local function upvalue() return capture end
  local checks={{nil,'nil'},{false,'boolean'},{42,'number'},{1.5,'number'},
                {'a','string'},{encoded,'table'},{type,'function'},
                {io.stdout,'userdata'},{debug.upvalueid(upvalue,1),'userdata'},
                {coroutine.create(upvalue),'thread'}}
  for _,check in ipairs(checks) do
    local name,extra=type(check[1])
    assert(name==check[2] and extra==nil)
  end
  assert(not pcall(type))
  local calls=0
  debug.sethook(function()
    if debug.getinfo(2,'f').func==type then calls=calls+1 end
  end,'c')
  local name=type(encoded)
  debug.sethook()
  assert(name=='table' and calls==1)
end

local reads,writes,bytes=0,0,0
local payload=string.rep('x',127)..'\0'
local total=native.pump(function(capacity)
  assert(capacity==128 and writes==reads)
  if reads==8192 then return nil end
  reads=reads+1
  return payload
end,function(chunk)
  assert(reads==writes+1 and chunk==payload)
  writes=writes+1
  bytes=bytes+#chunk
  if writes%256==0 then collectgarbage('collect') end
end,128)
assert(total==1048576 and total==bytes and writes==8192)
assert(native.pump(function() return nil end,function() error('unexpected output') end,1)==0)
assert(native.pump(function() return '' end,function() error('unexpected output') end,1)==0)
assert(not pcall(native.pump,function() return 'too long' end,function() end,1))
assert(not pcall(native.pump,function() return {} end,function() end,1))
assert(not pcall(native.pump,function() end,function() end,0))

do
  local environment = {}
  environment.assert = assert
  local limit, chunk = 6, 'x'
  local sent, received, replacements, misses = 0, 0, 0, 0
  local function replacement(ok)
    assert(ok)
    replacements = replacements + 1
  end
  local read
  do
    local _ENV = environment
    read = function()
      assert(sent == received)
      if sent == limit then return nil end
      sent = sent + 1
      return chunk
    end
  end
  local size = native.pump(read, function(value)
    assert(value == chunk)
    received = received + 1
    if received == 2 then
      environment.assert = replacement
    elseif received == 4 then
      environment.assert = nil
      setmetatable(environment, {__index = function(_, key)
        assert(key == 'assert')
        misses = misses + 1
        return replacement
      end})
    end
  end, 1)
  assert(size == limit and sent == received and replacements == 5 and misses == 3)
end

for _,site in ipairs({'reader','writer'}) do
  ok,failure=pcall(native.pump,function()
    if site=='reader' then error(marker) end
    return 'x'
  end,function() error(marker) end,1)
  assert(not ok and failure==marker)
end
assert(native.callback(function() return 42 end)==42)

do
  local expected, calls = 42, 0
  local function check(value)
    assert(value==expected)
    calls=calls+1
    return value
  end
  for i=1,256 do
    assert(native.call(1,check,expected,'extra')==expected and calls==i)
  end

  local original_assert=assert
  local prefix='__luthr_native_lookup_growth_'
  for i=1,128 do _G[prefix..i]=i end
  assert(native.call(1,check,expected,'extra')==expected and calls==257)
  for i=1,128 do _G[prefix..i]=nil end

  -- The replacement can have the same callable tag and a different payload.
  _G.assert=type
  local value=native.call(1,check,false,'extra')
  _G.assert=original_assert
  assert(value==false and calls==258)

  local replaced=0
  _G.assert=function(condition)
    original_assert(condition)
    replaced=replaced+1
  end
  value=native.call(1,check,expected,'extra')
  _G.assert=original_assert
  assert(value==expected and replaced==1 and calls==259)

  local equality_calls=0
  local mt={__eq=function()
    equality_calls=equality_calls+1
    return true
  end}
  expected=setmetatable({},mt)
  local similar=setmetatable({},mt)
  assert(rawequal(native.call(1,check,similar),similar) and
    calls==260 and equality_calls==1)
  local passed, message=pcall(native.call,1,check,false)
  assert(not passed and message:find('assertion failed',1,true) and calls==260)
end

do
  local operation={call=native.callback}
  local closed=0
  local function changed(call,value) return call(value)+1 end
  local function apply(value)
    if value==32 then _G.native_loop_published=operation end
    if value==64 then
      local scope=setmetatable({}, {__close=function() closed=closed+1 end})
      assert(native.frame(scope,function() return 0 end,4096)==0)
      operation.call=changed
      return value+0.5
    end
    return value
  end
  local sum=0
  for i=1,128 do sum=sum+operation.call(apply,i) end
  _G.native_loop_published=nil
  assert(sum==128*129//2+64.5 and closed==1)
end

do
  local calls, total=0,0
  local function accumulate(delta)
    calls=calls+1
    total=total+delta
    return total
  end
  for i=1,130 do assert(native.call(1,accumulate,1)==i) end
  -- The integer guard can exit after the first capture has changed.
  assert(native.call(1,accumulate,0.5)==130.5 and calls==131)
  total=math.maxinteger
  assert(native.call(1,accumulate,1)==math.mininteger and calls==132)
end

do
  local priority={}
  local function item(rank)
    local function less(other) return rank<priority[other] end
    priority[less]=rank
    return less
  end
  local a,b,c=item(1),item(2),item(3)
  local items={c,a,b}
  table.sort(items,native.callback)
  assert(items[1]==a and items[2]==b and items[3]==c)
end

do
  local closed=0
  local scope=setmetatable({}, {__close=function(_,err)
    assert(err==nil or err==marker)
    closed=closed+1
  end})
  local function tail(fn,growth) return native.frame(scope,fn,growth) end
  local function payload()
    collectgarbage('collect')
    return 42,nil,scope
  end
  local function check(...)
    local values=table.pack(...)
    assert(values.n==3 and values[1]==42 and values[2]==nil and values[3]==scope)
  end
  check(tail(payload,32))
  check(tail(payload,8192))
  local value=native.frame(scope,payload,0)
  assert(value==42 and closed==3)
  local success,err=pcall(tail,function() error(marker) end,0)
  assert(not success and err==marker and closed==4)
  check(tail(payload,0))
  assert(closed==5)
end

do
  local call = native.call
  local function identity(x) return x end
  local function add(x,y) return x+y end
  local function increment(x) return x+1 end
  local function affine(x) return 1000000000-((x+3)*7-1) end
  local function nonlinear(x) return (x+3)*x-1 end
  local function decrease(x) return x-1000 end
  local function multiply(x,y) return x*y end
  local function constant() return 'literal result' end
  local function empty() end
  local token = {}
  local dumped = assert(load(string.dump(affine,true),'=dumped','b'))
  for i=1,1100 do
    assert(call(1,identity,token,i)==token)
    local values = table.pack(call(4,identity,i))
    assert(values.n==4 and values[1]==i and values[2]==nil and
           values[3]==nil and values[4]==nil)
    assert(select('#',call(0,constant))==0)
    assert(select('#',call(-1,empty))==0)
    assert(select('#',call(-1,identity,token))==1)
    assert(call(1,dumped,i)==999999980-7*i)
    assert(call(1,decrease,i)==i-1000)
  end
  assert(call(1,identity)==nil)
  assert(call(1,constant)=='literal result')
  assert(call(1,increment,math.maxinteger)==math.mininteger)
  for _,x in ipairs({math.mininteger,math.maxinteger,-1,0,19,2.0^53}) do
    local y = call(1,affine,x)
    assert(y==affine(x) and math.type(y)==math.type(x))
    assert(call(1,nonlinear,x)==nonlinear(x))
  end
  assert(call(1,add,1.5,2)==3.5)
  assert(call(1,multiply,6,7)==42)
  local value = setmetatable({}, {__add=function(_,b) return b+41 end})
  assert(call(1,increment,value)==42)
  assert(call(1,affine,value)==1000000000-((3+41)*7-1))
  assert(call(1,add,value,1)==42)
  assert(call(1,function(...) return select('#',...) end,1,2,3)==3)

  local calls, returns = 0,0
  debug.sethook(function(event)
    if debug.getinfo(2,'f').func==increment then
      if event=='call' then calls=calls+1
      elseif event=='return' then returns=returns+1 end
    end
  end,'cr')
  assert(call(1,increment,41)==42)
  debug.sethook()
  assert(calls==1 and returns==1)
end

do
  local rejects = 0
  local function reject()
    rejects = rejects + 1
    error(marker, 0)
  end
  local function guarded(value, divisor)
    local remainder = value % divisor
    if remainder == 0 then reject() end
    return remainder
  end
  local function choose(condition, left, right)
    local result
    if condition then result = left else result = right end
    return result
  end
  local copied = assert(load(string.dump(choose, true), '=branch', 'b'))
  for i = 1, 128 do
    local passed, result = pcall(guarded, -i * 8 - 3, 8)
    assert(passed and result == 5)
    assert(native.call(1, guarded, i * 8 + 1, -8) == -7)
    assert(native.call(1, choose, true, marker, nil) == marker)
    assert(native.call(1, copied, false, nil, i) == i)
  end
  local passed, result = pcall(guarded, 16, 8)
  assert(not passed and result == marker and rejects == 1)
  assert(not pcall(guarded, 8, 0) and rejects == 1)
  assert(native.call(1, guarded, 5.5, 4) == 1.5)
  assert(native.call(1, guarded, math.mininteger + 1, 8) == 1)
  local calls = 0
  local operand = setmetatable({}, {__mod=function(_, divisor)
    calls = calls + 1
    return divisor - 1
  end})
  assert(native.call(1, guarded, operand, 8) == 7 and calls == 1)
  debug.sethook(function(event)
    if event == 'call' and debug.getinfo(2, 'f').func == choose then
      assert(debug.setlocal(2, 1, false))
    end
  end, 'c')
  assert(native.call(1, choose, true, 1, 2) == 2)
  debug.sethook()
end

print('native: nested callbacks, references, original errors, bounded 1 MiB stream passed')
