local _, count = ...
local state = {current = false}
local low, high = -(1 << 55), (1 << 55) - 1
local marker = {}
local function reset_live()
  local a = {}
  for i = 1, 257 do a[i] = i end
  state.live = {first = low, last = high, marker = marker, a = a}
end

local function publish(epoch)
  local data = {}
  for i = 1, 64 do data[i] = epoch * 128 + i end
  state.current = {epoch = epoch, data = data}
end

-- Exercise changes of storage kind on the same receiver. Each individual
-- lookup may see either value, independently of the surrounding reads.
local function check_live(row)
  local seen, ref = 0
  for i = 1, count do
    local k = ((i * 73) & 255) + 1
    local a = row.a
    local v = a[k]
    local first, last = row.first, row.last
    ref = row.marker
    if v ~= k and v ~= -k then error("incorrect array cell") end
    if first ~= low and first ~= high then error("incorrect integer") end
    if last ~= high and last ~= 1.5 then error("incorrect numeric type") end
    seen = seen + 1
  end
  assert(seen == count and (ref == marker or ref == false))
end

local function work(id)
  if id == 1 then
    local row = state.live
    for epoch = 1, 96 do
      publish(epoch)
      row.first = epoch % 2 == 0 and high or low
      row.marker = epoch % 2 == 0 and marker or false
      row.a[epoch] = -epoch
      if epoch == 48 then
        row.last = 1.5
        row.a[65] = 65.0
        row.extra = true
      end
      if epoch % 8 == 0 then collectgarbage("step") end
    end
    return count
  end
  -- Keep readers on both the changing record and the published views.
  if id % 2 == 0 then check_live(state.live) end
  local last, seen = 0, 0
  for i = 1, count do
    local key = (i & 63) + 1
    local view = state.current
    local epoch = view.epoch
    local value = view.data[key]
    if epoch < last or value ~= epoch * 128 + key then
      error("inconsistent read")
    end
    last, seen = epoch, seen + 1
  end
  return seen
end

local function verify()
  assert(state.current.epoch == 96)
  local row = state.live
  assert(row.first == high and row.last == 1.5 and row.marker == marker)
  for i = 1, 96 do assert(row.a[i] == -i) end
  -- Change the array representation and reuse the reader after collection.
  local data, base = state.current.data, state.current.epoch * 128
  data[13] = nil
  data[21] = base + 21.0
  setmetatable(data, {__index = function(_, i)
    assert(i == 13)
    return base + i
  end})
  collectgarbage("collect")
  assert(work(2) == count)
end

local function reset()
  reset_live()
  publish(0)
end

return work, reset, verify, count
