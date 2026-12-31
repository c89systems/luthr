local function pipeline(depth)
  if depth==0 then return coroutine.wrap(function(value) return value end) end
  local previous=pipeline(depth-1)
  return coroutine.wrap(function(value) return previous(value)+1 end)
end
assert(pipeline(30)(12)==42)

local function create_pair()
  local state = {value = 12}
  local function advance(delta)
    state.value = state.value + delta
    return state
  end
  return coroutine.create(advance), coroutine.wrap(advance)
end
local first, second = create_pair()
collectgarbage('collect')
local ok, state = coroutine.resume(first, 10)
assert(ok and state.value == 22)
assert(second(20) == state and state.value == 42)

local yield = coroutine.yield
local protected
protected = coroutine.create(function()
  return pcall(function()
    assert(coroutine.running() == protected)
    local first, second, third = yield("first", nil, 42)
    assert(first == 12 and second == nil and third == 30)
    local result = yield(first + third)
    return result, "finished"
  end)
end)
local ok, first, second, third = coroutine.resume(protected)
assert(ok and first == "first" and second == nil and third == 42)
assert(debug.getinfo(protected, 0, "f").func == yield)
assert(coroutine.status(protected) == "suspended")
ok, first = coroutine.resume(protected, 12, nil, 30)
assert(ok and first == 42)
ok, first, second, third = coroutine.resume(protected, "result")
assert(ok and first == true and second == "result" and third == "finished")
assert(coroutine.status(protected) == "dead")

local parent=coroutine.running()
local restored=coroutine.wrap(function(first, second)
  assert(debug.getinfo(parent, 0, "S").what=="C")
  local a,b,c=coroutine.yield(first+second, nil, first*second)
  return a,b,c
end)
local a,b,c=restored(6, 7)
assert(a==13 and b==nil and c==42)
a,b,c=restored(true, nil, "done")
assert(a==true and b==nil and c=="done")

local replacement=coroutine.create(function(value) return value-1 end)
assert(debug.setupvalue(restored, 1, replacement)=="")
local called,returned=0,0
debug.sethook(function(event)
  if debug.getinfo(2, "f").func==restored then
    if event=="call" then called=called+1
    elseif event=="return" then returned=returned+1 end
  end
end, "cr")
assert(restored(43)==42)
debug.sethook()
assert(called==1 and returned==1)

local token,closed={},0
local failing=coroutine.wrap(function()
  local resource <close> = setmetatable({}, {
    __close=function(_, err)
      assert(err==token)
      closed=closed+1
    end
  })
  coroutine.yield("ready")
  error(token, 0)
end)
assert(failing()=="ready")
local ok,err=pcall(failing)
assert(not ok and err==token and closed==1)

local function exchange(n)
  local total=0
  for i=1,n do
    local value,extra=coroutine.yield(i, i+n)
    total=total+value+extra
  end
  return total
end

local n=180
local worker=coroutine.create(exchange)
local ok,value,extra=coroutine.resume(worker,n)
assert(ok and value==1 and extra==1+n)
for i=2,n do
  if i==100 then
    coroutine.yield=function(a,b) return yield(a*2,b) end
  end
  ok,value,extra=coroutine.resume(worker,i-1,1)
  assert(ok and value==(i==100 and 2*i or i) and extra==i+n)
  assert(debug.getinfo(worker,0,'f').func==yield)
  if i==100 then
    coroutine.yield=yield
    collectgarbage('collect')
  end
end
ok,value=coroutine.resume(worker,n,1)
assert(ok and value==n*(n+1)//2+n and coroutine.status(worker)=='dead')

local function count_down()
  for i = 480, -480, -2 do coroutine.yield(i, 17) end
end
local next_value = coroutine.wrap(count_down)
local _, suspended_thread = debug.getupvalue(next_value, 1)
local observed_hooks = 0
for i = 480, -480, -2 do
  if i == 16 then
    coroutine.yield = function(v, extra) return yield(v + 100, extra + 1) end
  elseif i == -10 then
    debug.sethook(suspended_thread, function() observed_hooks = observed_hooks + 1 end,
                  '', 1)
  end
  local v, extra = next_value('discard this resume argument')
  assert(v == (i == 16 and i + 100 or i) and extra == (i == 16 and 18 or 17))
  assert(debug.getinfo(suspended_thread, 0, 'f').func == yield)
  if i == 16 then
    coroutine.yield = yield
    collectgarbage('collect')
  elseif i == -20 then
    debug.sethook(suspended_thread)
  end
end
assert(next_value() == nil and observed_hooks > 0)

local bounded = coroutine.wrap(function()
  for i = 1, 200 do coroutine.yield(i, i, 17) end
end)
local wrapper_hooks = 0
for i = 1, 200 do
  if i == 100 then
    debug.sethook(function()
      if debug.getinfo(2, "f").func == bounded then wrapper_hooks = wrapper_hooks + 1 end
    end, "cr")
  end
  if i == 50 then
    local results = table.pack(bounded())
    assert(results.n == 3 and results[1] == i and results[2] == i and results[3] == 17)
  else
    local a, b, c, d = bounded("ignored", {}, nil)
    assert(a == i and b == i and c == 17 and d == nil)
  end
  if i == 100 then debug.sethook() end
end
assert(select('#', bounded()) == 0 and wrapper_hooks == 2)

local resumed = coroutine.create(function()
  for i = 1, 12 do yield(i, 17) end
end)
assert((coroutine.resume(resumed)))
local ok, first, second, padded = coroutine.resume(resumed, "ignored")
assert(ok and first == 2 and second == 17 and padded == nil)
coroutine.resume(resumed)
local values = table.pack(coroutine.resume(resumed))
assert(values.n == 3 and values[1] == true and values[2] == 4 and values[3] == 17)
for i = 5, 12 do
  local ok, value = coroutine.resume(resumed)
  assert(ok and value == i)
end
values = table.pack(coroutine.resume(resumed))
assert(values.n == 1 and values[1] == true and coroutine.status(resumed) == "dead")

local function fold(iterator, closer, seed)
  local function initial() return seed end
  local sum, squares = seed, 0
  for value in iterator, nil, nil, closer do
    sum = sum + value
    squares = squares + value * value
  end
  assert(initial() == seed)
  return sum, squares
end

local closed = 0
local marker = {}
local closer = setmetatable({}, {__close = function(self, err)
  closed = closed + 1
  assert(self ~= nil and (err == nil or err == marker))
end})
local function sequence(limit, first, last)
  return coroutine.wrap(function()
    for i = 1, limit do yield(i, 17) end
    if first then yield(first) end
    if last then yield(last) end
  end)
end
local sum, squares = fold(sequence(512, 513, 514), closer, math.maxinteger)
assert(sum == math.maxinteger + 514 * 515 // 2)
assert(squares == 514 * 515 * 1029 // 6 and closed == 1)

sum, squares = fold(sequence(400, 0.5), closer, 0)
assert(sum == 80200.5 and squares == 400 * 401 * 801 // 6 + 0.25)
assert(closed == 2)

-- A scalar resume may succeed while the caller needs a metamethod.
local accumulator = setmetatable({total = 0}, {__add = function(self, value)
  self.total = self.total + value
  return self
end})
sum, squares = fold(sequence(60), nil, accumulator)
assert(sum == accumulator and sum.total == 1830 and squares == 60 * 61 * 121 // 6)

local function fold_captured(iterator)
  local captured = 0
  local function observe() return captured end
  for value in iterator do captured = captured + value end
  return observe()
end
assert(fold_captured(sequence(302)) == 302 * 303 // 2)

local aborted = coroutine.wrap(function()
  for i = 1, 257 do yield(i) end
  error(marker)
end)
local ok, err = pcall(fold, aborted, closer, 0)
assert(not ok and err == marker and closed == 3)

local until_nil = coroutine.wrap(function()
  for i = 1, 300 do yield(i) end
  yield(nil)
  yield(301)
end)
sum, squares = fold(until_nil, closer, 0)
assert(sum == 45150 and squares == 300 * 301 * 601 // 6 and closed == 4)
assert(until_nil() == 301)

-- Reuse the same loop with a live local, a captured field, a loop index
-- and a constant. Changing the captured field must affect the next resume.
do
  local source = {value = 7}
  local function values()
    local fixed = 13
    for i = 601, 1, -1 do
      coroutine.yield(i, fixed, source.value, 17)
    end
  end
  local next_value = coroutine.wrap(values)
  for n = 601, 1, -1 do
    local i, fixed, value, constant = next_value()
    assert(i == n and fixed == 13 and value == source.value and constant == 17)
    source.value = n == 401 and marker or n
  end
  assert(next_value() == nil)
  source.value = 33
  local total = 0
  for i in coroutine.wrap(values) do total = total + i end
  assert(total == 601 * 602 // 2)
end

print('coroutine pipeline: thirty nested wrapped coroutines passed')
