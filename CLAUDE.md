# GPU_Monitor

Single-file C++17 console tool that beeps when GPU work completes: polls NVML utilization at a configurable interval (default 1 s) and runs it through a time-debounced two-state machine (IDLE/BUSY). Dual-target: native Linux + cross-compiled Windows, built from WSL like SoftDMX/Guardian_Monitor, but with no CMake/vcpkg (zero dependencies).

## Build / run / test

```bash
./build.sh [linux|windows|all]      # default: all -> bin/linux/gpu_monitor, bin/windows/gpu_monitor.exe
./clean.sh                          # removes bin/
./bin/linux/gpu_monitor --selftest  # deterministic check of the detection state machine
./bin/linux/gpu_monitor --once      # one live NVML reading
./bin/linux/gpu_monitor --beep      # preview the notification sound
```

The Windows .exe is runnable from PowerShell at `\\wsl.localhost\Ubuntu\home\brusque\proj\GPU_Monitor\bin\windows\gpu_monitor.exe`.

## Architecture

Everything is in `src/gpu_monitor.cpp`, top to bottom:

- **Platform shims** (`#ifdef _WIN32`): library loading (`LoadLibraryA`/`dlopen`), `sleep_ms`, `notify_beep` (Win32 `Beep()` on Windows; `powershell.exe` interop beep under WSL, `\a` on bare Linux).
- **NVML subset**: the needed entry points are declared in-source and resolved at runtime from the driver's library — no `nvml.h`, no CUDA toolkit, no import libs.
- **State machine**: `state_machine_update()` is a pure function of (state, sample, config) so `run_selftest()` can drive it with a synthetic trace; `main()` drives it with live data.
- **CLI + main loop**: hand-rolled flag parsing, `\r`-ticker status line, timestamped event lines.

## Gotchas

- The Ubuntu mingw cross-toolchain is the **win32-threads** variant: libstdc++ `<thread>`/`<mutex>` are unavailable. Use the `sleep_ms` shim; don't introduce `std::thread`.
- Windows target links `-static -static-libgcc -static-libstdc++` so the .exe has no MinGW DLL dependencies. Keep it that way.
- Runtime strings are **plain ASCII** (no degree symbol) — Windows console codepages mangle UTF-8.
- The ticker uses `\r` + fixed-width padding (`TICKER_WIDTH`), deliberately no ANSI escapes, so it renders correctly even in legacy conhost.
- Detection tuning insight (from live measurements on the RTX 3070): VRAM stays allocated after work finishes (resident model), so memory is useless as a completion signal; utilization bounces 0-100 mid-job, hence the sustained-quiet-window design. Idle baseline: ~0-11% util, ~26 W.

## Session memory

`MEMORY.local.md` (gitignored) holds WIP state and session notes.
