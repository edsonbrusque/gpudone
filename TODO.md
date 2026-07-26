# TODO

## Maybe

- Give the Windows binary a stop path that doesn't depend on a console Ctrl+C. It currently stops only when a real console raises `CTRL_C_EVENT`, which the CRT maps to `SIGINT`; a POSIX `SIGINT` sent to the WSL side never crosses over, so in VS Code's integrated terminal the shell returns to a prompt while `gpudone.exe` keeps polling (documented in README.md and CLAUDE.md; predates 0.1.0). Two candidates, neither obviously worth it: `SetConsoleCtrlHandler` alongside the existing `signal()`, which is cheap and picks up Ctrl+Break and console-close but probably won't help the VS Code case since no console event is raised there; or a keypress/broken-stdout stop path, which would work everywhere but needs non-blocking stdin on both platforms without `std::thread` (win32-threads toolchain). Only worth doing if running the Linux binary in those terminals stops being an acceptable answer.
