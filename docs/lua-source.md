# Lua source provenance

| Field | Value |
| --- | --- |
| Location | `src/runtime/` |
| Upstream | https://www.lua.org/ |
| Baseline version | 5.5.1 |
| Source archive | https://www.lua.org/ftp/lua-5.5.1.tar.gz |
| SHA-256 | `1c4b4068d67061f2a2231ad2b5422e77acea1487ea9890f6320af614f4373dce` |
| Release listing | https://www.lua.org/download.html |
| Retrieved and verified | 2026-11-14 |
| License | MIT; upstream notice in [`docs/lua/readme.html`](lua/readme.html#license) and [`src/runtime/lua.h`](../src/runtime/lua.h) |

The checksum identifies the upstream baseline. Luthr maintains the runtime
directly under `src/runtime/` and builds from that checked-in source.
Upstream updates retain Lua's notices and update the provenance record.
The [bundled Lua manual](lua/manual.html) covers the language and standard
libraries, and the [runtime architecture](parallel-state-design.md) describes
Luthr's execution and shared-memory model.

Keep generated objects, binaries, and scratch installations outside the source
tree, under the repository's ignored `build/` directory. Dependency acquisition
scratch belongs under the ignored `.cache/` directory.

## Official compatibility inputs

Tests build the reference runtime from the source archive above. The GNU
reference CLI has a test-only process-status shim for glibc's `clone3` fallback.
The reference library used for benchmarks builds directly from the archive.
The official suite uses the following input. [Lua test suites](https://www.lua.org/tests/)

| Field | Value |
| --- | --- |
| Archive | https://www.lua.org/tests/lua-5.5.1-tests.tar.gz |
| SHA-256 | `da07b543872dc0bb2ff12aabd0c248578d78df3eb6b67efdc537a46d455c7f31` |
| License | Lua's MIT license; suite files refer to the notice in `lua.h` |

`make prepare` verifies both archives in the shared cpkt dependency cache. A
verified archive survives `make clean` and requires no download. Configure and
build use those prepared inputs. Each official-suite run extracts a fresh working
copy. Five native modules build against upstream headers and load unchanged
in both runtimes. GNU uses the supplied scripts. Musl and Darwin use the
same adjustments for the reference and Luthr in `tests/e2e/OfficialLua.cmake`.

- Musl skips the Portuguese-locale assumptions in `strings.lua` and
  `literals.lua`. The pinned libc accepts the locale names with different
  collation, character classes, and decimal separators.
- Darwin checks failed buffered writes with a file-size-limited child when
  `/dev/full` is absent. Its calendar overflow fixture carries through the
  month field.
- Musl and Darwin keep the outer shell in the nested-shell exit-status case,
  so the test observes the expected exit code.

The official runs cover CLI, native-module, and I/O tests. The suite's
internal `testC` instrumentation is excluded. The portable `locale.lua`
test compares actual locale results, including numeric parsing and the
C locale reset.
