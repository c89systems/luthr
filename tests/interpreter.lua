assert(_VERSION == "Lua 5.5")
assert(math.maxinteger == 9223372036854775807)
local shared = { count = 0 }
local task = coroutine.create(function()
  shared.count = shared.count + 1
  coroutine.yield("waiting")
  shared.count = shared.count + 1
  return 42
end)
local ok, value = coroutine.resume(task)
assert(ok and value == "waiting" and shared.count == 1)
ok, value = coroutine.resume(task)
assert(ok and value == 42 and shared.count == 2)
assert(coroutine.status(task) == "dead")
local closed = 0
ok = pcall(function()
  local resource <close> = setmetatable({}, {
    __close = function() closed = closed + 1 end,
  })
  error("expected")
end)
assert(not ok and closed == 1)
local dumped = string.dump(function(a, b) return a + b end)
assert(assert(load(dumped))(20, 22) == 42)
local long_keys = function()
  local key = "a long constant key retained across source and bytecode loading"
  local value = {[key] = 42}
  return value[key]
end
assert(long_keys() == 42)
assert(assert(load(string.dump(long_keys)))() == 42)
collectgarbage("generational")
local retained = {}
for pass = 1, 4 do
  local file <close> = assert(io.tmpfile())
  for i = 1, 2048 do assert(file:write("line-", i, "\n")) end
  assert(file:seek("set"))
  local i = 0
  for line in file:lines() do
    i = i + 1
    assert(line == "line-" .. i)
    if i % 23 == 0 then
      if pass == 1 then retained[i] = line else assert(retained[i] == line) end
    end
  end
  assert(i == 2048)
  collectgarbage("step")
end
collectgarbage("collect")
print("interpreter behavior: passed")
