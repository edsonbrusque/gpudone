# TODO

## Tech debt

- Name the `3.6e6` in the energy line (`src/gpudone.cpp:627`). It is the only compound-unit conversion in the file written as a bare literal — mW-seconds to Wh — while the memory ladder next to it derives `BYTES_PER_MIB` / `MIB_PER_GIB` / `BYTES_PER_GIB` from one another precisely so the units have a single definition. Two named constants (or one, with the poll-interval factor spelled out) would put the energy figure on the same footing, and would make it reachable from `--selftest` the way `mem_summary_gib()` now is.

## Maybe

- Give the Windows binary a stop path that doesn't depend on a console Ctrl+C. It currently stops only when a real console raises `CTRL_C_EVENT`, which the CRT maps to `SIGINT`; a POSIX `SIGINT` sent to the WSL side never crosses over, so in VS Code's integrated terminal the shell returns to a prompt while `gpudone.exe` keeps polling (documented in README.md and CLAUDE.md; predates 0.1.0). Two candidates, neither obviously worth it: `SetConsoleCtrlHandler` alongside the existing `signal()`, which is cheap and picks up Ctrl+Break and console-close but probably won't help the VS Code case since no console event is raised there; or a keypress/broken-stdout stop path, which would work everywhere but needs non-blocking stdin on both platforms without `std::thread` (win32-threads toolchain). Only worth doing if running the Linux binary in those terminals stops being an acceptable answer.
