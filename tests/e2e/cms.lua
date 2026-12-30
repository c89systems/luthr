local workload, iterations, tasks = ...
local widths = {churn=32, graph=1024, growth=1024, weak=128, ephemeron=128}
local width = assert(widths[workload])
assert(iterations >= width)
local roots, fixed, weak

if workload == 'ephemeron' then
  local function preparechains()
    local mode = {__mode='k'}
    roots, weak = {}, {}
    for id=1,tasks do
      local stages = {}
      for slot=1,width do
        stages[slot] = setmetatable({}, mode)
      end
      weak[id] = stages
    end
  end

  local function runchains(id)
    local stages = weak[id]
    local key, sum = nil, 0
    for i=1,iterations do
      local slot = (i-1)%width+1
      if slot == 1 then
        -- Replacing the head makes the previous chain unreachable.
        key = {i-1, id}
        roots[id] = key
      end
      local value = {i, id}
      stages[slot][key] = value
      key = value
      sum = sum + value[1]
    end
    return sum
  end

  local function verifychains()
    local length = (iterations-1)%width+1
    for id=1,tasks do
      local key = roots[id]
      assert(key[1] == iterations-length and key[2] == id)
      for slot=1,width do
        local stage = weak[id][slot]
        if slot <= length then
          local entry, value = next(stage)
          assert(rawequal(entry, key))
          assert(value[1] == iterations-length+slot and value[2] == id)
          assert(next(stage, entry) == nil)
          key = value
        else
          assert(next(stage) == nil)
        end
      end
    end
  end

  return runchains, preparechains, verifychains, iterations*(iterations+1)//2
end

local function prepare()
  roots, fixed, weak = {}, {}, {}
  for i=1,width do
    fixed[i] = {i}
  end
  for id=1,tasks do
    roots[id] = {}
    weak[id] = setmetatable({}, {__mode='k'})
  end
end

local function thread_value(i)
  return i
end

local function run(id)
  local root, index, sum = roots[id], weak[id], 0
  for i=1,iterations do
    local slot = (i-1)%width+1
    local link = fixed[slot]
    local row = {i, id, link}
    if workload == 'weak' then
      index[row] = {row, i}
    elseif workload == 'growth' then
      -- Grow the array and hash after construction while replacing old rows.
      row[4] = i + id
      row[5] = i - id
      row.owner = link
      row.slot = slot
      if i%2 == 0 then row.task = id end
    elseif workload == 'churn' and i%4 == 0 then
      local thread = coroutine.create(thread_value)
      local ok, value = coroutine.resume(thread, i)
      assert(ok and value == i)
      row[4] = thread
    end
    root[slot] = row
    sum = sum + row[1]
  end
  return sum
end

local function verify()
  for id=1,tasks do
    if workload == 'weak' then
      local count = 0
      for key in pairs(weak[id]) do
        local slot = (key[1]-1)%width+1
        assert(rawequal(roots[id][slot], key))
        count = count+1
      end
      assert(count == width)
    end
    for i=iterations-width+1,iterations do
      local slot = (i-1)%width+1
      local row = roots[id][slot]
      assert(row[1] == i and row[2] == id and rawequal(row[3], fixed[slot]))
      if workload == 'weak' then
        local value = weak[id][row]
        assert(value and rawequal(value[1], row) and value[2] == i)
      elseif workload == 'growth' then
        assert(row[4] == i + id and row[5] == i - id)
        assert(rawequal(row.owner, fixed[slot]) and row.slot == slot)
        assert(row.task == (i%2 == 0 and id or nil))
      elseif workload == 'churn' and i%4 == 0 then
        assert(coroutine.status(row[4]) == 'dead')
      end
    end
  end
end

return run, prepare, verify, iterations*(iterations+1)//2
