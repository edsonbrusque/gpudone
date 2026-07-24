# GPU Monitor

Beeps when your GPU finishes a burst of work — model load, inference, render.

Point your long-running GPU job at the machine, start `gpu_monitor`, and walk away: when utilization has been quiet for a sustained window after a busy episode, you get a two-tone beep. The detection is time-debounced, so the 0–100% utilization bounces between kernels during real work (visible in any Afterburner chart) don't cause false "done" alerts.

One codebase, runs natively on **Windows**, **Linux**, and **WSL**. Zero dependencies — NVML is loaded at runtime from the NVIDIA driver itself (`nvml.dll` / `libnvidia-ml.so.1`), no CUDA toolkit needed.

## Quick start

```bash
./build.sh                  # builds bin/linux/gpu_monitor and bin/windows/gpu_monitor.exe
./build.sh linux            # Linux target only (no mingw needed)
./bin/linux/gpu_monitor     # in WSL/Linux
```

On Windows (PowerShell or cmd):

```powershell
bin\windows\gpu_monitor.exe
```

Requires g++ for the Linux target and x86_64-w64-mingw32-g++ (mingw-w64) for the Windows cross-build.

## Usage

```
gpu_monitor [options]
  --threshold N   busy when GPU utilization >= N% (default 30, range 1-100)
  --busy-secs N   sustained high seconds before an episode starts (default 3, range 1-3600)
  --idle-secs N   sustained quiet seconds before work counts as done (default 10, range 1-3600)
  --interval N    seconds between polls (default 1, range 1-60)
  --once          print one reading and exit
  --beep          play the notification beep and exit
  --selftest      run the detection logic against a synthetic trace and exit
  -h, --help      show this help
```

While running, a one-line ticker shows state, utilization, temperature, and power:

```
[BUSY] util  87% | 62 C | 214.3 W | 14:32:05
```

State transitions are logged as timestamped lines; "work done" reports how long the episode lasted and beeps.

**How detection works:** IDLE -> BUSY when utilization stays at/above the threshold for `busy-secs` (filters desktop blips); BUSY -> beep -> IDLE only after utilization stays below the threshold for `idle-secs` straight (absorbs the spiky gaps during real work). Model loading and inference merge into one episode; the beep lands when everything is actually finished. If your workload has natural pauses longer than `idle-secs`, raise it.

Under WSL the beep is routed to the Windows side via `powershell.exe` interop; on bare Linux it falls back to the terminal bell.

## Notes

- Monitors the first GPU enumerated by NVML (index 0) only.
- NVIDIA GPUs only (NVML). See [CLAUDE.md](CLAUDE.md) for architecture and development notes.
