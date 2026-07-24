# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/), and this project adheres to [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added

- Initial implementation: console tool that watches NVIDIA GPU utilization via NVML and beeps when a burst of GPU work (model load, inference, render) finishes. Time-debounced busy/idle detection with tunable `--threshold`, `--busy-secs`, `--idle-secs`, and `--interval`; live one-line ticker showing state, utilization, temperature, and power; `--once`, `--beep`, and `--selftest` modes. Runs natively on Windows, Linux, and WSL with zero dependencies — NVML is loaded at runtime from the installed NVIDIA driver, no CUDA toolkit required.
