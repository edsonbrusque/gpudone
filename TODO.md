# TODO

## Tech debt

- Route the banner's total-VRAM read through `read_gpu_sample()`. `main()` at `src/gpudone.cpp:1232` re-implements the `entry point non-NULL && rc == NVML_SUCCESS` idiom that `read_gpu_sample()` already owns (`:373`), and it is the only place a sample field is read outside that helper — so a change to how optional sensors are guarded has two sites to find. Taking one sample before the banner and branching on `sample.mem_ok` / `sample.mem.total` also removes the uninitialised `total_mem` local. Costs one extra NVML read at startup, which is why it wasn't folded in with the sensor itself.

- Factor out the three-buffer sensor-formatting block duplicated at `src/gpudone.cpp:1219` (`--once`) and `:1291` (the poll loop). Both declare `mem_buf`/`temp_buf`/`power_buf` and call the three `format_*_field()` helpers in the same order; adding a fourth sensor means editing both. A `format_sensor_fields(const GpuSample *, char *mem, char *temp, char *power)` helper, or a small struct holding the three buffers, keeps the field set in one place.

- Cover the byte -> MiB -> GiB conversions in `--selftest`. The truncating `used / BYTES_PER_MIB` in `stats_update()` (`src/gpudone.cpp:543`) and the three `MIB_PER_GIB` divisions in `print_run_summary()` (`:578-580`) are hand-written unit arithmetic with no test, which is the same gap that `selftest_parse_uint()` was added to close. `minmax_update()` and `stats_update()` are pure and take a `GpuSample` by pointer, so a synthetic-sample case table fits the existing self-test shape and needs no GPU. Watch the rounding: min/max are truncated MiB, the average divides a `unsigned long long` sum.

## Maybe

- Give the Windows binary a stop path that doesn't depend on a console Ctrl+C. It currently stops only when a real console raises `CTRL_C_EVENT`, which the CRT maps to `SIGINT`; a POSIX `SIGINT` sent to the WSL side never crosses over, so in VS Code's integrated terminal the shell returns to a prompt while `gpudone.exe` keeps polling (documented in README.md and CLAUDE.md; predates 0.1.0). Two candidates, neither obviously worth it: `SetConsoleCtrlHandler` alongside the existing `signal()`, which is cheap and picks up Ctrl+Break and console-close but probably won't help the VS Code case since no console event is raised there; or a keypress/broken-stdout stop path, which would work everywhere but needs non-blocking stdin on both platforms without `std::thread` (win32-threads toolchain). Only worth doing if running the Linux binary in those terminals stops being an acceptable answer.
