local function sum_loop(first, last, step)
  local sum = 0
  for i = first, last, step do sum = sum + i end
  return sum
end

local function collect_values(methods, values)
  local sum = 0
  for i = 1, 3 do sum = sum + methods.take(values, i) end
  return sum
end

local function checked_sort(methods, values, compare)
  for _ = 1, 2 do methods.run(values, compare) end
end

local function grow(depth)
  if depth == 0 then return end
  grow(depth - 1)
  return depth
end

local function yield_values(emit)
  local sum = 0
  for i = 1, 3 do sum = sum + emit(i) end
  return sum
end

local function enable_hook(sethook, hook)
  for _ = 1, 3 do sethook(hook, "", 1) end
end

local function check_loops()
  local binary = assert(load(string.dump(sum_loop, true), "=loop", "b"))
  for _, sum in ipairs({sum_loop, binary}) do
    assert(sum(5, -1, -2) == 8)
    assert(sum(5, -1, 1) == 0)
    assert(sum(0.5, 2.5, 1) == 4.5)
    assert(sum(math.maxinteger - 1, math.maxinteger, 1) == -3)
    assert(sum(math.mininteger + 1, math.mininteger, -1) == 1)
  end

  local values = {1, 2, 3, 4, 5, 6}
  assert(collect_values({take = table.remove}, values) == 9)
  assert(#values == 3 and values[1] == 2 and values[3] == 6)
  local reads = 0
  local methods = setmetatable({}, {__index = function(_, key)
    assert(key == "take")
    reads = reads + 1
    return table.remove
  end})
  assert(collect_values(methods, {1, 2, 3, 4, 5, 6}) == 9 and reads == 3)

  local sorted = {3, 2, 1}
  local sorts = {run = table.sort}
  local replacements = 0
  checked_sort(sorts, sorted, function(a, b)
    assert(grow(512) == 512)
    sorts.run = function(items, _)
      assert(items == sorted and items[1] == 1 and items[3] == 3)
      replacements = replacements + 1
    end
    return a < b
  end)
  assert(replacements == 1)

  local worker = coroutine.create(yield_values)
  local ok, value = coroutine.resume(worker, coroutine.yield)
  assert(ok and value == 1)
  for i = 2, 3 do
    ok, value = coroutine.resume(worker, i * 10)
    assert(ok and value == i)
  end
  ok, value = coroutine.resume(worker, 40)
  assert(ok and value == 90 and coroutine.status(worker) == "dead")

  local events = 0
  enable_hook(debug.sethook, function(event)
    assert(event == "count")
    events = events + 1
  end)
  debug.sethook()
  assert(events == 17)
end

local function arithmetic(value, offset)
  return (value + 3) * 7 - offset + 1
end

local function increment(value)
  return value + 1
end

local function bitwise(value, other)
  return (~value & other) ~ 493
end

local function identity(value)
  return value
end

local calls = 0
local operand = setmetatable({}, {
  __sub = function(_, _) calls = calls + 1; return 17 end,
})

local function counters()
  local bytes, count, saved = 0, 0, nil
  local function record(value)
    bytes = bytes + #value
    count = count + 1
    if saved == nil then saved = value end
  end
  local function values()
    return bytes, count, saved
  end
  return record, values
end

local function check_writes()
  local record, values = counters()
  local large = string.rep("example", 32)
  record("abc")
  record(large)
  local bytes, count, saved = values()
  assert(bytes == 3 + #large and count == 2 and saved == "abc")

  local name = debug.getupvalue(record, 2)
  assert(name == "count")
  debug.upvaluejoin(record, 2, record, 1)
  record("d")
  bytes, count, saved = values()
  assert(bytes == 5 + #large and count == 2 and saved == "abc")

  local original = 0
  local mutable = setmetatable({}, {
    __add = function()
      assert(original == 1)
      return 42
    end,
  })
  local function update()
    original = original + 1
    mutable = mutable + 1
  end
  update()
  assert(original == 1 and mutable == 42)

  local retained
  local function remember(value)
    if retained == nil then retained = value end
  end
  local weak = setmetatable({}, {__mode = "v"})
  collectgarbage("collect")
  local value = {}
  weak[1] = value
  remember(value)
  value = nil
  collectgarbage("step")
  assert(retained == weak[1] and type(weak[1]) == "table")
  retained = nil
  collectgarbage("collect")
  assert(weak[1] == nil)
end

local function check_pattern_runs()
  assert(("b\0c,tail"):match("^([^,]+),") == "b\0c")
  assert(("a,b,c"):match("^([^,]+),([^,]+),([^,]+)$") == "a")
  local a, b = ("abc,out"):match("^([^,]+)c,(.*)$")
  assert(a == "ab" and b == "out")
  assert(("123"):match("^(%d+)3$") == "12")
  assert(("aaa"):match("^(a+)a$") == "aa")
  assert(("bravo"):match("^([a-z]+)o$") == "brav")
  assert(("%foo"):match("^([^%%]+)$") == nil)
  assert(("a]b"):match("^([^]]+)") == "a")
  assert(not pcall(string.match, "x", "[^%]+"))

  local iter = (",a,,,b\0c,,"):gmatch("[^,]+")
  assert(iter() == "a" and iter() == "b\0c" and iter() == nil and iter() == nil)
  iter = ("skip\0one\0\0two\0"):gmatch("[^\0]+", 5)
  collectgarbage("collect")
  assert(iter() == "one" and iter() == "two" and iter() == nil)
  assert(("a"):gmatch("[^,]+", 4)() == nil)
  iter = ("]x]]y"):gmatch("[^]]+")
  assert(iter() == "x" and iter() == "y" and iter() == nil)
end

for _, mode in ipairs({"incremental", "generational"}) do
  collectgarbage(mode)
  check_loops()
  check_writes()
  check_pattern_runs()
  local binary = assert(load(string.dump(arithmetic, true), "=binary", "b"))
  for _, fn in ipairs({arithmetic, binary}) do
    assert(fn(7, 4) == 67)
    assert(fn(7.5, 4) == 70.5)
    assert(fn(7, operand) == 18)
    local co = coroutine.create(fn)
    local ok, value = coroutine.resume(co, 7, 4)
    assert(ok and value == 67 and coroutine.status(co) == "dead")
    local errors = 0
    local ok = xpcall(fn, function(err)
      assert(type(err) == "string")
      errors = errors + 1
    end, 7, {})
    assert(not ok and errors == 1)
  end
  assert(increment(math.maxinteger) == math.mininteger)
  assert(bitwise(-5, 6) == 489)
  assert(rawequal(identity(operand), operand))
  assert(select("#", identity(nil)) == 1)

  local sorted = {2, 1}
  local no_result = table.sort(sorted)
  assert(no_result == nil and sorted[1] == 1)
  local returns = 0
  debug.sethook(function()
    if debug.getinfo(2, "f").func == math.abs then returns = returns + 1 end
  end, "r")
  local positive = math.abs(-5)
  debug.sethook()
  assert(positive == 5 and returns == 1)

  local function tail(value, offset) return arithmetic(value, offset) end
  assert(tail(7, 4) == 67)
  local co = coroutine.create(arithmetic)
  local events = 0
  debug.sethook(co, function() events = events + 1 end, "", 1)
  local ok, value = coroutine.resume(co, 7, 4)
  assert(ok and value == 67 and events == 5)

  local functions = {}
  for i = 1, 260 do
    local fn = assert(load(("return function(x) return x + %d end"):format(i)))
    functions[i] = fn()
  end
  for i, fn in ipairs(functions) do assert(fn(i) == 2 * i) end
  functions = nil
  collectgarbage("collect")
  assert(arithmetic(10, 4) == 88)
end

assert(calls == 4)
