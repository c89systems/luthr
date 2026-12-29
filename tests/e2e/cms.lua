local workload, iterations, tasks = ...
local widths = {churn=32, graph=1024, weak=128}
local width = assert(widths[workload])
assert(iterations >= width)
local roots, fixed, weak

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
      elseif workload == 'churn' and i%4 == 0 then
        assert(coroutine.status(row[4]) == 'dead')
      end
    end
  end
end

return run, prepare, verify, iterations*(iterations+1)//2
