local luthr = require("luthr")
assert(rawequal(require("luthr"), luthr))
assert(_G.luthr == nil)

local function check_bounds(low, high, value)
  assert(math.type(value) == "integer")
  assert(low <= value and value <= high)
end

for _ = 1, 128 do
  local value = luthr.random()
  assert(math.type(value) == "float" and 0 <= value and value < 1)
  assert(math.type(luthr.random(0)) == "integer")
  check_bounds(1, 11, luthr.random(11))
  check_bounds(-17, 15, luthr.random(-17, 15))
  check_bounds(-19, -11, luthr.random(-19, -11))
  check_bounds(math.mininteger, 0, luthr.random(math.mininteger, 0))
  check_bounds(math.mininteger, math.maxinteger,
    luthr.random(math.mininteger, math.maxinteger))
end

assert(luthr.random(1) == 1)
assert(luthr.random(0, 0) == 0)
assert(luthr.random(math.mininteger, math.mininteger) == math.mininteger)
assert(luthr.random(math.maxinteger, math.maxinteger) == math.maxinteger)
assert(luthr.random("1") == 1 and luthr.random(1.0, "1") == 1)

local function check_error(fragment, fn, ...)
  local ok, err = pcall(fn, ...)
  assert(not ok and err:find(fragment, 1, true), tostring(err))
end

check_error("interval is empty", luthr.random, -1)
check_error("interval is empty", luthr.random, 2, 1)
check_error("number has no integer representation", luthr.random, 1.5)
check_error("#2", luthr.random, 1, false)
check_error("#1", luthr.random, nil)
check_error("wrong number of arguments", luthr.random, 1, 2, 3)
check_error("#1", luthr.random_bytes)
check_error("length must be nonnegative", luthr.random_bytes, -1)
check_error("number has no integer representation", luthr.random_bytes, 1.5)
check_error("wrong number of arguments", luthr.random_bytes, 0, nil)
check_error("length is too large", luthr.random_bytes, math.maxinteger)
check_error("wrong number of arguments", luthr.wait_random_ready, nil)
assert(select("#", luthr.wait_random_ready()) == 0)

assert(luthr.random_bytes(0) == "")
for _, size in ipairs({1, 32, 255, 256, 257, 1024, 1025, 65537}) do
  local bytes = luthr.random_bytes(size)
  assert(type(bytes) == "string" and #bytes == size)
end
assert(luthr.random_bytes(32) ~= luthr.random_bytes(32))

local output = coroutine.channel(4)
for _ = 1, 4 do
  coroutine.spawn(function()
    local bytes = luthr.random_bytes(65537)
    output:send(bytes)
  end)
end
local seen = {}
for _ = 1, 4 do
  local bytes = output:recv()
  assert(#bytes == 65537 and not seen[bytes])
  seen[bytes] = true
end
output:close()
collectgarbage("collect")
