local _, count = ...
local state = {current = false}
local function publish(epoch)
  local data = {}
  for i = 1, 64 do data[i] = epoch * 128 + i end
  state.current = {epoch = epoch, data = data}
end

local function work(id)
  if id == 1 then
    for epoch = 1, 96 do
      publish(epoch)
      if epoch % 8 == 0 then collectgarbage("step") end
    end
    return count
  end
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

return work, function() publish(0) end, verify, count
