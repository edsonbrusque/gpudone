# gpudone

Single-file C++17 console tool that beeps when GPU work completes: polls NVML utilization at a configurable interval (default 1 s) and runs it through a time-debounced two-state machine (IDLE/BUSY). Dual-target: native Linux + cross-compiled Windows, built from WSL, with no CMake/vcpkg (zero dependencies).

## Build / run / test

```bash
./build.sh [linux|windows|all]      # default: all -> bin/linux/gpudone, bin/windows/gpudone.exe
./clean.sh                          # removes bin/
./check-help.sh                     # README usage block still matches --help
./bin/linux/gpudone --selftest      # deterministic check of the detection state machine
./bin/linux/gpudone --once          # one live NVML reading
./bin/linux/gpudone --beep          # preview the notification sound
```

The Windows .exe is runnable from PowerShell as `bin\windows\gpudone.exe`; when the working copy lives in WSL, reach it over the `\\wsl.localhost\<distro>\...` share path.

CI (`.github/workflows/ci.yml`) runs that same build/selftest/check-help sequence on pushes to `main`, `v*` tags, and pull requests, and uploads `bin/` as a run artifact. It calls the scripts as `bash ./script.sh`, so CI stays green when the exec bit doesn't survive a checkout (see the `core.fileMode` note below).

## Architecture

Everything is in `src/gpudone.cpp`, top to bottom:

- **Platform shims** (`#ifdef _WIN32`): library loading (`LoadLibraryExA` with a System32-only search / `dlopen`), `sleep_ms`, `executable_dir`/`user_config_dir` (config file lookup), `notify_beep` (Win32 `Beep()` on Windows; `powershell.exe` interop beep under WSL, `\a` on bare Linux).
- **NVML subset**: the needed entry points are declared in-source and resolved at runtime from the driver's library — no `nvml.h`, no CUDA toolkit, no import libs. Temperature and power are optional (missing entry points or failed reads show `n/a` and stay out of the statistics; `GpuSample` carries per-field `_ok` flags).
- **State machine**: `state_machine_update()` is a pure function of (state, sample, config) so `run_selftest()` can drive it with a synthetic trace; `main()` drives it with live data.
- **Run statistics**: `RunStats` accumulates min/max/sum per poll plus episode totals; `print_run_summary()` prints the block on Ctrl+C. Energy is derived at print time (`power_sum x interval`), not accumulated.
- **CLI + config + main loop**: the `SETTINGS[]` table (flag name = config key, help text, range, pointer-to-member into `Config`) single-sources the CLI parser, the `gpudone.conf` parser, and the help text. `parse_cli()` collects everything into `CliArgs` before dispatch; `--help` and `--version` are print-and-exit modes that override any single other mode flag rather than conflicting with it, and `--version` shares `print_version()` with the startup banner so the displayed name (`PROGRAM_NAME`) and format stay single-sourced; config precedence is defaults < file (`--config`, else exe dir, else user dir) < flags. File parsing is strict: an unknown key, bad value, over-long line, or unreadable file aborts with a specific error.

## Gotchas

- The Ubuntu mingw cross-toolchain is the **win32-threads** variant: libstdc++ `<thread>`/`<mutex>` are unavailable. Use the `sleep_ms` shim; don't introduce `std::thread`. CI installs `g++-mingw-w64-x86-64-win32` by name and asserts the variant, so a posix-threads runner can't quietly accept code that won't build here.
- Windows target links `-static -static-libgcc -static-libstdc++` so the .exe has no MinGW DLL dependencies. Keep it that way.
- Runtime strings are **plain ASCII** (no degree symbol) — Windows console codepages mangle UTF-8.
- The ticker uses `\r` + fixed-width padding (`TICKER_WIDTH`), deliberately no ANSI escapes, so it renders correctly even in legacy conhost.
- Detection tuning insight (from live measurements on the RTX 3070): VRAM stays allocated after work finishes (resident model), so memory is useless as a completion signal; utilization bounces 0-100 mid-job, hence the sustained-quiet-window design. Idle baseline: ~0-11% util, ~26 W (post-job ambient can touch ~26% util). Defaults (30% / 3 s / 10 s) validated on a real 1h07m model-load + inference job: one episode, beep at the true end.
- The README image `docs/screenshot.svg` is a hand-drawn SVG mock of a console session, not a capture: update it by editing the text nodes (and keep `xml:space="preserve"` on each `<text>`, or the run-summary columns collapse). Change the ticker or summary format and the image needs the same edit.
- A stray `gpudone.conf` next to the binary changes behavior silently for anyone who missed the banner line — don't leave test configs in `bin/`.
- `build.sh`/`clean.sh`/`check-help.sh` are `100755` in the index, but Windows tools reaching the working copy over `\\wsl.localhost` can't see the 9p exec bit: a Windows-side commit records `chmod 644`, and a Windows-side *write* clears the bit on disk. This clone sets `core.fileMode false` so git keeps the indexed mode either way; prefer committing from WSL, and after any Windows-side edit check `ls -l *.sh`. The same setting means a *new* script is staged `100644` however it looks on disk — add it with `git add x.sh && git update-index --chmod=+x x.sh`.

## Session memory

`MEMORY.local.md` (gitignored) holds WIP state and session notes.
