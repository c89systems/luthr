local function equal(actual, expected)
  assert(actual == expected)
end
equal(math.maxinteger + 1, math.mininteger)
equal((0xff & 0x39) ~ 0x10, 0x29)
equal(7 // 3, 2)
equal(-7 // 3, -3)

do
  -- Keep recursive frames visible even when the VM reuses dispatch state.
  local function walk(node)
    if node.done then return node.value end
    local rest = walk(node.child)
    return node.value + rest
  end
  local leaf = {done=true, value=42}
  local root = leaf
  for i = 1, 48 do root = {value=i, child=root} end
  for _ = 1, 64 do equal(walk(root), 1218) end
  local calls, returns = 0, 0
  debug.sethook(function(kind)
    if debug.getinfo(2, 'f').func == walk then
      if kind == 'call' then calls = calls + 1 end
      if kind == 'return' then returns = returns + 1 end
    end
  end, 'cr')
  equal(walk(root), 1218)
  debug.sethook()
  equal(calls, 49)
  equal(returns, calls)

  -- Both the test and the return can invoke a yielding __index.
  leaf.done, leaf.value = nil, nil
  setmetatable(leaf, {__index = function(_, key)
    return coroutine.yield(key)
  end})
  local thread = coroutine.create(walk)
  local function resume(...)
    local ok, value = coroutine.resume(thread, ...)
    assert(ok, value)
    return value
  end
  equal(resume(root), 'done')
  local depth = 0
  for i = 1, 64 do
    local frame = debug.getinfo(thread, i, 'f')
    if not frame then break end
    if frame.func == walk then depth = depth + 1 end
  end
  equal(depth, 49)
  equal(resume(true), 'value')
  collectgarbage('collect')
  equal(resume(43), 1219)
  equal(coroutine.status(thread), 'dead')

  -- A yield in a second child must preserve the first result and each
  -- caller's locals, including across a collection while suspended.
  local function sum(row)
    if row.leaf then return row.value end
    local left = sum(row.left)
    return left + sum(row.right)
  end
  local tip = {leaf=true, value=4}
  local branch = {left={leaf=true, value=3}, right=tip}
  local tree = {left=branch, right={leaf=true, value=5}}
  for _ = 1, 100 do equal(sum(tree), 12) end
  tip.value = nil
  setmetatable(tip, {__index = function(_, key)
    return coroutine.yield(key)
  end})
  thread = coroutine.create(sum)
  equal(resume(tree), 'value')
  local rows = {tip, branch, tree}
  local count = 0
  for i = 1, 16 do
    local frame = debug.getinfo(thread, i, 'f')
    if not frame then break end
    if frame.func == sum then
      count = count + 1
      local name, row = debug.getlocal(thread, i, 1)
      equal(name, 'row')
      equal(row, rows[count])
      if row == branch then
        local slot, first = debug.getlocal(thread, i, 2)
        equal(slot, 'left')
        equal(first, 3)
      end
    end
  end
  equal(count, 3)
  collectgarbage('collect')
  equal(resume(8), 16)
  equal(coroutine.status(thread), 'dead')

  -- A suspended constructor can acquire a metatable before its child
  -- returns. Resume both remaining stores through the live __newindex.
  local function build(n, source)
    local row = {number=n}
    if n > 0 then row.child = build(n-1, source) end
    row.payload = source.value
    return row
  end
  local source = {value=42}
  for _ = 1, 100 do equal(build(3, source).child.payload, 42) end
  source.value = nil
  setmetatable(source, {__index = function(t, key)
    rawset(t, key, coroutine.yield(key))
    return t[key]
  end})
  thread = coroutine.create(build)
  equal(resume(3, source), 'value')
  local parent
  for i = 1, 16 do
    local frame = debug.getinfo(thread, i, 'f')
    if not frame then break end
    if frame.func == build then
      local name, row = debug.getlocal(thread, i, 3)
      equal(name, 'row')
      if row.number == 1 then parent = row end
    end
  end
  local writes = {}
  setmetatable(assert(parent), {__newindex = function(t, key, value)
    writes[#writes+1] = key
    rawset(t, key, value)
  end})
  collectgarbage('collect')
  local result = resume(73)
  equal(result.child.child, parent)
  equal(parent.child.payload, 73)
  equal(parent.payload, 73)
  equal(table.concat(writes, ','), 'child,payload')

  -- Calls can share bytecode while their captured values differ.
  local function make(weight)
    return function(chain, i)
      if i == 0 then return weight end
      local value, extra = chain[i](chain, i - 1)
      assert(extra == nil)
      return weight + value
    end
  end
  local a, b = make(1), make(10)
  local chain = {a, b, b, a, a}
  for _ = 1, 32 do equal(a(chain, #chain), 24) end
end

do
  local function scan(row, divisor, limit)
    local sum = 0
    for i = 1, 512 do
      local value = row.values[i]
      local q = value // divisor
      if q < limit then error("low quotient") end
      sum = sum + (((q | 4) ~ i) & 255)
    end
    return sum
  end
  local row = {values = {}}
  local min = math.mininteger
  for i = 1, 512 do row.values[i] = i - 250 end
  row.values[1] = min
  for _, divisor in ipairs({2, -3, -1, min, 3.5}) do
    local expected = 0
    for i, v in ipairs(row.values) do
      expected = expected + ((((v // divisor) | 4) ~ i) & 255)
    end
    equal(scan(row, divisor, min), expected)
  end
  local ok, err = pcall(scan, row, 0, min)
  assert(not ok and err:match("zero"))
  ok, err = pcall(scan, row, 1, 0)
  assert(not ok and err:match("low quotient"))

  -- Suspend on a miss after warmup. A replacement must be visible to
  -- the next lookup without replaying the suspended instruction.
  local expected = scan(row, 2, min)
  local old = row.values
  local fresh = {table.unpack(old)}
  old[321] = nil
  setmetatable(old, {__index = function(_, k)
    coroutine.yield(k)
    return fresh[k]
  end})
  local reader = coroutine.wrap(scan)
  equal(reader(row, 2, min), 321)
  row.values = fresh
  old[322] = false
  collectgarbage("collect")
  equal(reader(), expected)
end

do
  local function sum(first, last, step, value)
    for i = first, last, step do value = value + i end
    return value
  end
  equal(sum(1, 20000, 1, 0), 200010000)
  equal(sum(20000, 2, -2, math.maxinteger), math.maxinteger + 100010000)
  equal(sum(math.maxinteger - 20000, math.maxinteger, 1, 0),
        20001 * math.maxinteger - 200010000)
  equal(sum(1, 1000, 1, 0.5), 500500.5)
  equal(sum(1.0, 1000.0, 1.0, 0), 500500.0)
  equal(sum(10, 1, 2, 42), 42)

  local adds = 0
  local seed = setmetatable({}, {__add = function(_, i)
    adds = adds + 1
    return i + 41
  end})
  equal(sum(1, 1000, 1, seed), 500541)
  equal(adds, 1)

  local function transform(value, factor)
    for i = 2500, -2500, -3 do
      value = value * 3 + i * factor - 7
    end
    return value
  end
  local i, expected = 2500, math.mininteger
  while i >= -2500 do
    expected = expected * 3 + i * 19 - 7
    i = i - 3
  end
  equal(transform(math.mininteger, 19), expected)

  local hooks = 0
  debug.sethook(function()
    if debug.getinfo(2, 'f').func == sum then hooks = hooks + 1 end
  end, '', 1)
  equal(sum(1, 1000, 1, 0), 500500)
  debug.sethook()
  assert(hooks > 2000)
end

do
  local function sum(first, last, step, total)
    for i = first, last, step do
      local row = {i, i + 1, i + 2, label = 'row'}
      total = total + row[2]
    end
    return total
  end
  equal(sum(1, 1024, 1, 0), 525824)
  equal(sum(1024, 1, -1, 2), 525826)
  equal(sum(math.maxinteger - 511, math.maxinteger, 1, 0),
        512 * math.maxinteger - 512 * 511 // 2 + 512)
  local stripped = assert(load(string.dump(sum, true), '=literal', 'b'))
  equal(stripped(1, 1024, 1, 0), 525824)

  local adds = 0
  local seed = setmetatable({}, {__add = function(_, element)
    adds = adds + 1
    return element + 41
  end})
  equal(sum(1, 1024, 1, seed), 525865)
  equal(adds, 1)

  local seen = 0
  debug.sethook(function()
    if debug.getinfo(2, 'f').func == sum then
      for i = 1, 8 do
        local name, row = debug.getlocal(2, i)
        if name == 'row' then
          assert(row.label == 'row' and row[2] == row[1] + 1)
          seen = seen + 1
        end
      end
    end
  end, '', 1)
  equal(sum(1, 64, 1, 0), 2144)
  debug.sethook()
  assert(seen >= 64)

  local function sum_pair(n)
    local total = 0
    for i = 1, n do
      local row = {i, i + 1, i + 2, label = 'row'}
      total = total + row[2] + row[1]
    end
    return total
  end
  equal(sum_pair(512), 512 * 514)

  local aliases, total = {}, 0
  for i = 1, 512 do
    local row = {i, i + 1, i + 2, label = 'row'}
    aliases[i] = row
    total = total + row[2] + row[1]
  end
  equal(total, 512 * 514)
  for i = 1, #aliases do
    assert(aliases[i][1] == i and aliases[i][2] == i + 1)
    assert(aliases[i] ~= aliases[i + 1])
  end
end

do
  local function reduce(first, last, step, total, prepare)
    local function add(value) total = total + value end
    if prepare then prepare(add) end
    for i = first, last, step do add(i) end
    return total
  end
  equal(reduce(1, 2000, 1, 0), 2001000)
  equal(reduce(2000, 2, -2, math.maxinteger), math.maxinteger + 1001000)
  equal(reduce(1, 2000, 1, 0.5), 2001000.5)
  equal(reduce(1, 2000, 1, 0,
    function(add) debug.setupvalue(add, 1, 17) end), 2001017)

  local additions = 0
  local seed = setmetatable({}, {__add = function(_, value)
    additions = additions + 1
    return value + 3
  end})
  equal(reduce(1, 2000, 1, seed), 2001003)
  equal(additions, 1)

  local other = 11
  local function getother() return other end
  equal(reduce(1, 2000, 1, 7,
    function(add) debug.upvaluejoin(add, 1, getother, 1) end), 7)
  equal(other, 2001011)

  local calls = 0
  local result = reduce(1, 64, 1, 0, function(add)
    debug.sethook(function()
      if debug.getinfo(2, 'f').func == add then calls = calls + 1 end
    end, 'c')
  end)
  debug.sethook()
  equal(result, 2080)
  equal(calls, 64)

  local function transformed(count)
    local total = 0
    local function add(first, second) total = total + second end
    for i = 1, count do add(i, i * 5 + 2) end
    return total
  end
  equal(transformed(2000), 10009000)
  local stripped = assert(load(string.dump(transformed, true), '=reduction', 'b'))
  equal(stripped(2000), 10009000)

  -- The argument reads the same cell that the callee updates.
  local function dependent(n)
    local total = 1
    local function add(value) total = total + value end
    for i = 1, n do add(total + i) end
    return total
  end
  equal(dependent(10), 3060)
end

do
  local function squares(first, last, step, sum)
    for i = first, last, step do
      local value = i * 0.25
      sum = sum + value * value
    end
    return sum
  end

  local function reference(first, last, step, sum)
    local i = first
    while (step > 0 and i <= last) or (step < 0 and i >= last) do
      local value = i * 0.25
      sum = sum + value * value
      i = i + step
    end
    return sum
  end

  for _, range in ipairs({
    {1, 2000, 1},
    {1500, -1500, -3},
    {(1 << 31) - 100, (1 << 31) + 100, 1},
    {-(1 << 31) + 100, -(1 << 31) - 100, -1},
    {math.maxinteger - 2000, math.maxinteger - 2, 1},
    {math.mininteger + 2000, math.mininteger + 2, -1},
  }) do
    local first, last, step = table.unpack(range)
    local result = squares(first, last, step, 0)
    assert(math.type(result) == 'float')
    assert(string.pack('n', result) == string.pack('n', reference(first, last, step, 0)))
  end

  local additions = 0
  local seed = setmetatable({}, {__add = function(_, value)
    additions = additions + 1
    return 40.0 + value
  end})
  equal(squares(1, 1000, 1, seed), reference(1, 1000, 1, 40.0))
  equal(additions, 1)

  local function multiply_add(a, b, sum)
    for i = 1, 300 do
      local prepared = a * 1.0
      local product = prepared * b
      sum = sum + product
    end
    return sum
  end
  equal(multiply_add(1 + 2^-27, 1 - 2^-27, -300.0), 0.0)
  local nan = multiply_add(0.0, math.huge, 0.0)
  assert(nan ~= nan)

  local function accumulated(n, sum, factor)
    local last = 0.0
    for i = 1, n do
      local value = i * 0.25
      last = value * factor
      sum = sum - last
    end
    return sum, last
  end
  local result, last = accumulated(41, 12.0, 2.0)
  equal(result, -418.5)
  equal(last, 20.5)

  local function multiply(value)
    for i = 1, 300 do value = value * 1.0 end
    return value
  end
  equal(1 / multiply(-0.0), -math.huge)
end

do
  local total = 0
  local function add(value) total = total + value end
  local function add_reversed(value) total = value + total end
  for i = 1, 2000 do add(i); add_reversed(i) end
  equal(total, 4002000)
  total = math.maxinteger
  assert(add(1) == nil and total == math.mininteger)
  total = 2.5
  assert(add_reversed(2) == nil and total == 4.5)

  local calls = 0
  total = setmetatable({}, {__add = function(left, right)
    assert(left == 31 and right == total)
    calls = calls + 1
    return 42
  end})
  assert(add_reversed(31) == nil and total == 42 and calls == 1)

  local observed
  debug.sethook(function()
    if debug.getinfo(2, 'f').func == add then
      observed = debug.getlocal(2, 1)
    end
  end, 'c')
  add(1)
  debug.sethook()
  assert(total == 43 and observed == 'value')
end

local mt = {__add=function(a,b) return a.value+b.value end,
  __index=function(_,key) return key..'!' end,
  __len=function() return 42 end}
local object = setmetatable({value=20},mt)
equal(object+setmetatable({value=22},mt),42)
equal(object.missing,'missing!')
equal(#object,42)
local packed = table.pack(nil,42,nil)
equal(packed.n,3)
local a,b,c = table.unpack(packed,1,3)
assert(a==nil and b==42 and c==nil)

do
  local function add(t, delta)
    t.value = t.value + delta
    t.value = t.value + 1
    return t
  end

  local counter = {value = math.maxinteger}
  assert(add(counter, 0).value == math.mininteger)
  assert(add(counter, 2).value == math.mininteger + 3)
  counter.value = 39.5
  assert(add(counter, 1.5).value == 42.0 and math.type(counter.value) == 'float')

  local reads, adds, writes = 0, 0, 0
  local operand = setmetatable({}, {__add = function(_, delta)
    adds = adds + 1
    return 39 + delta
  end})
  local proxy = setmetatable({}, {
    __index = function(_, key)
      assert(key == 'value')
      reads = reads + 1
      return operand
    end,
    __newindex = function(t, key, value)
      assert(key == 'value' and value == 41)
      writes = writes + 1
      rawset(t, key, value)
    end,
  })
  assert(add(proxy, 2).value == 42)
  assert(reads == 1 and adds == 1 and writes == 1)

  local function add_captured(t, delta)
    local function replace() delta = 40 end
    replace()
    t.value = t.value + delta
    return t.value
  end
  counter.value = 2
  assert(add_captured(counter, 0) == 42)

  counter.value = 1
  local steps = 0
  debug.sethook(function(event)
    if event == 'count' and debug.getinfo(2, 'f').func == add then
      steps = steps + 1
      if steps == 2 then assert(debug.setlocal(2, 2, 40) == 'delta') end
    end
  end, '', 1)
  local result = add(counter, 0).value
  debug.sethook()
  assert(result == 42 and steps == 7)
end

do
  local floor, ceil, sqrt = math.floor, math.ceil, math.sqrt
  assert(floor(math.maxinteger) == math.maxinteger)
  assert(ceil(math.mininteger) == math.mininteger)
  assert(floor(-3.25) == -4 and ceil(-3.25) == -3)
  assert(math.type(floor(2^80)) == 'float' and floor(2^80) == 2^80)
  assert(floor(math.huge) == math.huge and floor('42.5') == 42)
  assert(math.type(sqrt(1)) == 'float' and sqrt('4') == 2.0)
  assert(math.abs(math.mininteger) == math.mininteger)
  assert(1 / math.sin(-0.0) == -math.huge and sqrt(-1) ~= sqrt(-1))
  local whole, fraction = math.modf(-1.25)
  assert(whole == -1 and math.type(whole) == 'integer' and fraction == -0.25)
  whole, fraction = math.modf(math.huge)
  assert(whole == math.huge and math.type(fraction) == 'float' and fraction == 0)
  local fraction, exponent = math.frexp(40)
  assert(fraction == 0.625 and exponent == 6 and math.type(exponent) == 'integer')
  local ok, err = pcall(sqrt, {})
  assert(not ok and err:find('number expected', 1, true))

  local calls = 0
  debug.sethook(function(event)
    if event == 'call' and debug.getinfo(2, 'f').func == floor then
      calls = calls + 1
      assert(debug.setlocal(2, 1, 41.5))
    end
  end, 'c')
  local observed = floor(0)
  debug.sethook()
  assert(observed == 41 and calls == 1)
end

do
  local expected = {
    year = 1970, month = 1, day = 1, hour = 0, min = 0, sec = 0,
    yday = 1, wday = 5, isdst = false,
  }
  local first, second = os.date('!*t', 0), os.date('!*t', 0)
  assert(first ~= second and getmetatable(first) == nil)
  first.year = 2000
  collectgarbage('collect')
  for key, value in pairs(expected) do
    assert(rawget(second, key) == value)
  end
  for key in pairs(second) do assert(expected[key] ~= nil) end
  assert(first.year == 2000 and second.year == 1970)
  first.month = nil
  for i = 1, 32 do first['extra' .. i] = i end
  collectgarbage('collect')
  for key, value in pairs(expected) do
    if key == 'month' then assert(first[key] == nil and second[key] == value)
    elseif key ~= 'year' then assert(first[key] == value and second[key] == value) end
  end
  for i = 1, 32 do assert(first['extra' .. i] == i and second['extra' .. i] == nil) end

  local input = {year=2000, month=2, day=29}
  local normalized = {}
  local proxy = setmetatable({}, {__index=input, __newindex=function(_, key, value)
    normalized[key] = value
  end})
  assert(os.time(proxy))
  assert(next(proxy) == nil and normalized.year == 2000 and
         normalized.month == 2 and normalized.day == 29 and
         normalized.hour == 12 and normalized.min == 0 and normalized.sec == 0 and
         normalized.yday == 60 and normalized.wday == 3)
end

do
  local date = os.date
  local function second(callee, format, timestamp)
    return callee(format, timestamp).sec
  end
  local function fields(format, timestamp)
    return date(format, timestamp).year, date(format, timestamp).month,
           date(format, timestamp).day, date(format, timestamp).hour,
           date(format, timestamp).min, date(format, timestamp).sec,
           date(format, timestamp).yday, date(format, timestamp).wday,
           date(format, timestamp).isdst
  end
  local names = {'year', 'month', 'day', 'hour', 'min', 'sec', 'yday', 'wday', 'isdst'}
  for _, format in ipairs{'!*t', '*t'} do
    for _, timestamp in ipairs{-1, 0, 951782400, 2147483648} do
      local whole = date(format, timestamp)
      local projected = {fields(format, timestamp)}
      for index, name in ipairs(names) do assert(projected[index] == whole[name]) end
    end
  end
  assert(second(date, '!*t', 59.0) == 59)
  assert(second(date, '%Y', 0) == nil)
  assert(second(function() return {sec = 42} end, '!*t', 0) == 42)
  assert(not pcall(second, date, '!*t', math.maxinteger))
  local function absent(callee, a, b)
    return callee(a, b, false).missing
  end
  local function target() end
  assert(absent(date, '!*t', 59) == nil)
  assert(absent(debug.getinfo, target, 'f') == nil)
  assert(absent(function(a, b, c)
    assert(a == target and b == 'f' and c == false)
    return {missing = target}
  end, target, 'f') == target)

  local calls, returns = 0, 0
  debug.sethook(function(event)
    if debug.getinfo(2, 'f').func == date then
      if event == 'call' then
        calls = calls + 1
        assert(debug.setlocal(2, 2, 59))
      elseif event == 'return' then
        returns = returns + 1
      end
    end
  end, 'cr')
  local observed = second(date, '!*t', 0)
  debug.sethook()
  assert(observed == 59 and calls == 1 and returns == 1)
end

do
  local difftime = os.difftime
  assert(difftime(19, 20) == -1 and math.type(difftime(20, 19)) == 'float')
  assert(difftime('20', 19.0) == 1 and select('#', difftime(20, 19, false)) == 1)
  local ok, err = pcall(difftime, 1)
  assert(not ok and err:find('#2', 1, true))
  ok, err = pcall(difftime, 1.5, 1)
  assert(not ok and err:find('integer', 1, true))
  ok, err = pcall(difftime, math.maxinteger, math.mininteger)
  if ok then assert(difftime(math.maxinteger, math.mininteger) == err) end

  local calls = 0
  debug.sethook(function(event)
    if event == 'call' and debug.getinfo(2, 'f').func == difftime then
      calls = calls + 1
      assert(debug.setlocal(2, 1, 21))
    end
  end, 'c')
  local elapsed = difftime(18, 19)
  debug.sethook()
  assert(elapsed == 2 and calls == 1)

  local function sum_deltas(finish)
    local sum = 0
    for i = 1, 200 do sum = sum + math.tointeger(difftime(finish, i)) end
    return sum
  end
  assert(sum_deltas(202) == 20300 and sum_deltas('202') == 20300)
  local split, sum = math.modf, 0
  for i = 1, 200 do
    local whole, fraction = split(i + 0.5)
    sum = sum + whole + 2 * fraction
  end
  assert(sum == 20300)
end

do
  local token = {}
  local callable = setmetatable({}, {__call=function(_, ...) return ... end})
  local many = {[1]=token,[96]=42}
  local results = table.pack(pcall(callable, table.unpack(many, 1, 96)))
  assert(results.n == 97 and results[1] == true and results[2] == token and
         results[3] == nil and results[97] == 42)

  local thread = coroutine.create(function()
    return xpcall(function(...)
      coroutine.yield(...)
      error(token, 0)
    end, function(err) return {err} end, 41, nil, 42)
  end)
  local yielded = table.pack(coroutine.resume(thread))
  assert(yielded.n == 4 and yielded[1] and yielded[2] == 41 and
         yielded[3] == nil and yielded[4] == 42)
  local resumed, ok, err = coroutine.resume(thread)
  assert(resumed and ok == false and err[1] == token)

  ok, err = pcall(pcall)
  assert(not ok and err:find('value expected', 1, true))
  ok, err = pcall(xpcall, callable)
  assert(not ok and err:find('function expected', 1, true))

  local guarded_call = xpcall
  local handled, closed = 0, 0
  local function handler(value)
    assert(value == token)
    handled = handled + 1
    return {value}
  end
  local function guarded()
    local resource <close> = setmetatable({}, {__close=function(_, failure)
      assert(failure ~= nil)
      closed = closed + 1
    end})
    assert(debug.getinfo(2, 'f').func == guarded_call)
    coroutine.yield(token)
    error(token, 0)
  end
  thread = coroutine.create(function()
    for _ = 1, 3 do
      local succeeded, failure = guarded_call(guarded, handler)
      assert(not succeeded and failure[1] == token)
    end
    return handled, closed
  end)
  for _ = 1, 3 do
    local resumed, value = coroutine.resume(thread)
    assert(resumed and value == token)
  end
  local completed, calls, cleanups = coroutine.resume(thread)
  assert(completed and calls == 3 and cleanups == 3)
end

do
  local function pointer(value) return string.format('%p', value) end
  local originals = {}
  for i = 0, 63 do
    local part = string.char(i, 91, 117, 6, 202)
    local original = part:rep(6)
    local expected = pointer(original)
    assert(pointer(part:rep(6)) == expected)
    assert(pointer(string.pack('c30', original)) == expected)
    assert(pointer((original .. '!'):match('^(.*)!$')) == expected)
    local unpacked, nextpos = string.unpack('c30', original .. '!')
    assert(pointer(unpacked) == expected and nextpos == 31)
    originals[i + 1] = original
    collectgarbage('step', 1)
  end
  collectgarbage('collect')
  for i = 0, 63 do
    local reconstructed = string.char(i, 91, 117, 6, 202):rep(6)
    assert(pointer(reconstructed) == pointer(originals[i + 1]))
  end

  local streamed = ('ab\0c'):rep(640)
  local half = ('ab\0c'):rep(320)
  local joined = half .. half
  assert(streamed == joined and ({[streamed] = true})[joined])
end

do
  local function unless_remainder(value)
    if value % 8 == 3 then error(value, 0) end
    return value
  end
  local function with_remainder(value)
    if value % 8 == 3 then return value end
    error(value, 0)
  end
  local failures = 0
  local function handle(value)
    failures = failures + 1
    return value
  end
  for i = -32, 31 do
    local ok, value = pcall(unless_remainder, i)
    assert(ok == (i % 8 ~= 3) and value == i)
    ok, value = xpcall(with_remainder, handle, i)
    assert(ok == (i % 8 == 3) and value == i)
  end
  assert(failures == 56)

  local reload = assert(load(string.dump(with_remainder)))
  for _, input in ipairs({math.mininteger + 3, -5, 3.0, '3'}) do
    local ok, value = pcall(reload, input)
    assert(ok and value == input and math.type(value) == math.type(input))
  end
  local mod_calls = 0
  local token = setmetatable({}, {__mod=function(_, divisor)
    assert(divisor == 8)
    mod_calls = mod_calls + 1
    return 3
  end})
  local ok, value = pcall(reload, token)
  assert(ok and value == token and mod_calls == 1)

  -- Exercise the largest folded mask, an oversized mask and divisors
  -- where masking would give the wrong answer. Keep the error payload.
  for _, divisor in ipairs({2, 6, 32768, 65536, -4}) do
    local source = ('return function(v) if v %% %d ~= 1 then error(v, 0) end return v end'):format(divisor)
    local check = assert(load(source))()
    for _, n in ipairs({math.mininteger + 1, -32767, -3, 1, 5, 32769, math.maxinteger}) do
      local success, result = pcall(check, n)
      assert(success == (n % divisor == 1) and result == n)
    end
  end
end

do
  local function identity(value) return value end
  local function empty() end
  local function choose(value, increment)
    if increment then return value + 3 end
    return value
  end
  local seen = 0
  local object = setmetatable({}, {__add=function(self, amount)
    assert(amount == 3)
    seen = seen + 1
    return self
  end})
  local first, second = identity(object)
  assert(first == object and second == nil and identity() == nil)
  assert(select('#', identity(object)) == 1 and select('#', empty()) == 0)
  local sum = 0
  for i = 1, 200 do sum = sum + choose(i, true) end
  assert(sum == 20700 and choose(object, false) == object and seen == 0)
  assert(choose(object, true) == object and seen == 1)
  debug.sethook(function(event)
    if event == 'call' and debug.getinfo(2, 'f').func == choose then
      assert(debug.setlocal(2, 1, 40))
    end
  end, 'c')
  local hooked = choose(1, true)
  debug.sethook()
  assert(hooked == 43)
end

do
  local function fixed(first, last)
    return {first, nil, last, name='list'}
  end
  local left, right = {}, {}
  local list = fixed(left, right)
  assert(list[1]==left and list[2]==nil and list[3]==right and list.name=='list')

  local thread = coroutine.create(function()
    local function tail()
      coroutine.yield('constructing')
      return {41}, nil, {42}
    end
    return {'first', tail()}
  end)
  local ok, phase = coroutine.resume(thread)
  assert(ok and phase=='constructing')
  local partial
  for i=1,8 do
    local _, value = debug.getlocal(thread,2,i)
    if type(value)=='table' then
      partial=value
      break
    end
  end
  assert(partial)
  partial[2] = {'displaced'}
  collectgarbage('collect')
  local completed, result = coroutine.resume(thread)
  assert(completed and rawequal(result,partial))
  collectgarbage('collect')
  assert(result[1]=='first' and result[2][1]==41 and
         result[3]==nil and result[4][1]==42)
end

do
  local token = {}
  local function tailassert(...)
    return assert(...)
  end
  local results = table.pack(tailassert(token,nil,42,nil))
  assert(results.n==4 and results[1]==token and results[2]==nil and
         results[3]==42 and results[4]==nil)
  local x,y,z = assert(true,42)
  assert(x==true and y==42 and z==nil)
  local callable = setmetatable({}, {__call=assert})
  x,y = callable(42)
  assert(x==callable and y==42)
  local failed, err = pcall(function() assert(false,token) end)
  assert(not failed and rawequal(err,token))
  assert(not pcall(function() assert() end))
  assert(select('#suffix',token,nil,42)==3)
  results = table.pack(select(-2,token,nil,42))
  assert(results.n==2 and results[1]==nil and results[2]==42)
  assert(select('2',token,42)==42 and select('#',select(100,token))==0)
  assert(not pcall(function() select(0,token) end))
  local t = setmetatable({[1]=token},mt)
  assert(rawequal(rawget(t,1.0),token) and rawget(t,'missing')==nil)
  assert(rawequal(1,1.0) and not rawequal({},{}))
  x,y = rawequal(t,t)
  assert(x==true and y==nil)
  x,y = string.byte('')
  assert(x==nil and y==nil)
  assert(not pcall(function() rawget(false,1) end))
  assert(not pcall(function() rawequal(token) end))

  local target, events = assert, {}
  debug.sethook(function(event)
    if debug.getinfo(2,'f').func == target then
      events[#events+1] = event
    end
  end,'cr')
  local observed = target(token)
  debug.sethook()
  assert(observed==token and table.concat(events,',')=='call,return')
end

do
  local convert = tonumber
  local a,b = convert(' +0x2a ',nil,'ignored')
  assert(a==42 and b==nil and math.type(a)=='integer')
  assert(convert(1.5)==1.5 and math.type(convert('1.5'))=='float')
  assert(convert('2a',16)==42 and convert(string.rep(' ',128)..'42')==42)
  assert(select('#',convert('42\0suffix'))==1 and convert('42\0suffix')==nil)
  assert(convert('invalid')==nil and convert(false)==nil and not pcall(convert))
  local function tail(value) return convert(value) end
  assert(tail('42')==42)
  local events = {}
  debug.sethook(function(event)
    if debug.getinfo(2,'f').func == convert then
      events[#events+1] = event
      if event == 'call' then assert(debug.setlocal(2,1,'42')) end
    end
  end,'cr')
  local observed = convert('0')
  debug.sethook()
  assert(observed==42 and table.concat(events,',')=='call,return')
end

do
  local record = {left=20,right=22}
  local sum = 0
  for key, value in pairs(record) do
    assert(record[key] == value)
    sum = sum + value
    record[key] = nil
  end
  assert(sum == 42 and next(record) == nil)
  local mixed = {11,22,letter=9}
  sum = 0
  for key in next,mixed do sum = sum + mixed[key] end
  assert(sum == 42)
  local ok, err = pcall(function()
    for key in next,mixed,'unknown' do error(key) end
  end)
  assert(not ok and err:find("invalid key to 'next'", 1, true))

  local ordinary = {}
  ordinary.word, ordinary[{}], ordinary[-12] = 10, 11, 21
  ordinary[string.rep('k',96)] = 1
  _G.deleted_iteration_table = ordinary
  sum = 0
  for key, value in next,ordinary do
    sum = sum + value
    ordinary[key] = nil
  end
  assert(sum == 43 and next(ordinary) == nil)
  _G.deleted_iteration_table = nil
  local sparse = {}
  for i=1,400 do sparse[i]=i end
  for i=1,399 do sparse[i]=nil end
  local position, value = next(sparse)
  assert(position == 400 and value == 400 and next(sparse,position) == nil)

  local result = table.pack(next({answer=42}))
  assert(result.n == 2 and result[1] == 'answer' and result[2] == 42)
  local exhausted = table.pack(next({answer=42},'answer','ignored'))
  assert(exhausted.n == 1 and exhausted[1] == nil)
  local k, v, extra = next({answer=42})
  assert(k == 'answer' and v == 42 and extra == nil)
  local function tail_next(t)
    return next(t)
  end
  k, v = tail_next({answer=42})
  assert(k == 'answer' and v == 42)
  local function wrong_state()
    local ignored = next(false)
    return ignored
  end
  ok, err = pcall(wrong_state)
  assert(not ok and err:find("table expected", 1, true))
  local captured = {}
  for _, item, third, fourth in next,{10,20} do
    assert(third == nil and fourth == nil)
    captured[#captured+1] = function() return item end
  end
  assert(captured[1]() == 10 and captured[2]() == 20)
  local raw_results = 0
  for item, extra in rawget,{42},1 do
    assert(item == 42 and extra == nil)
    raw_results = raw_results + 1
  end
  assert(raw_results == 1)

  local iterator = next
  local calls, returns = 0, 0
  debug.sethook(function(event)
    if debug.getinfo(2,'f').func == iterator then
      if event == 'call' then calls = calls + 1 end
      if event == 'return' then returns = returns + 1 end
    end
  end,'cr')
  for key, value in iterator,{answer=42} do
    assert(key == 'answer' and value == 42)
  end
  debug.sethook()
  assert(calls == 2 and returns == 2)

  local weak = setmetatable({stable=42,dead={}}, {__mode='v'})
  collectgarbage('collect')
  local key, value = next(weak)
  assert(key == 'stable' and value == 42 and next(weak,key) == nil)
end

do
  -- Keep some mixed constructors alive through a suspended stack while
  -- the caller allocates from the same size classes and drives collection.
  local weak = setmetatable({}, {__mode='v'})
  local function rows()
    local keep = {}
    for i = 1, 512 do
      local row = {i, i+1, payload={i}}
      weak[i] = row
      if i % 8 == 0 then keep[i] = row end
      if i % 64 == 0 then coroutine.yield() end
    end
    return keep
  end
  local worker = coroutine.create(rows)
  for _ = 1, 8 do
    assert(coroutine.resume(worker))
    local other = {}
    for i = 1, 64 do other[i] = {-i, 0, payload={-i}} end
    collectgarbage('step', 8)
    equal(other[64].payload[1], -64)
  end
  collectgarbage('collect')
  local ok, keep = coroutine.resume(worker)
  assert(ok and coroutine.status(worker) == 'dead')
  collectgarbage('collect')
  for i = 1, 512 do
    equal(weak[i], keep[i])
    if i % 8 == 0 then
      local row = keep[i]
      assert(row[1] == i and row[2] == i+1 and row.payload[1] == i)
    end
  end
end

local closed, marker = {}, {}
local function resource(id)
  return setmetatable({}, {__close=function(_,err)
    closed[#closed+1]=id
    if id == 'outer' then assert(err == marker) end
  end})
end
local ok, failure = pcall(function()
  local outer <close> = resource('outer')
  do local inner <close> = resource('inner') end
  error(marker)
end)
assert(not ok and failure == marker)
equal(table.concat(closed,','),'inner,outer')
local co = coroutine.create(function(initial)
  local held <close> = resource('coroutine')
  local value = coroutine.yield(initial+1,nil,'paused')
  return value*2
end)
local resumed, first, second, third = coroutine.resume(co,20)
assert(resumed and first==21 and second==nil and third=='paused')
resumed, first = coroutine.resume(co,21)
assert(resumed and first==42 and coroutine.status(co)=='dead')
equal(closed[#closed],'coroutine')
local pending = coroutine.create(function()
  local held <close> = resource('cancelled')
  coroutine.yield()
end)
assert(coroutine.resume(pending))
assert(coroutine.close(pending))
equal(closed[#closed],'cancelled')

equal(string.gsub('alpha=12 beta=21','(%a+)=(%d+)',function(k,v)
  return k..'='..tonumber(v)*2
end),'alpha=24 beta=42')
do
  local span = string.rep('a',3073)
  local input = span..'x'..span..'y'..span..'z'..span..'x'
  local result, count = input:gsub('[x-z]',{x=false,z=42},3)
  equal(result,span..'x'..span..'y'..span..'42'..span..'x')
  equal(count,3)
  result, count = input:gsub('[x-z]',function() return false end)
  equal(result,input)
  equal(count,4)
  result, count = span:gsub('[x-z]','%')
  equal(result,span)
  equal(count,0)

  local high = string.char(255)
  result, count = ('a\0'..high..'z'):gsub('[^a-z%z]','<%0>')
  equal(result,'a\0<'..high..'>z')
  equal(count,1)
  result, count = ('a\0'..high..'z'):gsub('[%z\254-\255]','!')
  equal(result,'a!!z')
  equal(count,2)
  result, count = ('a9]z'):gsub('[%d%]]','!')
  equal(result,'a!!z')
  equal(count,2)
  result, count = ('a]z'):gsub('[]z-a]','!')
  equal(result,'a!z')
  equal(count,1)
  result, count = ('axxxb'):gsub('[x]+','!')
  equal(result,'a!b')
  equal(count,1)
  result, count = ('xx'):gsub('^[x]','!')
  equal(result,'!x')
  equal(count,1)
  result, count = ('ab'):gsub('()',function(i) if i == 2 then return '!' end end)
  equal(result,'a!b')
  equal(count,3)
  result, count = span:gsub('[','!',0)
  equal(result,span)
  equal(count,0)
  assert(not pcall(string.gsub,'','[','!'))
end
equal(string.match('(a(b)c)','%b()'),'(a(b)c)')
do
  -- The leftmost match wins, even when its greedy capture must backtrack.
  local pattern = 'packet\0(%d+)7()'
  local first = 'packet\x001237'
  local later = 'packet\x00457'
  for pass=1,2 do
    local a, b, payload = (first .. later):find('packet\0(%d+)')
    equal(a,1)
    equal(b,#first)
    equal(payload,'1237')
    local digits, after = (first .. later):match(pattern)
    equal(digits,'123')
    equal(after,#first+1)
    local start, stop, value, pos = ('skip' .. later):find(pattern)
    equal(start,5)
    equal(stop,4+#later)
    equal(value,'45')
    equal(pos,stop+1)
    equal(('skip' .. later):match('^' .. pattern),nil)
    equal(('packet'):match(pattern),nil)
    equal(('prefixxx!'):match('prefix+'),'prefixxx')
    equal(('prefix!'):match('prefix*'),'prefix')
    equal(('pre!'):match('prefix*'),nil)
    equal(('prefix+'):match('prefix%+'),'prefix+')
    collectgarbage('collect')
  end
end
do
  local left, right = ('aaaa'):match('^(a*)(a+)$')
  equal(left,'aaa')
  equal(right,'a')
  local first, last, before, token, after = ('ab'):find('^()(a+)b()$')
  equal(first,1)
  equal(last,2)
  equal(before,1)
  equal(token,'a')
  equal(after,3)
  equal(('x'):match('^y['),nil)
  assert(not pcall(string.match,'y','^y['))

  local pieces = {}
  for piece in ('\0x||y|\0'):gmatch('[^|]+') do
    pieces[#pieces+1] = piece
  end
  equal(#pieces,3)
  equal(pieces[1],'\0x')
  equal(pieces[2],'y')
  equal(pieces[3],'\0')
  local next_run = ('^^one'):gmatch('^+')
  equal(next_run(),'^^')
  equal(next_run(),nil)
end
do
  local pattern = '^([^,]+),(%d+)$'
  for round=1,3 do
    local digits = ('%02d'):format(round)
    local subject = 'entry,'..digits
    local next_field = subject:gmatch('[^,]+')
    equal(next_field(),'entry')
    for pass=1,2 do
      for _=1,8 do
        local name, number = subject:match(pattern)
        equal(name,'entry')
        equal(number,digits)
      end
      for _=1,8 do
        local start, stop, name, number = subject:find(pattern)
        equal(start,1)
        equal(stop,#subject)
        equal(name,'entry')
        equal(number,digits)
      end
      collectgarbage('collect')
    end
  end
end
do
  for label in ('acdglpsuwxzACDGLPSUWXZ%'):gmatch('.') do
    local atom = '%'..label
    local members = {}
    for i=0,255 do
      local byte = string.char(i)
      if byte:match('^'..atom..'$') then
        members[#members+1] = byte
      end
    end
    if #members > 0 then
      local subject = table.concat(members):rep(128)
      local capture, stop = subject:match('^('..atom..'+)()')
      equal(capture, subject)
      equal(stop, #subject + 1)
    end
  end
  equal(('12345X'):match('^(%d*)45X$'), '123')
  equal(('X'):match('^(%d*)X$'), '')
  local mixed = string.rep('a\0b', 4096)
  equal((mixed..'!'):match('^(.+)!$'), mixed)
  local fields = {}
  for i=1,32 do fields[i] = string.format('%04d', i) end
  local captures = table.pack(table.concat(fields):match(('(....)'):rep(#fields)))
  equal(captures.n, #fields)
  for i=1,#fields do equal(captures[i], fields[i]) end
end
do
  local function readbyte(subject, index)
    local first = subject:byte(index)
    local second = subject:byte(index, index)
    return first, second
  end
  local subject = string.char(255)..'A'
  local decoded = assert(load(string.dump(readbyte)))
  local first, second = decoded(subject,1)
  equal(first,255)
  equal(second,255)
  first, second = decoded(subject,-1)
  equal(first,65)
  equal(second,65)
  first, second = decoded(subject,3)
  equal(first,nil)
  equal(second,nil)

  local byte = string.byte
  string.byte = function(source, index, last)
    equal(source,subject)
    return last and index + last or index
  end
  first, second = decoded(subject,2)
  string.byte = byte
  equal(first,2)
  equal(second,4)

  local calls = 0
  debug.sethook(function(event)
    if event == 'call' and debug.getinfo(2,'f').func == byte then
      calls = calls + 1
    end
  end,'c')
  first, second = decoded(subject,2)
  debug.sethook()
  equal(first,65)
  equal(second,65)
  equal(calls,2)
end
do
  local capture = string.rep('x',8192)
  local subject = '['..capture..']'
  local pattern = '%[(x+)()%]'
  local first, last, text, position = string.find(subject,pattern)
  equal(first,1)
  equal(last,#subject)
  equal(text,capture)
  equal(position,#subject)
  text, position = string.match(subject,pattern)
  equal(text,capture)
  equal(position,#subject)
end
do
  local word, digits = 'ab', '12'
  local input = word..' '..digits
  local a, b, pos = string.match(input,'^(%a+) (%d+)()$')
  assert(a==word and b==digits and pos==6)
  local first, last, text, start = string.find(input,'^(%a+) ()%d+$')
  assert(first==1 and last==5 and text==word and start==4)
  equal(string.match('aaa','^(a+)a$'),'aa')
  equal(string.match(input,'^z$'),nil)
  assert(not pcall(string.match,'a','^(a'))

  local n, invalid = utf8.len('a\255b')
  assert(n==nil and invalid==2)
  equal(utf8.len('å中🙂',3,3),1)
  equal(utf8.len('',1,-1),0)
  equal(utf8.len('å','1'),1)
  assert(not pcall(utf8.len,'abc',5))
  equal(string.len(12),2)
  assert(math.tointeger(42.0)==42 and math.tointeger('42')==42)
  assert(math.tointeger(42.5)==nil and math.tointeger(false)==nil)
end
do
  local pattern = '^(id%d+)()%-tail$'
  local match, find = string.match, string.find
  for i=1,512 do
    local subject = ('id%d-tail'):format(i)
    local first, last, token, position = find(subject, pattern)
    assert(first==1 and last==#subject and position==#subject-4)
    assert(token:sub(1,2)=='id' and tonumber(token:sub(3))==i)
    if i%17==0 then collectgarbage('collect') end
    local observed = table.pack(match(subject, pattern))
    assert(observed.n==2 and observed[1]==token and observed[2]==position)
  end
  local seen = 0
  debug.sethook(function(event)
    if event=='call' and debug.getinfo(2,'f').func==match then seen=seen+1 end
  end,'c')
  local token, position = match('id9999-tail', pattern)
  debug.sethook()
  assert(token=='id9999' and position==7 and seen==1)
end
do
  local format = string.format
  equal(format('%d,%i,%u',0,-42,42),'0,-42,42')
  equal(format('%d/%d',math.mininteger,math.maxinteger),
    '-9223372036854775808/9223372036854775807')
  equal(format('%u',-1),'18446744073709551615')
  equal(format('%+06d/%#x/%.0d',42,42,0),'+00042/0x2a/')
  equal(format('%d/%i','-42',42.0),'-42/42')
  equal(tostring(math.mininteger),'-9223372036854775808')
  equal('value='..math.maxinteger,'value=9223372036854775807')
  local n = assert(load('return '..format('%q',math.mininteger)))()
  assert(math.type(n)=='integer' and n==math.mininteger)
  assert(not pcall(format,'%d',1.25))
  assert(not pcall(format,'%100d',1))
  local object = setmetatable({}, {__tostring=function()
    collectgarbage('collect')
    return 'rooted'
  end})
  equal(format('%d/%s/%q',42,object,'bytes'),'42/rooted/"bytes"')
end
equal(utf8.len('å中🙂'),3)
local bytes = string.pack('<i8I2',-42,65535)
local signed, unsigned, position = string.unpack('<i8I2',bytes)
assert(signed==-42 and unsigned==65535 and position==#bytes+1)
do
  local pack, unpack = string.pack, string.unpack
  local aligned = '>!4 B Xh i2 <I2'
  for i = 1, 16 do
    local binary = pack(aligned, i, -42, 0x1234)
    equal(binary, string.char(i, 0, 255, 214, 0x34, 0x12))
    local a,b,c,next_byte = unpack(aligned, 'head'..binary, -6)
    assert(a==i and b==-42 and c==0x1234 and next_byte==11)
  end
  local mixed = 'c3s1z'
  local binary = pack(mixed, 'a', 'x\0y', 'tail')
  equal(binary,'a\0\0\3x\0ytail\0')
  local first, second, third, next_byte = unpack(mixed, binary)
  assert(first=='a\0\0' and second=='x\0y' and third=='tail')
  assert(next_byte==#binary+1)
  local bits = pack('<f>d=n', 1.5, -2.25, 3.125)
  local a,b,c,last = unpack('<f>d=n', bits)
  assert(a==1.5 and b==-2.25 and c==3.125 and last==#bits+1)
  equal(pack('<I2c3', '257', 45), '\1\1'..'45\0')
  local ok, reason = pcall(function()
    local value = pack('B?', 256)
    return #value
  end)
  assert(not ok and reason:find('unsigned overflow',1,true))
  ok, reason = pcall(function()
    local value = unpack('<I8?', '\0')
    return value
  end)
  assert(not ok and reason:find('data string too short',1,true))
end
do
  local pack, unpack = string.pack, string.unpack
  local layout = '<I4s1c2'
  local keys, retained = {}, {}
  for i = 1, 512 do
    local binary = pack(layout, i, 'métro', '\0x')
    local id, label, suffix, next_byte = unpack(layout, binary)
    assert(id == i and label == 'métro' and suffix == '\0x')
    assert(next_byte == #binary + 1)
    if i % 16 == 0 then
      keys[binary] = i
      retained[i] = binary
      collectgarbage('step', 8)
    end
  end
  collectgarbage('collect')
  for i = 16, 512, 16 do
    assert(unpack(layout, retained[i]) == i)
    assert(keys[retained[i]] == i and keys[pack(layout, i, 'métro', '\0x')] == i)
  end
end
do
  local format = '<I2'..('I2'):rep(95)
  local values = {}
  for i=1,96 do values[i]=i*17 end
  local packed = string.pack(format, table.unpack(values))
  local unpacked = table.pack(string.unpack(format, '!'..packed, '2'))
  assert(unpacked.n==97 and unpacked[97]==#packed+2)
  for i=1,96 do assert(unpacked[i]==values[i]) end

  local payload = ('a\0b'):rep(4097)
  local binary = string.pack('>i2s4z', -42, payload, 'tail')
  local number, string_value, tail, following = string.unpack('>i2s4z', binary)
  assert(number==-42 and string_value==payload and tail=='tail' and following==#binary+1)
  assert(not pcall(string.unpack, '>i2s4z', binary:sub(1,-2)))
end
local fragments = {'local n=', '0; for i=1,100 do ', 'n=n+i end; return n'}
local reads=0
local loaded = assert(load(function()
  reads=reads+1
  return fragments[reads]
end,'fragmented-source','t',{}))
equal(loaded(),5050)
equal(assert(load(string.dump(loaded,true),'roundtrip','b',{}))(),5050)
do
  -- The pending jump and compile-time constants must keep their names
  -- across reader calls, including when a ninth name needs a dictionary.
  local pieces = {
    'local early <const> = 19; goto destination; ',
    'do local fourth, fifth, sixth, seventh, eighth; ',
    'local ninth; end; ',
    '::destination:: return function(...args) return early + args[1] end',
  }
  local function compile(stop)
    local part = 0
    return load(function()
      part = part + 1
      collectgarbage('collect')
      equal(assert(load('local early <const> = 7; return early'))(), 7)
      if part == stop then error('reader stopped', 0) end
      return pieces[part]
    end, '=token-roots', 't', {})
  end
  for _, stop in ipairs({3, 4}) do
    local chunk, err = compile(stop)
    assert(chunk == nil and err:match('^reader stopped'))
    local add = assert(compile())()
    collectgarbage('collect')
    equal(add(23), 42)
  end
end
do
  local source = 'return marker'
  local binary = string.dump(assert(load(source, '=reused', 't')))
  for _, input in ipairs({source, binary}) do
    local mode = input == source and 't' or 'b'
    local wrongmode = mode == 't' and 'b' or 't'
    local a = assert(load(input, '=reused', mode, {marker=41}))
    local b = assert(load(input, '=reused', mode, {marker=42}))
    assert(a ~= b and debug.upvalueid(a, 1) ~= debug.upvalueid(b, 1))
    assert(debug.setupvalue(a, 1, {marker=43}) == '_ENV')
    assert(a() == 43 and b() == 42)
    assert(load(input, '=reused', wrongmode) == nil)
    local unset = assert(load(input, '=reused', mode, nil))
    assert(not pcall(unset))
    local reads = 0
    local streamed = assert(load(function()
      reads = reads + 1
      if reads == 1 then return input end
    end, '=reused', mode, {marker=44}))
    assert(reads >= 1 and streamed() == 44)
    collectgarbage('collect')
    local renamed = assert(load(input, '=renamed', mode, {marker=45}))
    assert(debug.getinfo(renamed, 'S').source ==
           (mode == 't' and '=renamed' or '=reused'))
    assert(renamed() == 45 and b() == 42)
  end
end
do
  local phrase = ('compiler-roots-'):rep(9)
  local source = ('return function(s) return s..%q end, ' ..
                  'function() return %q end'):format(phrase, phrase)
  local function chunked(input, mode)
    local pos = 1
    return assert(load(function()
      if pos > #input then return nil end
      collectgarbage('collect')
      if pos == 24 then equal(assert(load('return 17'))(), 17) end
      local part = input:sub(pos, pos + 22)
      pos = pos + 23
      return part
    end, 'compiler-roots', mode))
  end
  local compile = chunked(source, 't')
  local reload = chunked(string.dump(compile, true), 'b')
  for _, chunk in ipairs({compile, reload}) do
    local append, constant = chunk()
    equal(append('x'), 'x' .. phrase)
    equal(constant(), phrase)
  end
  local first = true
  local interrupted, err = load(function()
    if first then
      first = false
      return 'return function() local value = "anchored"; '
    end
    error('interrupted reader', 0)
  end)
  assert(interrupted == nil and err:match('^interrupted reader'))
  collectgarbage('collect')
  equal(assert(load('return 19'))(), 19)
end
do
  local payload = ('reader-\0-boundary'):rep(361)
  local source = ('--%s\nreturn %q'):format(('padding-'):rep(407), payload)
  local compiled = assert(load(source, 'input-windows', 't'))
  local function read_chunks(input, width, mode)
    local i = 1
    return assert(load(function()
      if i > #input then return nil end
      local chunk = input:sub(i, i + width - 1)
      i = i + width
      return chunk
    end, 'input-windows', mode))
  end
  local binary = string.dump(compiled, true)
  for _, width in ipairs({1023, 1024, 1025, 2051}) do
    equal(read_chunks(source, width, 't')(), payload)
    equal(read_chunks(binary, width, 'b')(), payload)
  end
end
do
  -- Reuse one global read across replacements, hash growth, a missing
  -- key and a new environment. The missing key must run __index once.
  local read=assert(load('return portable_global_value', 'global-read', 't', _G))
  portable_global_value=false
  assert(read()==false)
  portable_global_value={answer=42}
  assert(read().answer==42)
  portable_global_value=nil
  local misses=0
  local env=setmetatable({portable_global_value=11},{__index=function(t,key)
    misses=misses+1
    collectgarbage('collect')
    rawset(t,key,19)
    return 17
  end})
  assert(debug.setupvalue(read,1,env))
  for i=1,128 do env['filler'..i]=i end
  assert(read()==11)
  env.portable_global_value=nil
  assert(read()==17 and read()==19 and misses==1)
end
local hooks=0
debug.sethook(function() hooks=hooks+1 end,'',7)
local sum=0
for n=1,100 do sum=sum+n end
debug.sethook()
assert(hooks>0 and sum==5050)
local finalized=0
do
  local cycle=setmetatable({}, {__gc=function() finalized=finalized+1 end})
  cycle.self=cycle
end
collectgarbage('collect')
collectgarbage('collect')
equal(finalized,1)
print('language: integers, metamethods, closures, coroutines, close, strings, load, hooks, GC passed')
