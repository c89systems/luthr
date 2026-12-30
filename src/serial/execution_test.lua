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

local function sum_squares(first, last, step, scale, total)
  local value = 0.0
  for i = first, last, step do
    value = i * scale
    total = total + value * value
  end
  return total, value
end

local function reverse_reduction(first, last, step, scale, total)
  for i = first, last, step do
    local value = i / scale
    total = value - total
  end
  return total
end

local function dependent_map(first, last, step, scale, total)
  local value = 1.0
  for _ = first, last, step do
    value = value * scale
    total = total + value
  end
  return total, value
end

local function check_vector_loops()
  local boundary = 1 << 53
  local binary = assert(load(string.dump(sum_squares, true), "=vector", "b"))
  for _, run in ipairs({sum_squares, binary, reverse_reduction, dependent_map}) do
    for _, args in ipairs({
      {1, 7, 1, 0.13, 0.1},
      {1, 8, 1, 0.13, 0.1},
      {1, 9, 1, 0.13, 0.1},
      {88, -7, -3, 0.17, 0},
      {1, 88, 3, 0.17, 0},
      {1, 18, 1, "0.17", -0.0},
      {1, 18, 1, -0.0, -0.0},
      {1, 18, 1, math.huge, 0},
      {1, 18, 1, 0/0, 0},
      {1.5, 18.5, 0.5, 0.13, 0},
      {boundary - 18, boundary - 1, 1, 0.13, 0},
      {boundary - 8, boundary + 12, 1, 0.13, 0},
    }) do
      local actual = table.pack(run(table.unpack(args)))
      debug.sethook(function() end, "", 1)
      local interpreted = table.pack(run(table.unpack(args)))
      debug.sethook()
      assert(actual.n == interpreted.n)
      for i = 1, actual.n do
        assert(math.type(actual[i]) == math.type(interpreted[i]))
        assert(string.pack("n", actual[i]) == string.pack("n", interpreted[i]))
      end
    end
  end
end

local function sum_fields(object, n)
  local sum = 0
  for i = 1, n do
    object.value = object.value + i
    sum = sum + object.result
  end
  return sum
end

local function rebind_index(object, metatable, replacement)
  local sum = 0
  for i = 1, 17 do
    metatable.__index = replacement
    object.value = i
    sum = sum + object.result
  end
  return sum
end

local function store_payload(object, payload)
  local sum = 0
  for i = 1, 17 do
    object.payload = payload
    sum = sum + object.result
  end
  return sum
end

local function check_field_loops()
  local n = 17
  local total = n * (n + 1) * (n + 2) // 6
  local function read(object, key)
    assert(key == "result")
    return object.value * 2
  end
  local meta = {__index = read}
  local object = setmetatable({value = 0}, meta)
  for i = 1, 97 do object["field" .. i] = i end
  assert(sum_fields(object, n) == total * 2)
  for i = 98, 291 do object["field" .. i] = i end
  collectgarbage("collect")
  object.value = 0
  local binary = assert(load(string.dump(sum_fields, true), "=fields", "b"))
  assert(binary(object, n) == total * 2 and object.field89 == 89)

  local calls = 0
  object.value = 0
  meta.__index = function(t)
    if t.value == 3 then
      calls = calls + 1
      return 100
    end
    return t.value
  end
  assert(sum_fields(object, n) == total + 97 and calls == 1)

  object.value = 0
  meta.__index = function(t)
    if t.value == 3 then return coroutine.yield(t.value) end
    return t.value
  end
  local worker = coroutine.create(sum_fields)
  local yielded, value = coroutine.resume(worker, object, n)
  assert(yielded and value == 3 and object.value == 3)
  local finished, sum = coroutine.resume(worker, 100)
  assert(finished and sum == total + 97 and coroutine.status(worker) == "dead")

  object.value = 0
  meta.__index = function(t)
    assert(t.value ~= 6, "field guard failed")
    return t.value
  end
  local ok, err = pcall(sum_fields, object, n)
  assert(not ok and err:find("field guard failed", 1, true) and object.value == 6)

  meta.__index = read
  calls = 0
  assert(rebind_index(object, meta, function(t)
    calls = calls + 1
    return t.value
  end) == n * (n + 1) // 2 and calls == n)

  meta.__index = read
  object.payload = false
  collectgarbage("collect")
  do
    local payload = {marker = 41}
    assert(store_payload(object, payload) == n * n * 2)
    assert(object.payload == payload)
  end
  collectgarbage("step", 16)
  assert(object.payload.marker == 41)
end

local function make_callback(environment)
  local left, right = 2, 3
  local _ENV = environment
  local function update(delta)
    local old = left
    left = left + delta
    right = left + right
    assert(delta ~= 3, "callback rejected")
    return old
  end
  return update, function() return left, right end
end

local function callback_slots(callback)
  local slots = {}
  for i = 1, 16 do
    local name = debug.getupvalue(callback, i)
    if not name then break end
    slots[name] = i
  end
  return slots
end

local function check_callback_plans()
  local environment = {assert = assert}
  local update, state = make_callback(environment)
  assert(update(4) == 2)
  local left, right = state()
  assert(left == 6 and right == 9)

  local ok, err = pcall(update, 3)
  assert(not ok and err:find("callback rejected", 1, true))
  left, right = state()
  assert(left == 9 and right == 18)

  environment.assert = function()
    coroutine.yield(state())
  end
  local worker = coroutine.create(update)
  local suspended, yielded_left, yielded_right = coroutine.resume(worker, 5)
  assert(suspended and yielded_left == 14 and yielded_right == 32)
  assert(coroutine.status(worker) == "suspended")
  local completed, old = coroutine.resume(worker)
  assert(completed and old == 9 and coroutine.status(worker) == "dead")
  environment.assert = assert

  local slots = callback_slots(update)
  local binary = assert(load(string.dump(update, true), "=callback", "b"))
  for _, index in pairs(slots) do debug.upvaluejoin(binary, index, update, index) end
  assert(binary(1) == 14)
  left, right = state()
  assert(left == 15 and right == 47)

  local aliased = make_callback(environment)
  slots = callback_slots(aliased)
  debug.upvaluejoin(aliased, slots.right, aliased, slots.left)
  assert(aliased(4) == 2)
  local _, value = debug.getupvalue(aliased, slots.left)
  assert(value == 12)

  local hook_calls = 0
  debug.sethook(function()
    if debug.getinfo(2, "f").func == update then hook_calls = hook_calls + 1 end
  end, "c")
  local hooked = update(1)
  debug.sethook()
  assert(hooked == 15 and hook_calls == 1)

  local code = "local count = ...; return function() count = count + 1; return count end"
  local callbacks = {}
  for i = 1, 640 do callbacks[i] = assert(load(code, "=bounded-callback", "t"))(i) end
  for i, callback in ipairs(callbacks) do assert(callback() == i + 1) end
  callbacks = nil
  collectgarbage("collect")
  assert(assert(load(code, "=fresh-callback", "t"))(41)() == 42)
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

local function call_in_loop(fn, first, last, step)
  for i = first, last, step do fn(i) end
end

local function check_capture_loops()
  local value = 0
  local function add(i) value = value + i end
  local function subtract(i) value = value - i end
  local function reverse(i) value = i - value end
  call_in_loop(add, 66, 2, -2)
  assert(value == 1122)
  call_in_loop(reverse, 1, 100, 1)
  assert(value == 1172)
  call_in_loop(add, 2, 1, 1)
  assert(value == 1172)

  for _, update in ipairs({add, subtract, reverse}) do
    for _, count in ipairs({63, 64, 65}) do
      local initial, last = math.maxinteger - 11, -41 - 3 * (count - 1)
      value = initial
      call_in_loop(update, -41, last, -3)
      local actual = value
      value = initial
      debug.sethook(function () end, "", 100000)
      call_in_loop(update, -41, last, -3)
      debug.sethook()
      assert(value == actual)
    end
  end

  value = math.maxinteger
  call_in_loop(add, 1, 1, 1)
  assert(value == math.mininteger)
  value = 0
  for _ = 1, 65 do add(2) end
  assert(value == 130)

  local outer = 1
  local function captured() return outer end
  debug.upvaluejoin(add, 1, captured, 1)
  call_in_loop(add, 1, 100, 1)
  assert(outer == 5051 and value == 130)

  local calls, returns = 0, 0
  debug.sethook(function(kind)
    if debug.getinfo(2, "f").func == add then
      if kind == "call" then calls = calls + 1 end
      if kind == "return" then returns = returns + 1 end
    end
  end, "cr")
  call_in_loop(add, 1, 40, 1)
  debug.sethook()
  assert(calls == 40 and returns == 40 and outer == 5871)

  local counted = 0
  debug.sethook(function()
    if debug.getinfo(2, "f").func == add then counted = counted + 1 end
  end, "", 1)
  call_in_loop(add, 1, 40, 1)
  debug.sethook()
  assert(counted == 160 and outer == 6691)

  local alias = 1
  local function add_alias(i) alias = alias + i end
  for _ = 1, 40 do add_alias(alias) end
  assert(alias == 1 << 40)

  local values, remove = {7, 8, 9}, table.remove
  for _ = 1, 3 do remove(values) end
  assert(#values == 0)

  local observed, slow = 0, {}
  local function metamethod(i) slow = slow + i end
  setmetatable(slow, {__add = function(self, i)
    observed = observed + i
    coroutine.yield(observed)
    return self
  end})
  local co = coroutine.create(call_in_loop)
  local ok, result = coroutine.resume(co, metamethod, 1, 2, 1)
  assert(ok and result == 1 and coroutine.status(co) == "suspended")
  ok, result = coroutine.resume(co)
  assert(ok and result == 3 and coroutine.status(co) == "suspended")
  assert(coroutine.resume(co) and coroutine.status(co) == "dead")
end

local function check_protected_reads()
  local marker, calls = {}, 0
  local function checked(value)
    if value % 10 == 0 then
      calls = calls + 1
      error(marker, 0)
    end
    return value
  end

  local ok, value, extra = pcall(checked, -7)
  assert(ok and value == -7 and extra == nil)
  ok, value = pcall(checked, 2.5)
  assert(ok and value == 2.5)
  ok, value = pcall(checked, -20)
  assert(not ok and value == marker and calls == 1)
  pcall(checked, 17) -- no requested results
  assert(pcall(checked, 18)) -- one requested result
  assert(select("#", pcall(checked, 19)) == 2)

  local function quotient(value, divisor)
    local remainder = value % divisor
    if remainder == 2 then return remainder end
    return value
  end
  ok, value = pcall(quotient, -1, 3)
  assert(ok and value == 2)
  assert(not pcall(quotient, 5, 0))

  local function add(value) return value + 1 end
  ok, value = pcall(add, math.maxinteger)
  assert(ok and value == math.mininteger)
  local additions = 0
  local operand = setmetatable({}, {__add = function(self, other)
    assert(other == 1)
    additions = additions + 1
    return self
  end})
  for _ = 1, 2 do
    ok, value = pcall(add, operand)
    assert(ok and rawequal(value, operand))
  end
  assert(additions == 2)

  local object = {}
  local function identity(value) return value end
  ok, value = pcall(identity, object)
  assert(ok and rawequal(value, object))
  assert(select("#", pcall(identity)) == 2)
  assert(select("#", pcall(function() end)) == 1)
  assert(not pcall(pcall))

  local seen = 0
  debug.sethook(function(kind)
    if kind == "call" and debug.getinfo(2, "f").func == checked then
      seen = seen + 1
    end
  end, "c")
  ok, value = pcall(checked, 3)
  debug.sethook()
  assert(ok and value == 3 and seen == 1)

  local function suspended() return pcall(coroutine.yield, "pause") end
  local co = coroutine.create(suspended)
  ok, value = coroutine.resume(co)
  assert(ok and value == "pause")
  ok, value, extra = coroutine.resume(co, marker)
  assert(ok and value and extra == marker and coroutine.status(co) == "dead")
end

local function check_binary_records()
  local pack, unpack = string.pack, string.unpack
  assert(pack(">i2 I2", -2, 0x1234) == "\255\254\18\52")
  assert(pack("<i2 I2", -2, 0x1234) == "\254\255\52\18")
  for _, endian in ipairs({"<", ">", "="}) do
    local format = endian .. "bB i3I5 jc4s1xz"
    local bytes = pack(format, -128, 255, -0x800000, 0x123456789a,
                       math.mininteger, "ab", "a\0b", "ended")
    local a, b, c, d, e, f, g, h, nextbyte = unpack(format, "_" .. bytes, 2)
    assert(a == -128 and b == 255 and c == -0x800000 and d == 0x123456789a)
    assert(e == math.mininteger and f == "ab\0\0" and g == "a\0b")
    assert(h == "ended" and nextbyte == #bytes + 2)
    a, b = unpack(endian .. "i2", "abc" .. pack(endian .. "i2", -123), -2)
    assert(a == -123 and b == 6)
  end

  assert(pack("I2\0x", "13") == pack("I2", 13))
  assert(pack("c0", "") == "")
  local empty, offset = unpack("c0", "")
  assert(empty == "" and offset == 1 and unpack("", "") == 1)
  local long = string.rep("b", 300)
  assert(unpack("s2", pack("s2", long)) == long)
  assert(unpack("d", pack("d", 2.5)) == 2.5)
  local aligned = pack("<!4bI4", 1, 0x12345678)
  assert(#aligned == 8 and select(2, unpack("<!4bI4", aligned)) == 0x12345678)

  local many = string.rep("B", 9)
  assert(select("#", unpack(many, pack(many, 1, 2, 3, 4, 5, 6, 7, 8, 9))) == 10)
  assert(not pcall(pack, "B", 256))
  assert(not pcall(pack, "s1", long))
  assert(not pcall(pack, "z", "a\0b"))
  assert(not pcall(pack, "I0", 1))
  assert(not pcall(unpack, "s1", "\5ab"))
  assert(not pcall(unpack, "z", "unfinished"))
  assert(not pcall(unpack, "I2", "a", 3))
end

local function check_date_records()
  local function hour(date, format, stamp) return date(format, stamp).hour end
  local function missing(date, format, stamp) return date(format, stamp)["sec\0more"] end

  local epoch = os.date("!*t", 0)
  assert(epoch.year == 1970 and epoch.month == 1 and epoch.day == 1)
  assert(epoch.hour == 0 and epoch.min == 0 and epoch.sec == 0)
  assert(epoch.yday == 1 and epoch.wday == 5 and epoch.isdst == false)
  assert(not rawequal(epoch, os.date("!*t", 0)))
  epoch.year = 9999
  assert(os.date("!*t", 0).year == 1970)
  for index = 1, 100 do epoch["extra" .. index] = index end
  epoch.month = nil
  assert(epoch.year == 9999 and epoch.extra100 == 100 and epoch.month == nil)
  for index = 1, 2 do collectgarbage("collect") end
  local fresh = os.date("!*t", 0)
  assert(fresh.year == 1970 and fresh.extra100 == nil and fresh.month == 1)

  for _, format in ipairs({"*t", "!*t"}) do
    for _, stamp in ipairs({-86401, -1, 0, 1700000000, 4107542400}) do
      local materialized = os.date(format, stamp)
      assert(hour(os.date, format, stamp) == materialized.hour)
      assert(missing(os.date, format, stamp) == nil)
      for _, key in ipairs({"year", "month", "day", "hour", "min", "sec", "yday", "wday", "isdst"}) do
        local read = assert(load(("local f, t = ...; return os.date(f, t).%s"):format(key)))
        assert(read(format, stamp) == materialized[key])
      end
    end
  end

  local ok, date = pcall(os.date, "!*t", math.maxinteger)
  local projected, result = pcall(hour, os.date, "!*t", math.maxinteger)
  assert(projected == ok)
  if ok then assert(result == date.hour) end

  local intercepted = 0
  local function replacement()
    return setmetatable({}, {__index = function(_, key)
      assert(key == "hour")
      intercepted = intercepted + 1
      return 123
    end})
  end
  assert(hour(replacement, "!*t", 0) == 123 and intercepted == 1)

  local calls, returns = 0, 0
  debug.sethook(function(kind)
    if debug.getinfo(2, "f").func == os.date then
      if kind == "call" then calls = calls + 1 end
      if kind == "return" then returns = returns + 1 end
    end
  end, "cr")
  local observed = hour(os.date, "!*t", 0)
  debug.sethook()
  assert(observed == 0 and calls == 1 and returns == 1)

  local written = {}
  local input = setmetatable({year = 2000, month = 1, day = 2}, {
    __newindex = function(t, key, value)
      written[key] = value
      rawset(t, key, value)
    end,
  })
  assert(type(os.time(input)) == "number")
  assert(written.hour == 12 and written.yday == 2 and written.wday == 1)
end

local function check_record_loops()
  local function fill(rows, n)
    for i = 1, n do
      rows[i] = { key = i, triple = i * 3, previous = i - 2,
                  next = i + 5, __metatable = 17 }
    end
    return rows
  end
  local n = 137
  local rows = fill({}, n)
  local saved = rows[n]
  assert(fill(rows, n) == rows and rows[n] ~= saved)
  local hooked_events = 0
  debug.sethook(function () hooked_events = hooked_events + 1 end, "", 1)
  local ordinary = fill({}, n)
  debug.sethook()
  assert(hooked_events >= n)
  for i = 1, n do
    local row = rows[i]
    assert(row.key == i and row.triple == i * 3 and row.previous == i - 2 and row.next == i + 5)
    assert(getmetatable(setmetatable({}, row)) == 17)
    local key, ordinary_key
    repeat
      key = next(row, key)
      ordinary_key = next(ordinary[i], ordinary_key)
      assert(key == ordinary_key)
    until key == nil
  end
  assert(saved.key == n and saved.triple == 3 * n)

  local observed, writes = {}, 0
  local virtual = setmetatable({}, {
    __newindex = function (_, key, row)
      writes = writes + 1
      observed[key] = row
    end,
  })
  fill(virtual, n)
  assert(writes == n and next(virtual) == nil and observed[n].next == n + 5)

  local function total(input)
    local sum = 0
    for i = 1, n do
      sum = sum + input[i].key + input[i].triple
    end
    return sum
  end
  local expected = 2 * n * (n + 1)
  assert(total(rows) == expected)
  rows[61] = setmetatable({key = 61}, {
    __index = function (_, key)
      assert(key == "triple")
      rows[62].key = 1
      return 183
    end,
  })
  assert(total(rows) == expected - 61)
  rows[71] = nil
  setmetatable(rows, { __index = function (_, key)
    assert(key == 71)
    return { key = 71, triple = 213 }
  end })
  assert(total(rows) == expected - 61)
end

local function check_resume_transfer()
  local arguments = { [2] = "second", [180] = "last" }
  local co = coroutine.create(function (...)
    local resumed = table.pack(coroutine.yield(...))
    assert(resumed.n == 3 and resumed[1] == nil and resumed[2] == "reply")
    assert(resumed[3] == nil)
    return coroutine.resume(coroutine.running(), resumed[2])
  end)
  local yielded = table.pack(coroutine.resume(co, table.unpack(arguments, 1, 180)))
  assert(yielded.n == 181 and yielded[1] == true and yielded[2] == nil)
  assert(yielded[3] == "second" and yielded[180] == nil and yielded[181] == "last")
  local ok, nested, message = coroutine.resume(co, nil, "reply", nil)
  assert(ok and nested == false and message:find("non-suspended coroutine", 1, true))
  assert(coroutine.status(co) == "dead")
end

local function check_builtin_yield()
  local yield = coroutine.yield
  local value = {}
  local function body(first)
    local reply = yield(nil, first)
    assert(reply == first)
    return yield(first, nil)
  end
  local co = coroutine.create(body)
  local first = table.pack(coroutine.resume(co, value))
  assert(first.n == 3 and first[1] and first[2] == nil and first[3] == value)
  assert(debug.getinfo(co, 0, "f").func == yield)
  assert(debug.getinfo(co, 1, "f").func == body)
  collectgarbage("collect")
  local second = table.pack(coroutine.resume(co, value))
  assert(second.n == 3 and second[1] and second[2] == value and second[3] == nil)
  assert(debug.getinfo(co, 0, "f").func == yield)
  assert(debug.getinfo(co, 1, "f").func == body)
  local last = table.pack(coroutine.resume(co, nil, value, nil))
  assert(last.n == 4 and last[1] and last[2] == nil and last[3] == value and last[4] == nil)
  assert(coroutine.status(co) == "dead")

  local events = {}
  local hooked = coroutine.create(function ()
    local v = yield(value)
    return v
  end)
  debug.sethook(hooked, function (event)
    if debug.getinfo(2, "f").func == yield then
      events[#events + 1] = event
    end
  end, "cr")
  local ok, yielded = coroutine.resume(hooked)
  assert(ok and yielded == value and #events == 1 and events[1] == "call")
  local resumed, returned = coroutine.resume(hooked, value)
  assert(resumed and returned == value and #events == 2 and events[2] == "return")

  local protected = coroutine.create(function ()
    local ok, result = pcall(function () return yield(value) end)
    assert(ok and result == value)
    return yield(result)
  end)
  ok, yielded = coroutine.resume(protected)
  assert(ok and yielded == value)
  resumed, returned = coroutine.resume(protected, value)
  assert(resumed and returned == value and coroutine.status(protected) == "suspended")
  resumed, returned = coroutine.resume(protected, value)
  assert(resumed and returned == value)

  local blocked = coroutine.create(function ()
    return string.gsub("a", "a", function ()
      local result = yield(value)
      return result
    end)
  end)
  local message
  ok, message = coroutine.resume(blocked)
  assert(not ok and message:find("yield across a C%-call boundary"))
end

local function check_chunk_loaders(mode)
  local members = {}
  for i = 1, 24 do members[i] = ("token%02d"):format(i) end
  local fields = {}
  for i, member in ipairs(members) do fields[i] = ("%q"):format(member) end
  local name = ("extended_identifier_"):rep(4)
  local source = ("local %s={%s}; return function() return %s, chunk_value, " ..
                  "1000023, 1000023.0, 1000023, 'token01' end")
                  :format(name, table.concat(fields, ","), name)

  local function read(data, format, width, env)
    local offset, calls = 1, 0
    return load(function ()
      calls = calls + 1
      if calls % 13 == 0 then
        collectgarbage("collect")
        local nested = assert(load("local reader_value=17; return reader_value"))
        assert(nested() == 17)
        local failed, why = load("local =broken")
        assert(failed == nil and why:find("near", 1, true))
      end
      if offset > #data then return nil end
      local piece = data:sub(offset, offset + width - 1)
      offset = offset + #piece
      return piece
    end, "=chunk fixture", format, env)
  end

  local first = assert(read(source, "t", 7, { chunk_value = {} }))
  local chunk = string.dump(first)
  for _, input in ipairs({ { source, "t" }, { chunk, "b" } }) do
    local expected = {}
    local program = assert(read(input[1], input[2], 17, { chunk_value = expected }))
    local repeated = assert(load(input[1], "=chunk fixture", input[2], { chunk_value = expected }))
    assert(program ~= repeated and program() ~= repeated())
    local values, observed, integer, float, duplicate, member = program()()
    assert(observed == expected and member == members[1] and integer == duplicate)
    assert(math.type(integer) == "integer" and math.type(float) == "float" and integer == float)
    for i, value in ipairs(values) do assert(value == members[i]) end
    assert(#values == #members)
  end
  local broken, message = read(chunk:sub(1, #chunk - 2), "b", 17, {})
  assert(broken == nil and message:find("truncated chunk", 1, true))
  collectgarbage(mode)
  assert(assert(load("return 42"))() == 42)
end

local function check_module_names()
  local registry = debug.getregistry()
  local loaded, preload = registry._LOADED, registry._PRELOAD
  local values, events = {}, {}
  registry._LOADED = setmetatable({}, {
    __index = values,
    __newindex = function(_, key, value)
      events[#events + 1] = key
      values[key] = value
    end,
  })
  registry._PRELOAD = setmetatable({}, {
    __index = function(_, key)
      return function(name, origin)
        assert(name:gsub("%z.*", "") == key and origin == ":preload:")
        collectgarbage("collect")
        if key == "use_true" then return nil end
        return {name = name}
      end
    end,
  })
  for _, name in ipairs({"ordinary", "prefix\0suffix", string.rep("wide", 20), 813}) do
    local original = tostring(name)
    local value, origin = require(name)
    assert(value.name == original and origin == ":preload:")
    local same = table.pack(require(name))
    assert(same.n == 1 and same[1] == value)
    local key = original:gsub("%z.*", "")
    assert(values[key] == value and events[#events] == key)
  end
  local default, origin = require("use_true")
  assert(default == true and origin == ":preload:" and #events == 5)

  local first = package.searchers[1]
  package.searchers[1] = function(key)
    assert(key == "changed")
    return function(name, origin)
      assert(name == "changed\0argument" and origin == values)
      return false
    end, values
  end
  for _ = 1, 2 do
    local value, origin = require("changed\0argument")
    assert(value == false and origin == values)
  end
  assert(#events == 7 and values.changed == false)
  package.searchers[1] = first
  registry._LOADED, registry._PRELOAD = loaded, preload
end

local function check_text_io()
  local minimum, maximum = "-9223372036854775808", "9223372036854775807"
  assert(tostring(math.mininteger) == minimum and tostring(math.maxinteger) == maximum)
  assert(string.format("%i/%d/%u", minimum, math.maxinteger, -1) ==
    minimum .. "/" .. maximum .. "/18446744073709551615")
  assert(string.format("%%|%05d\0%i", -17, 7) == "%|-0017\0" .. "7")
  assert(not pcall(string.format, "%d", 0.5))
  assert(tonumber("+999999999999999999") == 999999999999999999)
  assert(tonumber(minimum) == math.mininteger and tonumber(maximum) == math.maxinteger)
  assert(math.type(tonumber("9223372036854775808")) == "float")
  assert(tonumber("\t-23\n") == -23 and tonumber("0x20") == 32)
  assert(tonumber("21\0") == nil and tonumber("21", 8) == 17)

  local long = string.rep("x", 8192) .. "\0x"
  local prefix = "\n" .. minimum .. "," .. maximum .. "\n"
  local tail = "\0tail"
  for _, buffering in ipairs({"full", "line", "no"}) do
    local file <close> = assert(io.tmpfile())
    assert(file:setvbuf(buffering))
    assert(file:write("\n", math.mininteger, ",", math.maxinteger, "\n", long, "\n", tail))
    assert(file:seek("set") == 0)
    assert(file:read("l") == "")
    assert(file:read("n") == math.mininteger and file:read(1) == ",")
    assert(file:read("L") == maximum .. "\n")
    assert(file:seek() == #prefix)
    local nextline = file:lines("L")
    assert(nextline() == long .. "\n" and nextline() == tail and nextline() == nil)
    assert(file:seek() == #prefix + #long + 1 + #tail)
    assert(file:seek("set", #prefix) == #prefix and file:read("l") == long)
  end

  local file <close> = assert(io.tmpfile())
  assert(file:write("ready\n") == file)
  local lengths = { 127, 128, 129, 1023, 1024, 1025 }
  for _, length in ipairs(lengths) do
    assert(file:write(string.rep("x", length - 1), "\0", "\n") == file)
  end
  assert(file:write(123, "\n") == file)
  local ok, message = pcall(file.write, file, "prefix", 17, {}, "skipped")
  assert(not ok and message:find("string expected", 1, true))
  assert(file:seek("set") == 0 and file:read("L") == "ready\n")
  local nextline = file:lines()
  for _, length in ipairs(lengths) do
    assert(nextline() == string.rep("x", length - 1) .. "\0")
  end
  assert(nextline() == "123" and nextline() == "prefix17" and nextline() == nil)

  local path = os.tmpname()
  do
    local writer <close> = assert(io.open(path, "w"))
    local reader <close> = assert(io.open(path, "r"))
    assert(writer:setvbuf("line"))
    assert(writer:write(314, "\n"))
    assert(reader:read("l") == "314")
  end
  assert(os.remove(path))
end

for _, mode in ipairs({"incremental", "generational"}) do
  collectgarbage(mode)
  check_loops()
  check_vector_loops()
  check_field_loops()
  check_callback_plans()
  check_writes()
  check_pattern_runs()
  check_capture_loops()
  check_protected_reads()
  check_binary_records()
  check_date_records()
  check_record_loops()
  check_resume_transfer()
  check_builtin_yield()
  check_chunk_loaders(mode)
  check_module_names()
  check_text_io()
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
