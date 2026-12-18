# Embedding an equipment monitor

Start with an [installed or staged SDK](building.md#sdk-installation)
and an empty application directory. This example uses the standard Lua
API and the task scheduler together. It monitors two temperature feeds and
provides an operator console. The C host exposes blocking reads and an
alarm sink as a Lua module. Lua implements the sampling loops, running
averages, alarm thresholds, and console commands.

The example runs with one Lua execution slot. While the coolant sampler is
blocked in the module's `fscanf` call, the motor sampler can process readings
and the console can accept commands. Luthr releases the slot during the C
call. With upstream Lua coroutines on a single OS thread, the same blocking
call occupies the thread until it returns.

Save the application as `monitor.lua`. Each sample is a temperature in Celsius
on its own line.

```lua
local device = require "monitor_io"
local latest = {}
local limits = { motor = 80, coolant = 95 }

io.stdout:setvbuf("line")

local function sampler(name, read)
  return function()
    local count, sum = 0, 0
    for temperature in read do
      count, sum = count + 1, sum + temperature
      latest[name] = { count = count, average = sum / count }
      if temperature >= limits[name] then
        device.alarm(("%s alarm: %.1f C"):format(name, temperature))
      end
    end
  end
end

local function console()
  for line in io.lines() do
    local name, value = line:match("^limit%s+(%a+)%s+(%S+)%s*$")
    local limit = tonumber(value)
    if line:match("^status%s*$") then
      for _, sensor in ipairs { "motor", "coolant" } do
        local snapshot = latest[sensor]
        if snapshot then
          print(("%s: %d sample%s, average %.1f C"):format(
            sensor, snapshot.count, snapshot.count == 1 and "" or "s",
            snapshot.average))
        else
          print(sensor .. ": waiting for samples")
        end
      end
    elseif limit and limits[name] then
      limits[name] = limit
      print(("%s threshold: %.1f C"):format(name, limit))
    else
      print("Commands: status, limit SENSOR CELSIUS")
    end
  end
end

return sampler("motor", device.motor), sampler("coolant", device.coolant), console
```

Save the host as `monitor.c`. It registers the native module, loads the
application, and submits the two samplers and the console as tasks. One
managed execution slot runs Lua. Three native call permits let each task
enter C while the other two are blocked there.

```c
#include <lauxlib.h>
#include <lualib.h>
#include <luthr/tasks.h>
#include <stdio.h>
#include <stdlib.h>

static void check(luthr_lua_runtime_status status) {
  if (status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "Luthr error %d\n", (int)status);
    exit(EXIT_FAILURE);
  }
}

static int read_sample(lua_State *L) {
  FILE *stream = lua_touserdata(L, lua_upvalueindex(1));
  double temperature;
  int scanned = fscanf(stream, "%lf", &temperature);
  if (ferror(stream))
    return luaL_error(L, "temperature read failed");
  if (scanned == EOF)
    return 0;
  if (scanned != 1)
    return luaL_error(L, "expected a temperature reading");
  lua_pushnumber(L, (lua_Number)temperature);
  return 1;
}

static int emit_alarm(lua_State *L) {
  const char *message = luaL_checkstring(L, 1);
  if (fprintf(stderr, "%s\n", message) < 0)
    return luaL_error(L, "alarm write failed");
  return 0;
}

static luthr_lua_task *start(lua_State *vm, luthr_lua_scheduler *scheduler,
                            int function_index) {
  lua_State *script = lua_newthread(vm);
  luthr_lua_task *task;
  lua_pushvalue(vm, function_index);
  lua_xmove(vm, script, 1);
  check(luthr_lua_task_submit(scheduler, script, 0, NULL, &task));
  lua_pop(vm, 1);
  return task;
}

static void finish(luthr_lua_task *task) {
  luthr_lua_task_result result;
  check(luthr_lua_task_wait(task, -1, &result));
  if (result.status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "%s\n", luthr_lua_task_error(task));
    exit(EXIT_FAILURE);
  }
  check(luthr_lua_task_collect(task, NULL, &result));
  check(luthr_lua_task_free(task));
}

int main(int argc, char **argv) {
  enum { sensor_count = 2, task_count = sensor_count + 1 };
  static const char *const sensors[sensor_count] = {"motor", "coolant"};
  luthr_lua_scheduler_config config = {0};
  lua_State *vm;
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *tasks[task_count];
  FILE *streams[sensor_count];
  int i;

  if (argc != sensor_count + 1) {
    fprintf(stderr, "usage: %s MOTOR_STREAM COOLANT_STREAM\n", argv[0]);
    return EXIT_FAILURE;
  }
  for (i = 0; i < sensor_count; ++i) {
    streams[i] = fopen(argv[i + 1], "r");
    if (streams[i] == NULL) {
      perror(argv[i + 1]);
      return EXIT_FAILURE;
    }
  }
  vm = luaL_newstate();
  if (vm == NULL)
    return EXIT_FAILURE;
  luaL_openlibs(vm);
  luaL_getsubtable(vm, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
  lua_newtable(vm);
  for (i = 0; i < sensor_count; ++i) {
    lua_pushlightuserdata(vm, streams[i]);
    lua_pushcclosure(vm, read_sample, 1);
    lua_setfield(vm, -2, sensors[i]);
  }
  lua_pushcfunction(vm, emit_alarm);
  lua_setfield(vm, -2, "alarm");
  lua_setfield(vm, -2, "monitor_io");
  lua_pop(vm, 1);

  if (luaL_loadfile(vm, "monitor.lua") != LUA_OK ||
      lua_pcall(vm, 0, task_count, 0) != LUA_OK) {
    fprintf(stderr, "%s\n", lua_tostring(vm, -1));
    return EXIT_FAILURE;
  }

  config.parallelism = 1;
  config.native_limit = task_count;
  config.carrier_limit = config.parallelism + config.native_limit;
  check(luthr_lua_scheduler_new(vm, &config, &scheduler));
  for (i = 0; i < task_count; ++i)
    tasks[i] = start(vm, scheduler, i + 1);
  for (i = 0; i < task_count; ++i)
    finish(tasks[i]);

  check(luthr_lua_scheduler_free(scheduler));
  lua_close(vm);
  for (i = 0; i < sensor_count; ++i)
    fclose(streams[i]);
  return EXIT_SUCCESS;
}
```

Save this as `CMakeLists.txt` alongside `monitor.c` and `monitor.lua`. Set
`CMAKE_PREFIX_PATH` to the installed SDK directory when configuring it.

```cmake
cmake_minimum_required(VERSION 3.25)
project(monitor LANGUAGES C)
find_package(luthr REQUIRED CONFIG)

add_executable(monitor monitor.c)
set_target_properties(monitor PROPERTIES
  C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(monitor PRIVATE luthr::shared)
```

For a versioned SDK, specify the minimum supported version in the consumer.
For example, use `find_package(luthr 0.0.1 REQUIRED CONFIG)` or
`pkg-config --cflags --libs 'luthr >= 0.0.1'`.

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH=/absolute/path/to/sdk
cmake --build build
printf '68\n77\n' > motor.txt
printf '98\n' > coolant.txt
./build/monitor motor.txt coolant.txt < /dev/null
```

The file run prints `coolant alarm: 98.0 C` on standard error. For an
interactive run, use two named pipes instead.

```sh
mkfifo motor.fifo coolant.fifo
./build/monitor motor.fifo coolant.fifo
```

From two more terminals in the same directory, run `cat > motor.fifo` and
`cat > coolant.fifo`. Keep both writers open. Leave the coolant writer idle
through the first three steps.

1. In the monitor console, enter `limit motor 75`. It prints
   `motor threshold: 75.0 C` while both samplers wait for input.
2. In the motor producer terminal, enter `68` and `77` on separate lines.
   The monitor prints `motor alarm: 77.0 C` while the coolant read is pending.
3. In the console, enter `status`. It reports
   `motor: 2 samples, average 72.5 C` and `coolant: waiting for samples`.
4. In the coolant producer terminal, enter `98`. The monitor prints
   `coolant alarm: 98.0 C`. Run `status` again to see the coolant average.

Close both producers and the monitor console with Ctrl-D to exit.

See [task completion and event loops](embedding-policy.md#task-completion-and-event-loops)
to collect ready results without waiting on each task in submission order.
