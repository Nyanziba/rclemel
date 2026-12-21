# Cidery PoC on rclemel (Emela 0.29.2)

Empirical notes from the `cursor/cidery-poc-emela-0292-388a` branch.  
Legend: **[確認]** measured or read from the installed bits; **[推測]** not executed here.

## Environment (this VM)

| Item | Value |
| --- | --- |
| Emela | **[確認]** `0.29.2+aa404b0` at `~/.emela/bin/emela` (`EMELA_VERSION=v0.29.2` install.sh) |
| Cidery | **[確認]** Pome `github.com/emela-lang/cidery` = `v0.1.0` (lock in `build/Pome.lock`). Prebuilt `cidery` tarball URL for linux-gnu returned **404**; pipelines run via `emela run build/src/…` |
| Node | **[確認]** v22.24.0 |
| `cc` / `gcc` | **[確認]** `/usr/bin/cc` → clang 18; builds use `EMELA_CC=gcc` (gcc 13.3.0) |
| ROS 2 | **[確認]** **absent** — no `/opt/ros`, no `ros-lyrical-*` in apt without a ROS apt source. `packages.ros.org` TLS name mismatch from this host; not installed |
| Host | **[確認]** Ubuntu 24.04, Linux x86_64 |

## Emela 0.29.2 vs rclemel

Commands from repo root with `PATH` including `~/.emela/bin`, `EMELA_CC=gcc`, `Pome.toml` / CI pin at `0.29.2`:

| Command | Result |
| --- | --- |
| `emela check` | **[確認]** exit 0 |
| `emela test --target js` | **[確認]** `267 passed; 0 failed` |
| `env -u EMELA_CC_ARGS emela test --target native` | **[確認]** `267 passed; 0 failed` (~52s) |
| `emela fmt --check` (before reformat) | **[確認]** exit 1, 30 files — **0.29.2 formatter drift** vs sources committed under 0.29.1 |
| `emela fmt` then `--check` | **[確認]** exit 0 (applied in this branch) |
| `emela build --target native` (no ROS) | **[確認]** E9103 `rcl/rcl.h` missing |
| `./verify.sh` | **[確認]** static three stages ok; then FAIL `./run.sh test`, FAIL native build, FAIL gcc -fsyntax-only (all need ROS). Smoke skipped (no binary). `failures: 3` |
| `emela doctor` native | **[確認]** reports failed: `probe.c:… malloc/malloc.h` — **false negative**: actual `emela test --target native` and a tiny native hello build succeed |

### Doctor probe bug (Emela, not Cidery)

**[確認]** `crates/emela-driver/src/command/doctor.rs` (`cc_probe` / `runtime_headers`) collects every `#include <…>` line from the runtime sources **without** honouring `#if defined(__APPLE__)`. The Darwin-only `#include <malloc/malloc.h>` is therefore always in `probe.c`, so Linux doctor fails while real builds (which keep the `#if`) work.

## Cidery pipelines added

Under `build/` (colcon `build/` remains gitignored; PoC sources are force-tracked via `.gitignore` exceptions):

| File | Role |
| --- | --- |
| `build/src/verify_static.emel` | `checks`: check, format_check, test Js, test Native, `emela_native` |
| `build/src/verify_noros.emel` | same without `emela_native` (green without ROS) |
| `build/src/rosidl.emel` | press prototype: `make_directory` + `Command.with_env` |
| `build/src/gen_interfaces.emel` | `generate_interfaces() \|> write_to("src")` |

### verify_static / verify_noros results

```text
# plan
env -u EMELA_CC_ARGS emela run build/src/verify_static.emel -- plan
# → check/format as ✓; tests as $; emela_native as + main (new)

# run (no ROS)
env -u EMELA_CC_ARGS emela run build/src/verify_static.emel
# → 4 passed; emela_native FAILED (rcl/rcl.h); exit 1

env -u EMELA_CC_ARGS emela run build/src/verify_noros.emel
# → 4 passed; exit 0
```

Comparison with `./verify.sh` on this VM:

| Stage | verify.sh | Cidery |
| --- | --- | --- |
| emela check | ok | ok (`emela_check`) |
| test js | ok | ok |
| test native (`env -u EMELA_CC_ARGS`) | ok | ok only if caller unsets `EMELA_CC_ARGS` (**EmelaOptions has no env**) |
| `./run.sh test` / rcl native build | FAIL (no ROS) | `emela_native` FAIL (same missing headers) |
| gcc -fsyntax-only | FAIL (no ROS) | **not expressible** with `cc` (Executable-only) |
| DDS smoke | skipped | out of scope (no SIGINT / background in Cidery) |

### Caching (measured)

Second `verify_static` run still spent ~0.2s / 0.2s / 1.3s / 51s on check / format / js / native tests. **[確認]** those steps use `Runner.ask` / `Runner.run`, which are not content-cached. `emela_native` uses `Runner.make` (would cache on success); on failure it re-runs every time (~29s).

### gen_interfaces press

```text
emela run build/src/gen_interfaces.emel
# → error: AMENT_PREFIX_PATH is unset (fail-fast in the press)
```

**[確認]** custom press can call `Command.with_env` / `without_env` (API in cidery `src/core/command.emel`). **[確認]** generic `tool()` and `EmelaOptions` cannot. **[確認]** `write_to` has no check-only failure mode; plan does not write, but does not exit non-zero for “would change files”. Directory output requires `make_directory` (decisions/0013: `tool` is one file).

## Verified upstream contribution list (`emela-lang/cidery`)

Prioritized by friction actually hit in this PoC:

1. **Per-step env on `EmelaOptions` / `tool` / `make_file`**  
   **Why:** `verify.sh` needs `env -u EMELA_CC_ARGS` for native tests; ROS builds need `EMELA_CC_ARGS`, `FASTDDS_*`, etc.  
   **API:** `Request` already has `env: List[EnvChange]` and `with_env` / `without_env` (`src/core/command.emel`). `EmelaOptions` is only `(program, args)` (`src/emela.emel`). `tool`/`make_file` always `Command.new` with no env (`src/core/command_line.emel`).  
   **Note:** README still says env is out of scope; exposing it on presses is the narrow fix rclemel needs.

2. **`write_to --check` (or `write_to_check`)**  
   **Why:** `tools/gen_interfaces.sh --check` must exit 1 when committed generated code is stale (CI).  
   **API:** `write_to` in `src/core/generated.emel` always returns `EXIT_SUCCESS` after `Runner.write`; plan skips work and still exits 0.

3. **Directory-output generic `tool` (or `tool_directory`)**  
   **Why:** generators like `rosidl_generator_emela` write many files; without a press you cannot use `tool()`.  
   **API:** `Runner.make_directory` exists; `tool` only wraps `make_file`. decisions/0013: “Those that make a directory… are not there yet”.

4. **Non-executable `cc` modes**  
   **Why:** `verify.sh` `gcc -fsyntax-only -Wall -Wextra`; `faults.sh` builds `fault_inject.so` for `LD_PRELOAD`.  
   **API:** `Cidery.CCompile.cc` returns `Executable` via `runner.make` with `-o` (`src/c_compile.emel`). No syntax-only or shared-library artifact type.

5. **(Related Emela, not Cidery)** Doctor `runtime_headers` ignores `#if` — fix in `emela-lang/emela` `doctor.rs` so Linux `emela doctor` matches real native builds.

### Still shell-only (confirmed limits, not proposed as small PRs)

- DDS smoke / stress / faults that need background processes + **SIGINT** + exit-code checks (Cidery stops children with SIGTERM→SIGKILL; no timeout/background API).  
- `source setup.bash` as a step (env dump of a sourced script).  
- Installing ROS / tools (decisions/0009).

## How to run

```sh
export PATH="$HOME/.emela/bin:$PATH"
export EMELA_CC=gcc
(cd build && emela pome install)
env -u EMELA_CC_ARGS emela run build/src/verify_noros.emel
env -u EMELA_CC_ARGS emela run build/src/verify_static.emel -- plan
# with ROS:
#   source /opt/ros/lyrical/setup.bash
#   export EMELA_CC_ARGS="$(tools/cc_args.sh)"
#   emela run build/src/verify_static.emel
#   emela run build/src/gen_interfaces.emel
```

Existing `*.sh` scripts are untouched.
