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

for _, mode in ipairs({"incremental", "generational"}) do
  collectgarbage(mode)
  check_writes()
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
