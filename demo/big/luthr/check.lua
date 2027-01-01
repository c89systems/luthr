local actors, rounds = ...
local run = assert(loadfile("big/luthr/big.lua"))()
local reason = run(tonumber(actors), tonumber(rounds), true)
if reason then
    io.stderr:write("Big: ", reason, "\n")
    os.exit(2)
end
