# TODO

## Maybe

- Give the Windows binary a stop path that doesn't depend on a console Ctrl+C. It currently stops only when a real console raises `CTRL_C_EVENT`, which the CRT maps to `SIGINT`; a POSIX `SIGINT` sent to the WSL side never crosses over, so in VS Code's integrated terminal the shell returns to a prompt while `gpudone.exe` keeps polling (documented in README.md and CLAUDE.md; predates 0.1.0). Of the obvious candidates only one addresses that case, which is why this stays a Maybe:
  - `SetConsoleCtrlHandler` alongside the existing `signal()` is cheap and would add Ctrl+Break and console-close to the real-console path, but no console event is raised in the VS Code case, so it changes nothing there.
  - A broken-stdout path is ruled out: the orphan keeps drawing to the same terminal (a second launch overwrites the first), so the interop relay survives and there is no closed pipe to detect.
  - A keypress path works, but only while the process is still in the foreground, and it needs non-blocking stdin on both platforms — raw mode with restore-on-exit on Linux, console-vs-pipe handling on Windows, no `std::thread` (win32-threads toolchain) — for what would be the largest block of platform-shim code in the file.
  - Exiting when a handle to the interop parent signals is Windows-only and skips the stdin work, but it rests on that parent actually dying with the shell (a shared `wslhost.exe` would make it inert), and it would cut short legitimate detached launches.

  Only worth doing if running the Linux binary in those terminals stops being an acceptable answer.
