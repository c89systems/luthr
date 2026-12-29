local fallback={answer=42}
local writes={}
local target=setmetatable({present=7,flag=false},{
  __index=fallback,
  __newindex=function(self,key,value)
    writes[#writes+1]=key
    rawset(self,key,value)
  end,
})
assert(target.present==7 and target.flag==false and target.answer==42)
target.present=8
target.flag=true
assert(#writes==0 and target.present==8 and target.flag==true)
target.new=17
assert(#writes==1 and writes[1]=='new' and target.new==17)
target.present=nil
assert(#writes==1 and target.present==nil)
target.present=21
assert(#writes==2 and target.present==21)
local proxy={}
setmetatable(target,{__index=fallback,__newindex=proxy})
target.routed=42
assert(rawget(target,'routed')==nil and proxy.routed==42)
assert(target.unknown==nil)

do
  local make=assert(load(string.dump(function(value) return {entry=value} end)))
  local payload={answer=42}
  local value=make(payload)
  local key, found=next(value)
  assert(key=='entry' and found==payload and next(value,key)==nil)
  local redirected={}
  setmetatable(value,{__newindex=redirected})
  rawset(value,'entry',nil)
  assert(next(value)==nil)
  value.entry=payload
  assert(rawget(value,'entry')==nil and redirected.entry==payload)
  rawset(value,'entry',payload)
  rawset(value,'added',false)
  collectgarbage('collect')
  assert(value.entry==payload and value.added==false)
end

do
  local seen, result = 0, nil
  local mt={__eq=function()
    seen=seen+1
    return result
  end}
  local left,right=setmetatable({},mt),setmetatable({},mt)
  assert(not rawequal(left,right) and seen==0)
  assert(left~=right and seen==1)
  result=true
  assert(left==right and seen==2)
  result=false
  assert(left~=right and seen==3)
  result={}
  assert(left==right and seen==4)
end

local calls=0
local replacement={__index=function() return 'new' end}
local original={__index=function(self,key)
  assert(key=='missing')
  calls=calls+1
  setmetatable(self,replacement)
  collectgarbage('collect')
  return 'old'
end}
local changed=setmetatable({},original)
original=nil
assert(changed.missing=='old' and calls==1)
assert(changed.missing=='new' and calls==1)

-- Self-metatables and both directions of a mutually referenced pair.
local self={}
rawset(self,'__index',function(_,key)
  collectgarbage('collect')
  return key..'!'
end)
rawset(self,'__len',function() return 42 end)
setmetatable(self,self)
assert(self.absent=='absent!' and #self==42)
local a,b={id=17},{id=42}
local function index(object,key)
  collectgarbage('collect')
  return rawget(object,'id')+key
end
local function assign(object,key,value)
  rawset(object,key,value)
end
rawset(a,'__index',index)
rawset(b,'__index',index)
rawset(a,'__newindex',assign)
rawset(b,'__newindex',assign)
setmetatable(a,b)
setmetatable(b,a)
for n=1,20 do
  assert(a[n]==17+n and b[n]==42+n)
  a['value'..n]=n
  b['value'..n]=n*2
  assert(a['value'..n]==n and b['value'..n]==n*2)
end
local cyclic={}
setmetatable(cyclic,{__index=cyclic,__newindex=cyclic})
assert(not pcall(function() return cyclic.missing end))
assert(not pcall(function() cyclic.missing=42 end))
local protected=setmetatable({}, {__metatable='protected'})
assert(getmetatable(protected)=='protected')
assert(not pcall(setmetatable,protected,{}))
assert(not pcall(rawset,{},nil,42))
assert(not pcall(rawset,{},0/0,42))

-- Mutating a metatable must invalidate cached absent methods.
local mt={}
local cached=setmetatable({},mt)
assert(cached.missing==nil)
cached.first=1
mt.__index=function(_,key) return 'read:'..key end
mt.__newindex=function(object,key,value) rawset(object,key,value*2) end
assert(cached.missing=='read:missing')
cached.second=2
assert(cached.first==1 and cached.second==4)
mt.__index=nil
mt.__newindex=nil
assert(cached.missing==nil)
cached.third=3
assert(cached.third==3)

-- Fixed method names are ordinary identifiers in Lua source. Reconstruct
-- their keys at runtime after looking up all six methods while absent.
do
  local __index, __newindex, __gc = 'index', 'newindex', 'gc'
  local __mode, __len, __eq = 'mode', 'len', 'eq'
  local methods, redirected, finalized = {}, {}, 0
  local a,b=setmetatable({},methods),setmetatable({},methods)
  assert(a.x==nil and #a==0 and a~=b)
  a.first=1
  a.weak={}
  collectgarbage('collect')
  assert(a.weak~=nil)
  methods['__'..__index]={x=17}
  methods['__'..__newindex]=redirected
  methods['__'..__len]=function() return 23 end
  methods['__'..__eq]=function() return true end
  methods['__'..__mode]='v'
  methods['__'..__gc]=function() finalized=finalized+1 end
  setmetatable({},methods)
  collectgarbage('collect')
  collectgarbage('collect')
  a.second=2
  assert(a.first==1 and rawget(a,'second')==nil and redirected.second==2)
  assert(a.x==17 and #a==23 and a==b)
  assert(a.weak==nil and finalized==1)
end

-- Repeated references must not hide a distinct live child. Keep the
-- last reference in an array, a hash value, or a hash key in turn.
do
  local weak=setmetatable({}, {__mode='v'})
  local finalized=0
  local function populate(kind,slot)
    local common,roots={},{}
    local child=setmetatable({kind=kind},{
      __gc=function() finalized=finalized+1 end,
    })
    for i=1,97 do
      roots[i]=common
      roots[-i]='item'..(i%3)
    end
    if kind==1 then roots[slot]=child
    elseif kind==2 then roots[-57]=child
    else roots[child]=common end
    weak[1]=child
    return roots
  end
  local function exercise(kind,slot)
    local before=finalized
    local roots=populate(kind,slot)
    for pass=1,5 do
      collectgarbage('collect')
      assert(finalized==before and weak[1].kind==kind)
    end
    if kind==1 then roots[slot]=roots[1]
    elseif kind==2 then roots[-57]=nil
    else roots[weak[1]]=nil end
    collectgarbage('collect')
    collectgarbage('collect')
    assert(finalized==before+1 and weak[1]==nil)
    assert(roots[1]==roots[97] and roots[-97]=='item1')
  end
  -- Move the only strong reference through a full group and the final slot.
  for slot=49,56 do exercise(1,slot) end
  exercise(1,97)
  exercise(2)
  exercise(3)
end

-- Misses insert keys through the allocating path; hits copy whole values.
do
  for _,base in ipairs({1<<40, -(1<<40), math.mininteger, math.maxinteger-4096}) do
    local t={}
    for i=1,1800 do rawset(t,base+i,i) end
    local other=base+(1<<32)+1
    local edge=base+(1<<31)
    t[other]=91
    t[edge]=92
    t[1]=93
    t[base+1]={value=94}
    t[base+2]=nil
    local seen={}
    local count=0
    for k,v in pairs(t) do
      assert(not seen[k])
      seen[k]=true
      count=count+1
      if k==other then assert(v==91)
      elseif k==edge then assert(v==92)
      elseif k==1 then assert(v==93)
      elseif k==base+1 then assert(v.value==94)
      else assert(k>=base+3 and k<=base+1800 and v==k-base) end
    end
    assert(count==1802 and seen[base+1] and seen[other] and seen[edge])
    local newkey
    setmetatable(t,{__mode='v',__newindex=function(row,k,v)
      newkey=k
      rawset(row,k,v)
    end})
    t[base+2]=95
    assert(newkey==base+2 and t[base+2]==95 and rawlen(t)==1)
    collectgarbage('collect')
    assert(t[base+1]==nil and t[base+2]==95 and t[other]==91)
    t[base+1]=96
    assert(newkey==base+1 and t[base+1]==96)
    for k in pairs(t) do t[k]=nil end
    assert(next(t)==nil)
  end
end

do
  local t={}
  for i=1,2400 do t[-i]=i end
  local retained={answer=42}
  t[-1]=retained
  t[0]='zero'  -- the folded negative key -1 and zero can share a rank
  t[-(1<<28)]=2401
  local count=0
  for key,value in pairs(t) do
    count=count+1
    if key==0 then assert(value=='zero')
    elseif key==-1 then assert(value==retained)
    elseif key==-(1<<28) then assert(value==2401)
    else assert(key>=-2400 and key<=-2 and value==-key) end
  end
  assert(count==2402 and t[0]=='zero' and t[-1]==retained)
  t[-1]=nil
  collectgarbage('collect')
  assert(t[-1]==nil and t[0]=='zero' and t[-(1<<28)]==2401)
end

local keys={false,true,0,1,1.5,-7,math.maxinteger,
  'short',string.rep('long key',20),{},function() end,coroutine.create(function() end)}
local mixed=setmetatable({},{})
collectgarbage('collect')
for i,key in ipairs(keys) do
  local value={id=i,payload=string.rep(tostring(i),100)}
  mixed[key]=value
  if i%2==0 then collectgarbage('collect') end
end
collectgarbage('collect')
for i,key in ipairs(keys) do
  assert(mixed[key].id==i and mixed[key].payload==string.rep(tostring(i),100))
  mixed[key]=false
  assert(mixed[key]==false)
  mixed[key]=nil
  assert(mixed[key]==nil)
end
mixed[1.0]={answer=42}
assert(mixed[1].answer==42)
assert(not pcall(function() mixed[nil]=42 end))
assert(not pcall(function() mixed[0/0]=42 end))
-- Invalid raw keys can still be consumed by a __newindex function.
local intercepted={}
local invalid=setmetatable({}, {__newindex=function(_,key,value)
  collectgarbage('collect')
  intercepted[#intercepted+1]={key=key,value=value}
end})
invalid[nil]=17
invalid[0/0]=23
assert(#intercepted==2 and intercepted[1].key==nil and intercepted[1].value==17)
assert(intercepted[2].key~=intercepted[2].key and intercepted[2].value==23)

-- Each indexing form must resume with the correct register and operands.
local co=coroutine.create(function()
  local key={}
  local object=setmetatable({}, {
    __index=function(self,k)
      coroutine.yield('read',k)
      if k=='method' then return function(receiver) return receiver==self end end
      return k
    end,
    __newindex=function(self,k,v)
      coroutine.yield('write',k)
      rawset(self,k,v)
    end,
  })
  local function readcaptured() return object.field end
  local field=object.field
  local index=object[2]
  local value=object[key]
  assert(readcaptured()==field and field=='field' and index==2 and value==key)
  assert(object:method())
  object.field=field
  object[2]=index
  object[key]=value
  assert(object.field==field and object[2]==index and object[key]==value)
  return true
end)
local function yielded(operation,expected)
  local ok,action,key=coroutine.resume(co)
  assert(ok and action==operation and (expected==nil or key==expected))
  collectgarbage('collect')
  return key
end
yielded('read','field')
yielded('read',2)
local key=yielded('read')
assert(type(key)=='table')
yielded('read','field')
yielded('read','method')
yielded('write','field')
yielded('write',2)
yielded('write',key)
local ok,result=coroutine.resume(co)
assert(ok and result==true and coroutine.status(co)=='dead')

-- A string method table can itself delegate to a yielding __index.
local original_string_meta=debug.getmetatable('')
local methods={}
debug.setmetatable('', {__index=methods})
setmetatable(methods, {__index=function(_,key)
  assert(key=='inherited')
  coroutine.yield('string method')
  return function(receiver) return receiver end
end})
local method=coroutine.create(function()
  local subject='receiver'
  return subject:inherited()
end)
ok,result=coroutine.resume(method)
assert(ok and result=='string method')
collectgarbage('collect')
ok,result=coroutine.resume(method)
assert(ok and result=='receiver' and coroutine.status(method)=='dead')
debug.setmetatable('',original_string_meta)

-- A primitive lookup tracks both edits to its method table and replacement
-- of that table. Turning the metatable weak also releases its index table.
local original_string_mt=debug.getmetatable('')
local function string_label() return ('subject').label end
local methods={label=41}
local string_mt={__index=methods}
debug.setmetatable('',string_mt)
assert(string_label()==41)
methods.label=42
assert(string_label()==42)
rawset(string_mt,'__index',{label=43})
assert(string_label()==43)
string_mt.__index=function(_,key) return key..'-callback' end
assert(string_label()=='label-callback')

local function weak_string_index()
  local owner={__index={label=44}}
  debug.setmetatable('',owner)
  assert(string_label()==44)
  return setmetatable(owner,{__mode='v'})
end
local weak_string_mt=weak_string_index()
collectgarbage('collect')
collectgarbage('collect')
assert(rawget(weak_string_mt,'__index')==nil)
assert(not pcall(string_label))
debug.setmetatable('',original_string_mt)
assert(('abc'):sub(2)=='bc')

do
  local values={3,-2,0.5,-4}
  table.sort(values)
  assert(values[1]==-4 and values[2]==-2 and values[3]==0.5 and values[4]==3)
  local words={'z','a\0b','a'}
  table.sort(words)
  assert(words[1]=='a' and words[2]=='a\0b' and words[3]=='z')

  local order={__lt=function(a,b)
    collectgarbage('collect')
    return a.rank<b.rank
  end}
  local rows={setmetatable({rank=3},order),setmetatable({rank=1},order),
    setmetatable({rank=2},order)}
  table.sort(rows)
  assert(rows[1].rank==1 and rows[2].rank==2 and rows[3].rank==3)
  local function descending(a,b)
    collectgarbage('collect')
    return a.rank>b.rank
  end
  local calls,returns=0,0
  debug.sethook(function(event)
    if debug.getinfo(2,'f').func==descending then
      if event=='call' then calls=calls+1 else returns=returns+1 end
    end
  end,'cr')
  table.sort(rows,descending)
  debug.sethook()
  assert(calls>0 and returns==calls)
  assert(rows[1].rank==3 and rows[2].rank==2 and rows[3].rank==1)

  local failure={}
  local ok,err=pcall(table.sort,rows,function() error(failure) end)
  assert(not ok and err==failure)
  local co=coroutine.create(function()
    table.sort(rows,function() coroutine.yield() end)
  end)
  assert(not coroutine.resume(co))

  local backing={4,1,3,2}
  local reads,writes=0,0
  local proxy=setmetatable({},{
    __len=function() return #backing end,
    __index=function(_,i) reads=reads+1; return backing[i] end,
    __newindex=function(_,i,v) writes=writes+1; backing[i]=v end,
  })
  table.sort(proxy)
  assert(reads>0 and writes>0 and next(proxy)==nil)
  for i=1,#backing do assert(backing[i]==i) end

  local large={}
  for i=1,4096 do large[i]=4097-i end
  table.sort(large)
  for i=1,#large do assert(large[i]==i) end
end
do
  local function read(object,key)
    assert(key=='total')
    return object.value*2
  end
  local receiver=setmetatable({value=21},{__index=read})
  local function sum(object,n)
    local total=0
    for i=1,n do total=total+object.total end
    return total
  end
  assert(sum(receiver,256)==256*42)
  assert(sum(receiver,256)==256*42)
  assert(not pcall(function() return receiver.unexpected end))
  receiver.value=math.maxinteger
  assert(sum(receiver,256)==-512)
  receiver.value=1.25
  assert(sum(receiver,256)==256*2.5)
  local products=0
  receiver.value=setmetatable({}, {__mul=function(_,scale)
    products=products+1
    return scale+40
  end})
  assert(sum(receiver,256)==256*42 and products==256)
  receiver.value=nil
  local calls=0
  getmetatable(receiver).__index=function(object,key)
    if key=='total' then return read(object,key) end
    assert(key=='value')
    calls=calls+1
    return 21
  end
  assert(receiver.total==42 and calls==1)
  assert(not pcall(read,receiver,'unexpected') and calls==1)
  assert(sum(receiver,256)==256*42 and calls==257)
  local traced=0
  debug.sethook(function(event)
    if event=='tail call' and debug.getinfo(2,'f').func==read then traced=traced+1 end
  end,'c')
  assert(receiver.total==42)
  debug.sethook()
  assert(traced==1 and calls==258)
end

do
  local function sum(object,n)
    local total=0
    for i=1,n do
      object.value=i
      total=total+object.total
    end
    return total
  end
  local function read(object,key)
    assert(key=='total')
    return object.value*2
  end
  local object=setmetatable({value=0},{__index=read})
  assert(sum(object,500)==500*501 and object.value==500)

  local calls=0
  debug.sethook(function()
    if debug.getinfo(2,'f').func==read then calls=calls+1 end
  end,'c')
  assert(sum(object,500)==500*501 and object.value==500)
  debug.sethook()
  assert(calls==500)

  local co=coroutine.create(function()
    local mt={__index=function(self,key)
      assert(key=='total' and self.value==1)
      coroutine.yield(self.value)
      return self.value*2
    end}
    local row=setmetatable({value=0},mt)
    local result=sum(row,500)
    return result,row.value
  end)
  local ok,value=coroutine.resume(co)
  assert(ok and value==1)
  local _,row=debug.getlocal(co,2,1)
  assert(type(row)=='table')
  getmetatable(row).__index=read
  local done,total,last=coroutine.resume(co)
  assert(done and total==500*501 and last==500)
end

do
  local function multiply(row,key)
    assert(key=='total')
    return row.value*2
  end
  local function offset(row,key)
    assert(key=='total')
    return row.value+5
  end
  local first=setmetatable({value=0},{__index=multiply})
  local second=setmetatable({value=0},{__index=offset})
  first.next,second.next=second,first
  local function sum(row,n)
    local total=0
    for i=1,n do
      row.value=i
      total=total+row.total
      row=row.next
    end
    return total,row
  end
  local total,last=sum(first,512)
  assert(total==256*(3*256+6) and last==first)
  assert(first.value==511 and second.value==512)

  local calls=0
  getmetatable(second).__index=function(row,key)
    assert(key=='total' and row.value==2*calls+2)
    calls=calls+1
    return -row.value
  end
  total,last=sum(first,512)
  assert(total==256*255 and last==first and calls==256)
  assert(first.value==511 and second.value==512)
end
-- Looking up __index itself is always raw, even on a metatable that
-- supplies missing fields through another metatable.
do
  local methods = setmetatable({}, {__index = function() error("indirect lookup") end})
  local object = setmetatable({}, methods)
  for i = 1, 512 do
    if i == 129 then methods.__index = function() return false end end
    if i == 385 then methods.__index = nil end
    if i >= 129 and i < 385 then assert(object.missing == false)
    else assert(object.missing == nil) end
  end
end
print('metatables: hits, misses, writes, replacement, cache, GC, mixed keys, self/pair ownership, errors passed')
