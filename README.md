# gpudone

Beeps when your NVIDIA GPU finishes a burst of work — model load, inference, render.

[![CI](https://github.com/edsonbrusque/gpudone/actions/workflows/ci.yml/badge.svg)](https://github.com/edsonbrusque/gpudone/actions/workflows/ci.yml)

Point your long-running GPU job at the machine, start `gpudone`, and walk away: when utilization has been quiet for a sustained window after a busy episode, you get a two-tone beep. The detection is time-debounced, so the 0-100% utilization bounces between kernels during real work (visible in any Afterburner chart) don't cause false "done" alerts.

**NVIDIA GPUs only** — detection runs on NVML, and one GPU is watched at a time (`--gpu-index`). One codebase, runs natively on **Windows**, **Linux**, and **WSL**. Zero dependencies: NVML is loaded at runtime from the NVIDIA driver itself (`nvml.dll` / `libnvidia-ml.so.1`), no CUDA toolkit needed.

![gpudone watching a 20-minute inference job on an RTX 3070: startup banner, the busy and work-done events, the live ticker, and the run summary printed on Ctrl+C](docs/screenshot.svg)

## Quick start

```bash
./build.sh                  # builds bin/linux/gpudone and bin/windows/gpudone.exe
./build.sh linux            # Linux target only (no mingw needed)
./bin/linux/gpudone         # in WSL/Linux
```

On Windows (PowerShell or cmd):

```powershell
bin\windows\gpudone.exe
```

Requires g++ for the Linux target and x86_64-w64-mingw32-g++ (mingw-w64) for the Windows cross-build. The Linux build also runs `readelf` (binutils) to check the binary's glibc floor.

## Usage

```
gpudone [options]
  --threshold N   busy when GPU utilization >= N% (default 30, range 1-100)
  --busy-secs N   sustained high seconds before an episode starts (default 3, range 1-3600)
  --idle-secs N   sustained quiet seconds before work counts as done (default 10, range 1-3600)
  --interval N    seconds between polls (default 1, range 1-60)
  --gpu-index N   NVML index of the GPU to monitor (default 0, range 0-63)
  --config FILE   load settings from FILE (error if missing)
  --once          print one reading and exit
  --beep          play the notification beep and exit
  --selftest      check detection, argument parsing, and statistics, then exit
  -h, --help      show this help
  --version       show the version and exit

Without --config, settings load from gpudone.conf next to the executable,
else from the user config dir (~/.config on Linux, %APPDATA% on
Windows). File format: one key=value per line, keys named like the
long options; CLI flags override file values.
```

Settings can also live in a `gpudone.conf` file — one `key=value` per line (`#` comments allowed), keys named like the long options:

```ini
# fire later for jobs with long natural pauses
idle-secs = 30
interval = 2
```

The file is searched next to the executable first, then in the user config dir (`~/.config/gpudone.conf` — or `$XDG_CONFIG_HOME/gpudone.conf` if set — on Linux, `%APPDATA%\gpudone.conf` on Windows); CLI flags override file values.

While running, a one-line ticker shows state, utilization, VRAM in use, temperature, and power:

```
[BUSY] util  87% |   6.2 GiB |  62 C |  214.3 W | 14:32:05
```

When the driver reports it, total VRAM is printed once in the startup banner, so the ticker carries only the used figure. That figure is device-wide — every process on the card counts towards it, not just your job — and it includes the driver's reserved block, so it reads above the `Used` line in `nvidia-smi` by whatever that card and driver reserve (a couple of hundred MiB is typical).

State transitions are logged as timestamped lines; "work done" reports how long the episode lasted and beeps. Ctrl+C stops the monitor and prints a run summary:

```
Run summary
  Duration:     19m 59s (1183 samples)
  Utilization:  min 0% | avg 73.4% | max 100%
  Memory:       min 0.4 GiB | avg 6.1 GiB | max 6.2 GiB
  Power:        min 26.4 W | avg 171.4 W | max 220.0 W
  Energy:       56.3 Wh
  Temperature:  min 46 C | avg 65.0 C | max 70 C
  Episodes:     1 completed | busy 19m 17s total
```

**How detection works:** IDLE -> BUSY when utilization stays at/above the threshold for `busy-secs` (filters desktop blips); BUSY -> beep -> IDLE only after utilization stays below the threshold for `idle-secs` straight (absorbs the spiky gaps during real work). Model loading and inference merge into one episode; the beep lands when everything is actually finished. If your workload has natural pauses longer than `idle-secs`, raise it.

Under WSL the beep is routed to the Windows side via `powershell.exe` interop; on bare Linux it falls back to the terminal bell.

**Stopping the Windows build:** Ctrl+C works from a real console — Windows Terminal, PowerShell, or `cmd`. Some embedded terminals, VS Code's integrated terminal among them, deliver Ctrl+C as a POSIX signal to the WSL side instead, and that never reaches the Windows process: the shell returns to a prompt while `gpudone.exe` keeps running and printing. Use `./bin/linux/gpudone` in those terminals, or stop a stray instance with `taskkill.exe /IM gpudone.exe /F`.

## License

MIT — see [LICENSE](LICENSE). Architecture and development notes are in [CLAUDE.md](CLAUDE.md).
