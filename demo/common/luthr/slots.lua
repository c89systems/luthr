local ready = coroutine.channel(0)
coroutine.spawn(function() ready:send(true) end)
ready:recv()
print(require("luthr.tasks").snapshot().slots)
