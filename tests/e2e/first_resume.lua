local create, resume, yield = coroutine.create, coroutine.resume, coroutine.yield

local function exchange(a, b, c)
  if b == 7 then return yield(a, nil, b * a, c) end
  if b then return a - b, false, a + 1 end
end

local function invoke(fn, x, y)
  local ok, a, b, c, d, e = resume(create(fn), 2 * x + 1, y)
  assert(ok and d == nil and e == nil)
  return a, b, c
end

for i = 1, 2000 do
  local a, b, c = invoke(exchange, i, 7.0)
  assert(a == 2*i+1 and b == nil and c == a*7 and math.type(c) == 'float')
  a, b, c = invoke(exchange, i, 3)
  assert(a == 2*i-2 and b == false and c == 2*i+2)
  a, b, c = invoke(exchange, i, false)
  assert(a == nil and b == nil and c == nil)
end

-- A scalar result may still depend on a lookup or a modified capture.
local function produce(x) return coroutine.yield(x, x - 1) end
local a, b = invoke(produce, 5)
assert(a == 11 and b == 10)
local calls = 0
local function changed(x)
  calls = calls + 1
  return yield(x + 10)
end
coroutine.yield = changed
assert(invoke(produce, 5) == 21 and calls == 1)
coroutine.yield = yield
local send = yield
local function captured(x) send(x + 1) end
assert(invoke(captured, 4) == 10)
send = changed
assert(invoke(captured, 4) == 20 and calls == 2)

-- No effects from a failed speculation can leak into the ordinary call.
local object = setmetatable({}, {__mul = function(_, x)
  calls = calls + 1
  return x.value
end})
object.value = 6
assert(invoke(produce, object) == 7 and calls == 3)
local function fail(x)
  if x then error(object, 0) end
end
local ok, err = resume(create(fail), true)
assert(not ok and err == object)
local function echo(...) return ... end
local values = table.pack(resume(create(echo), nil, object, false, nil))
assert(values.n == 5 and values[1] and values[3] == object and values[4] == false)

-- If the handle escapes, it must retain the suspended frame and identity.
local function expose(x)
  return yield(coroutine.running(), x)
end
local child, n = invoke(expose, 8)
collectgarbage('collect')
assert(n == 17 and coroutine.status(child) == 'suspended')
assert(debug.getinfo(child, 0, 'f').func == yield)
local ok, x, y, z = resume(child, 42, nil, object)
assert(ok and x == 42 and y == nil and z == object and coroutine.status(child) == 'dead')
local function replace(co, arg)
  assert(coroutine.status(co) == 'suspended')
  return co, arg
end
local saved, arg = replace(create(produce), 17)
assert(arg == 17 and select(2, resume(saved, 8)) == 8)
assert(coroutine.close(saved))

-- A tail yield in a vararg frame must forward all resume results.
local function forward(first, ...) return yield(first, ...) end
local co = create(forward)
values = table.pack(resume(co, false, nil, 7, nil))
assert(values.n == 5 and values[1] and values[2] == false and
       values[3] == nil and values[4] == 7 and values[5] == nil)
assert(coroutine.status(co) == 'suspended')
values = table.pack(resume(co, object, nil, true, nil))
assert(values.n == 5 and values[1] and values[2] == object and
       values[3] == nil and values[4] and values[5] == nil)
assert(coroutine.status(co) == 'dead')

-- Replacing resume at the same call site must expose a real thread.
local function consume(handle)
  assert(coroutine.status(handle) == 'suspended')
  return resume(handle, 23)
end
local function identity(x) return x end
local function pass(fn, expected)
  local ok, x = fn(create(identity), 19)
  assert(ok and x == expected)
end
pass(resume, 19)
pass(consume, 23)

-- A compiled loop must resume after the whole read-only region. When a
-- consumer exposes the handle instead, it needs the original live thread.
local function sum_resumes(make, use)
  local total = 0
  for i = 1, 200 do
    local ok, value = use(make(identity), i + 1)
    assert(ok)
    total = total + value
  end
  return total
end
for _ = 1, 20 do
  assert(sum_resumes(create, resume) == 20300)
  assert(sum_resumes(create, consume) == 4600)
end

local creates, resumes = 0, 0
debug.sethook(function()
  local f = debug.getinfo(2, 'f').func
  if f == create then creates = creates + 1 end
  if f == resume then resumes = resumes + 1 end
end, 'c')
assert(invoke(exchange, 2, 7) == 5)
debug.sethook()
assert(creates == 1 and resumes == 1)
print('first resume passed')
