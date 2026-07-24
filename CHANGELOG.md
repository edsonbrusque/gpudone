# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/), and this project adheres to [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added

- Initial implementation: console tool that watches NVIDIA GPU utilization via NVML and beeps when a burst of GPU work (model load, inference, render) finishes. Time-debounced busy/idle detection with tunable `--threshold`, `--busy-secs`, `--idle-secs`, and `--interval`; live one-line ticker showing state, utilization, temperature, and power; `--once`, `--beep`, `--selftest`, and `--version` modes. Runs natively on Windows, Linux, and WSL with zero dependencies — NVML is loaded at runtime from the installed NVIDIA driver, no CUDA toolkit required.
- Added an end-of-run summary printed on Ctrl+C: run duration, min/avg/max utilization, power, and temperature, total energy consumed (Wh), and episode count with total busy time; an episode still in progress shows its elapsed work.
- Added a `gpudone.conf` config file (one `key=value` per line, keys named like the long options) searched next to the executable, then in the user config dir (`~/.config` — or `$XDG_CONFIG_HOME` — on Linux, `%APPDATA%` on Windows); `--config FILE` loads an explicit file instead. CLI flags override file values, and the startup banner names the file that was loaded. Unknown keys, bad values, or over-long lines abort with the offending line number, and an unreadable config file is an error rather than a silent skip.
- Added `--gpu-index N` to monitor a GPU other than NVML index 0.
- Added the MIT license (`LICENSE`).

### Changed

- Sensor fields now show `n/a` instead of `0 C` / `0.0 W` when a temperature or power read fails, and drivers lacking those NVML entry points no longer prevent the tool from running.
- Bad or conflicting command-line arguments are now rejected in every mode, and inapplicable ones in every mode that acts on them — `--beep`/`--selftest` refuse settings flags and `--config` instead of silently ignoring them.
- `--beep` now exits non-zero when the beep cannot be played.
