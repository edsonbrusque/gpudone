# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/), and this project adheres to [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added

- `--exec CMD` runs a command when a burst of work finishes, so a notification can reach a phone or a chat channel rather than only the room the machine is in. The beep still fires. The command goes to the local shell with `GPUDONE_WORK_SECS`, `GPUDONE_WORK_HUMAN` and `GPUDONE_GPU_NAME` set, and can be kept in `gpudone.conf` as `exec = ...`. A command that exits non-zero is reported as a log line and monitoring carries on.
- Release downloads now include a `SHA256SUMS` file, so a downloaded binary can be checked against the one CI built (`sha256sum --ignore-missing -c SHA256SUMS`, or `Get-FileHash` on Windows).

## v0.2.0 — 2026-07-26 10:50 UTC

### Added

- VRAM usage: the ticker shows memory in use, the startup banner shows the card's total capacity, and the Ctrl+C summary reports min/avg/max. The figure is device-wide, so every process on the card counts towards it, and it includes the driver's reserved block — it reads above the `Used` line in `nvidia-smi` by whatever that card and driver reserve. Drivers whose NVML lacks the memory entry point show `n/a`, as with temperature and power.

### Changed

- The `--once` line gained the memory field, in the same position the ticker uses (directly after utilization). Scripts reading that line by field position need adjusting.
- `--selftest` now checks argument parsing and the run statistics as well as the detection logic, and prints a result line for each.

### Fixed

- The Linux binary now runs on glibc 2.34 and newer — RHEL 9, Ubuntu 22.04, Debian 12 — instead of requiring 2.38, which limited the release download to distros from 2023 onward. Nothing about how arguments and config values are accepted changed.

## v0.1.0 — 2026-07-25 21:18 UTC

First release.

### Added

- Console tool that watches NVIDIA GPU utilization through NVML and beeps when a burst of GPU work (model load, inference, render) finishes. Detection is time-debounced via `--threshold`, `--busy-secs`, and `--idle-secs`, so the utilization dips that happen between kernels during real work don't fire a premature "done".
- Live one-line ticker showing state, utilization, temperature, and power, at a `--interval` of your choosing. Temperature and power read `n/a` when the driver doesn't report them, rather than showing a fabricated zero.
- End-of-run summary on Ctrl+C: duration and sample count, min/avg/max utilization, power and temperature, energy consumed in Wh, and completed episodes with total busy time. An episode still running shows its elapsed work.
- `gpudone.conf` configuration file — one `key=value` per line, keys named like the long options — searched next to the executable and then in the user config dir (`$XDG_CONFIG_HOME` or `~/.config` on Linux, `%APPDATA%` on Windows); `--config FILE` loads an explicit file instead. Command-line flags override file values, and the startup banner names the file that was loaded. An unknown key, bad value, over-long line, or unreadable file is an error naming the offending line, never a silent fallback to defaults.
- `--gpu-index N` to watch a GPU other than NVML index 0.
- `--once` for a single reading, `--beep` to preview the notification sound (non-zero exit if it can't be played), `--selftest` to check the detection logic against a synthetic trace, plus `--version` and `--help`.
- Runs natively on Windows, Linux, and WSL with zero dependencies: NVML is loaded at runtime from the installed NVIDIA driver, so no CUDA toolkit or import library is needed to build or run.
- MIT license.
