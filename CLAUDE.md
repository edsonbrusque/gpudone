# gpudone

Single-file C++17 console tool that beeps when GPU work completes: polls NVML utilization at a configurable interval (default 1 s) and runs it through a time-debounced two-state machine (IDLE/BUSY). Dual-target: native Linux + cross-compiled Windows, built from WSL, with no CMake/vcpkg (zero dependencies).

## Build / run / test

```bash
./build.sh [linux|windows|all]      # default: all -> bin/linux/gpudone, bin/windows/gpudone.exe
./clean.sh                          # removes bin/
./check-help.sh                     # README usage block still matches --help
./bin/linux/gpudone --selftest      # deterministic check of detection, argument parsing, and statistics
./bin/linux/gpudone --once          # one live NVML reading
./bin/linux/gpudone --beep          # preview the notification sound
```

The Windows .exe is runnable from PowerShell as `bin\windows\gpudone.exe`; when the working copy lives in WSL, reach it over the `\\wsl.localhost\<distro>\...` share path.

CI (`.github/workflows/ci.yml`) runs that same build/selftest/check-help sequence on pushes to `main`, `v*` tags, and pull requests, and uploads `bin/` as a run artifact. It calls the scripts as `bash ./script.sh`, so CI stays green when the exec bit doesn't survive a checkout (see the `core.fileMode` note below).

## Architecture

Everything is in `src/gpudone.cpp`, top to bottom:

- **Platform shims** (`#ifdef _WIN32`): library loading (`LoadLibraryExA` with a System32-only search / `dlopen`), `sleep_ms`, `executable_dir`/`user_config_dir` (config file lookup), `notify_beep` (Win32 `Beep()` on Windows; `powershell.exe` interop beep under WSL, `\a` on bare Linux).
- **NVML subset**: the needed entry points are declared in-source and resolved at runtime from the driver's library — no `nvml.h`, no CUDA toolkit, no import libs. Temperature, power, and memory are optional (missing entry points or failed reads show `n/a` and stay out of the statistics; `GpuSample` carries per-field `_ok` flags, and `read_gpu_sample()` is the only place their availability is decided). `format_sensor_fields()` renders all three into the single `mem | temp | power` run that both the ticker and `--once` print, so a fourth sensor doesn't touch either format string. Memory binds the **v1** `nvmlDeviceGetMemoryInfo` deliberately — the `_v2` symbol takes a different struct and would misread silently.
- **State machine**: `state_machine_update()` is a pure function of (state, sample, config) so `selftest_detection()` can drive it with a synthetic trace; `main()` drives it with live data.
- **Run statistics**: `RunStats` accumulates min/max/sum per poll plus episode totals; `print_run_summary()` prints the block on Ctrl+C. Memory is accumulated in MiB (a byte count overflows the `unsigned int` that `minmax_update()` takes); power stays in mW. Every figure that carries a unit conversion is derived by `mem_summary_gib()` or `power_summary()` rather than inside the printf, so `--selftest` can reach the arithmetic — including energy, which is derived at print time (`power_sum x interval`) rather than accumulated. Each unit ladder is defined once and derived from its own parts (`BYTES_PER_GIB` from `BYTES_PER_MIB`/`MIB_PER_GIB`, `MW_SECS_PER_WH` from `MW_PER_W`/`SECS_PER_HOUR`). Temperature and utilization stay inline: what earns the extraction is a scale factor, which prints a plausible wrong number that nothing cross-checks, whereas their only arithmetic is a mean whose failure mode is a permanently integral average.
- **CLI + config + main loop**: the `SETTINGS[]` table (flag name = config key, help text, range, pointer-to-member into `Config`) single-sources the CLI parser, the `gpudone.conf` parser, and the help text. `parse_cli()` collects everything into `CliArgs` before dispatch; `--help` and `--version` are print-and-exit modes that override any single other mode flag rather than conflicting with it, and `--version` shares `print_version()` with the startup banner so the displayed name (`PROGRAM_NAME`) and format stay single-sourced; config precedence is defaults < file (`--config`, else exe dir, else user dir) < flags. File parsing is strict: an unknown key, bad value, over-long line, or unreadable file aborts with a specific error.
- **Self-test**: `run_selftest()` sits below the CLI section because it covers all four pure-logic pieces — the state machine trace, a `parse_uint()` case table, and synthetic-sample checks of the memory and power/energy statistics. All four run before the verdict so one failure can't mask another, and the process exit code is what CI reads.

## Gotchas

- The Ubuntu mingw cross-toolchain is the **win32-threads** variant: libstdc++ `<thread>`/`<mutex>` are unavailable. Use the `sleep_ms` shim; don't introduce `std::thread`. CI installs `g++-mingw-w64-x86-64-win32` by name and asserts the variant, so a posix-threads runner can't quietly accept code that won't build here.
- Windows target links `-static -static-libgcc -static-libstdc++` so the .exe has no MinGW DLL dependencies. Keep it that way.
- The Linux binary's **glibc floor is 2.34** (RHEL 9, Ubuntu 22.04, Debian 12), set by `dlopen` and `__libc_start_main`; going lower means building against an older glibc, not editing the source. What raises it accidentally is the C23 `strtol` redirect: on glibc 2.38+, `<stdlib.h>` points `strtol`/`strtoul`/`strtoll` (and the `scanf` family) at `__isoc23_*` variants whenever `__GLIBC_USE (ISOC2X)` is on, which `_GNU_SOURCE` turns on and g++ always defines — so there is no flag to opt out, and `sscanf` is no escape hatch. `parse_uint()` walks digits by hand for this reason; where hand-rolling isn't practical, an asm-name redirect (`extern "C" unsigned long compat_strtoul(const char *, char **, int) __asm__("strtoul");`) binds the pre-C23 symbol instead. `check_linux_abi()` in `build.sh` enforces both halves of the floor on every Linux build: the GLIBC_ version cap, and `libc.so.6` as the *only* shared library — the Linux target is dynamically linked (`-static` would break `dlopen`), so anything that pulls in libstdc++ would add `GLIBCXX_*` symbols the version cap cannot see.
- Runtime strings are **plain ASCII** (no degree symbol) — Windows console codepages mangle UTF-8.
- The ticker uses `\r` + fixed-width padding (`TICKER_WIDTH`), deliberately no ANSI escapes, so it renders correctly even in legacy conhost.
- Detection tuning insight (from live measurements on the RTX 3070): VRAM stays allocated after work finishes (resident model), so memory is useless as a completion signal; utilization bounces 0-100 mid-job, hence the sustained-quiet-window design. VRAM is displayed and summarized (0.2.0) but stays out of the state machine for exactly this reason — don't "fix" the omission. Idle baseline: ~0-11% util, ~26 W (post-job ambient can touch ~26% util). Defaults (30% / 3 s / 10 s) validated on a real 1h07m model-load + inference job: one episode, beep at the true end.
- The README image `docs/screenshot.svg` is a hand-drawn SVG mock of a console session, not a capture: update it by editing the text nodes (and keep `xml:space="preserve"` on each `<text>`, or the run-summary columns collapse). Change the ticker or summary format and the image needs the same edit.
- The Windows .exe stops on Ctrl+C only when a **real console** raises `CTRL_C_EVENT` (the CRT maps it to `SIGINT`, `handle_sigint()` sets `g_stop`). A POSIX `SIGINT` aimed at the WSL-side process is not translated, so `timeout -s INT`, a script, or VS Code's integrated terminal all leave the .exe polling after the shell returns to a prompt - and a second launch then draws over the first. Predates 0.1.0, so don't bisect for it: exercise Windows Ctrl+C from Windows Terminal or PowerShell, and use `taskkill.exe /IM gpudone.exe /F` to clear a stray instance.
- Seen once (2026-07-25): a freshly rebuilt `bin/windows/gpudone.exe` launched from WSL as `./bin/windows/gpudone.exe` printed **pre-rebuild output twice in a row**, while `strings` on that same file showed the new code and a copy at `/mnt/c/...` ran correctly. A controlled A/B rebuild afterwards did not reproduce it, so the cause is unknown - don't treat this as a rule. If a Windows build ever produces impossible output, check `strings` before debugging the source, and re-run from a Windows-side path.
- A stray `gpudone.conf` next to the binary changes behavior silently for anyone who missed the banner line — don't leave test configs in `bin/`.
- `build.sh`/`clean.sh`/`check-help.sh` are `100755` in the index, but Windows tools reaching the working copy over `\\wsl.localhost` can't see the 9p exec bit: a Windows-side commit records `chmod 644`, and a Windows-side *write* clears the bit on disk. This clone sets `core.fileMode false` so git keeps the indexed mode either way; prefer committing from WSL, and after any Windows-side edit check `ls -l *.sh`. The same setting means a *new* script is staged `100644` however it looks on disk — add it with `git add x.sh && git update-index --chmod=+x x.sh`.

## Session memory

`MEMORY.local.md` (gitignored) holds WIP state and session notes.
