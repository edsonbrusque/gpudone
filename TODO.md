# TODO

- Validate the default detection thresholds (30% util / 3 s busy / 10 s idle) against a real model-load + inference job on the RTX 3070; adjust defaults if the beep fires early or late.

## Features

- Configuration file for the detection settings (threshold, busy-secs, idle-secs, interval) so the tool can start without CLI flags — simple `key=value` format, looked up next to the binary and/or in the user config dir; CLI flags override file values.
- End-of-run statistics printed on exit: min/max/average utilization, min/max/average power, total energy consumed during the run (integrate power over the poll interval, report Wh), episode count and total busy time.
- `--gpu-index N` to monitor a GPU other than NVML index 0.

## Deferred from 2026-07-24 audit

- Show `n/a` instead of `0 C` / `0.0 W` when temperature/power reads fail, and make those two display-only NVML entry points optional in `load_nvml()` (currently treated as required).
- Restructure CLI parsing to parse-then-dispatch so `--beep`/`--selftest` reject trailing arguments instead of silently ignoring them.
- Make `--beep` exit non-zero when the platform beep path fails (low priority; monitor-loop beeps stay best-effort).
