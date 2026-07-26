// gpudone - beeps when GPU work completes.
//
// Watches GPU utilization via NVML and detects work episodes with a
// time-debounced state machine: an episode starts when utilization stays
// at or above the threshold, and ends (with a notification beep) only after it
// stays below the threshold for a sustained quiet window. The quiet window
// is what absorbs the 0-100% utilization bounces between kernels during
// real work (model loading, inference batches), so the beep fires once,
// when the job is actually finished.
//
// Zero dependencies: the needed NVML entry points are declared below and
// resolved at runtime from the driver's own library (nvml.dll on Windows,
// libnvidia-ml.so.1 on Linux/WSL). No CUDA toolkit required.
//
// Build: ./build.sh [linux|windows|all]

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

// Display name for the banner and --version; argv[0] is used where the
// point is to echo back how the user actually invoked the tool.
static const char *PROGRAM_NAME = "gpudone";
static const char *VERSION = "0.3.0-dev";

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

// Longest --exec command line. Declared here rather than with the other
// buffer sizes below because Config stores the command inline: a config
// file value lives in load_config_file()'s stack buffer, so a pointer to
// it would dangle. An over-long value is rejected rather than truncated -
// a shell command cut short runs something the user did not write.
static const size_t EXEC_CMD_BUF_LEN = 512;

struct Config {
    unsigned int threshold_pct;        // busy when utilization >= this
    unsigned int busy_secs;            // sustained high time before an episode starts
    unsigned int idle_secs;            // sustained quiet time before work is considered done
    unsigned int interval_secs;        // seconds between NVML polls
    unsigned int gpu_index;            // which NVML device to monitor
    char exec_cmd[EXEC_CMD_BUF_LEN];   // command run when an episode completes ("" = none)
};

static const Config DEFAULT_CONFIG = {30, 3, 10, 1, 0, ""};

// The tunable settings as data: long CLI flag name (which is also the
// config file key), usage description, valid range, and which Config
// field it fills. Single source of truth for the CLI parser, the config
// file parser, and the help text, so names and ranges can't drift apart.
// `unsigned int Config::*field` is a pointer-to-member: it stores *which*
// field to touch, and `cfg.*field` then reads or writes that field on a
// concrete Config.
// `monitor_only` marks a setting that only means something across a series of
// samples, so it is inert in the single-reading modes and rejected there
// rather than silently ignored. Device selection is not monitor-only: it says
// which GPU to look at, which every mode that looks at one needs.
struct SettingDesc {
    const char *name;
    const char *help;
    unsigned int min;
    unsigned int max;
    unsigned int Config::*field;
    bool monitor_only;
};

static const SettingDesc SETTINGS[] = {
    {"threshold", "busy when GPU utilization >= N%", 1, 100, &Config::threshold_pct, true},
    {"busy-secs", "sustained high seconds before an episode starts", 1, 3600, &Config::busy_secs, true},
    {"idle-secs", "sustained quiet seconds before work counts as done", 1, 3600, &Config::idle_secs, true},
    {"interval", "seconds between polls", 1, 60, &Config::interval_secs, true},
    {"gpu-index", "NVML index of the GPU to monitor", 0, 63, &Config::gpu_index, false},
};

static const size_t NUM_SETTINGS = sizeof(SETTINGS) / sizeof(SETTINGS[0]);

// The exec hook is the one setting outside SETTINGS[], whose entries are
// typed `unsigned int Config::*` and cannot hold a string. Both parsers and
// the help text special-case it; the name lives here so those three sites
// cannot drift the way the table prevents for everything else. A second
// string or bool setting is the point at which the table should grow a type
// tag instead and the special cases should go away.
static const char *EXEC_SETTING_NAME = "exec";

// Config file name searched for next to the executable and in the user
// config dir (see apply_config()).
static const char *CONFIG_FILE_NAME = "gpudone.conf";

// Width the status ticker line is padded to, so that a shorter line
// printed with \r fully overwrites a longer one without ANSI escapes
// (plain \r + padding works in every console, including old conhost).
// Must stay above the longest line the loop can emit: state, util, memory,
// temperature, power, and clock reach 58 characters. Each sensor field is
// padded to its own widest rendering (100+ C, 1000+ W, 100+ GiB), so that
// 58 is the width of every line, not just the worst case - a field that
// grew with its value would shift the columns to its right mid-run.
// Re-measure when a field is added rather than assuming the margin holds.
static const int TICKER_WIDTH = 60;

// Notification sound: two rising tones, "work done". Single source of
// truth for the Windows and WSL beep paths (bare Linux falls back to
// the terminal bell and uses none of these).
static const unsigned int BEEP_TONE1_HZ = 1000;
static const unsigned int BEEP_TONE2_HZ = 1400;
static const unsigned int BEEP_TONE_MS = 350;

// Shared buffer sizes for the clock stamp and one console line, named so
// the declaration sites in log_event() and main() can't drift apart.
static const size_t CLOCK_BUF_LEN = 16;
static const size_t LINE_BUF_LEN = 128;

// Same idea for the sensor display fields ("224.7 W") and formatted
// durations ("999h 59m 59s"), each declared at more than one site.
static const size_t SENSOR_BUF_LEN = 16;
static const size_t DURATION_BUF_LEN = 32;

// The GPU name NVML reports, and the "NAME=value" string set_env_var()
// builds. The longest entry the exec hook sets is GPUDONE_GPU_NAME plus that
// name, so the second size is derived from the first rather than guessed.
static const size_t GPU_NAME_BUF_LEN = 96;
static const size_t ENV_ENTRY_BUF_LEN = GPU_NAME_BUF_LEN + 32;

// The sensor fields joined into the one run both display paths print: three
// full field buffers plus the separators between them, rounded up.
static const size_t SENSOR_LINE_BUF_LEN = 4 * SENSOR_BUF_LEN;

// Filesystem paths assembled during the config file lookup.
static const size_t PATH_BUF_LEN = 512;

// Configuration file lines; comments can run long, and a line that
// overflows even this is reported rather than misparsed.
static const size_t CONFIG_LINE_BUF_LEN = 512;

// ---------------------------------------------------------------------------
// Platform shims
// ---------------------------------------------------------------------------

#ifdef _WIN32

typedef HMODULE LibHandle;

static LibHandle library_open(const char *name) {
    // System32-only search keeps a same-named DLL planted next to the .exe
    // from shadowing the driver's copy. Absolute paths load as given.
    return LoadLibraryExA(name, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

static void *library_symbol(LibHandle lib, const char *name) {
    return (void *)GetProcAddress(lib, name);
}

static void sleep_ms(unsigned int ms) {
    Sleep(ms);
}

// Directory of the running executable, trailing separator included, for
// the config file lookup. Returns false if it can't be determined.
static bool executable_dir(char *buf, size_t len) {
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)len);
    if (n == 0 || n >= len) {
        return false;
    }
    char *slash = strrchr(buf, '\\');
    if (slash == NULL) {
        return false;
    }
    slash[1] = '\0';
    return true;
}

// User configuration directory, trailing separator included. Returns
// false if it can't be determined.
static bool user_config_dir(char *buf, size_t len) {
    const char *base = getenv("APPDATA");
    if (base == NULL) {
        return false;
    }
    int n = snprintf(buf, len, "%s\\", base);
    return n > 0 && (size_t)n < len;
}

// Play the notification sound; returns false if the platform beep path
// reported failure. blocking only matters on the WSL path - Beep() is
// synchronous anyway.
static bool notify_beep(bool blocking) {
    (void)blocking;
    // Beep() blocks, but 700 ms once per completed episode is harmless
    // to the 1 s poll loop.
    bool ok = Beep(BEEP_TONE1_HZ, BEEP_TONE_MS) != 0;
    ok = Beep(BEEP_TONE2_HZ, BEEP_TONE_MS) != 0 && ok;
    return ok;
}

// Export one variable to the commands the exec hook runs. _putenv updates
// the CRT's environment table, which is the copy msvcrt's system() hands to
// the child; SetEnvironmentVariableA would update the Win32 block instead.
// The CRT copies the string, so the caller's buffer need not outlive this.
static bool set_env_var(const char *name, const char *value) {
    char entry[ENV_ENTRY_BUF_LEN];
    int n = snprintf(entry, sizeof(entry), "%s=%s", name, value);
    if (n < 0 || (size_t)n >= sizeof(entry)) {
        return false;
    }
    return _putenv(entry) == 0;
}

// Run cmd through cmd.exe, blocking until it finishes. Returns true when it
// ran and exited zero; otherwise detail gets a short reason for the log line.
static bool run_command(const char *cmd, char *detail, size_t len) {
    // Windows system() returns the command's exit code directly, except for
    // -1, which means the interpreter could not be started at all.
    int rc = system(cmd);
    if (rc == -1) {
        snprintf(detail, len, "could not start a command interpreter: %s", strerror(errno));
        return false;
    }
    if (rc != 0) {
        snprintf(detail, len, "exit %d", rc);
        return false;
    }
    return true;
}

#else

typedef void *LibHandle;

static LibHandle library_open(const char *name) {
    return dlopen(name, RTLD_NOW);
}

static void *library_symbol(LibHandle lib, const char *name) {
    return dlsym(lib, name);
}

static void sleep_ms(unsigned int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

// Directory of the running executable, trailing separator included, for
// the config file lookup. Returns false if it can't be determined.
static bool executable_dir(char *buf, size_t len) {
    ssize_t n = readlink("/proc/self/exe", buf, len - 1);
    if (n <= 0 || (size_t)n >= len - 1) {
        // n == len - 1 means readlink may have truncated the path.
        return false;
    }
    buf[n] = '\0';
    char *slash = strrchr(buf, '/');
    if (slash == NULL) {
        return false;
    }
    slash[1] = '\0';
    return true;
}

// User configuration directory, trailing separator included. Returns
// false if it can't be determined.
static bool user_config_dir(char *buf, size_t len) {
    // freedesktop convention: XDG_CONFIG_HOME overrides ~/.config.
    const char *xdg = getenv("XDG_CONFIG_HOME");
    int n;
    if (xdg != NULL && xdg[0] != '\0') {
        n = snprintf(buf, len, "%s/", xdg);
    } else {
        const char *home = getenv("HOME");
        if (home == NULL) {
            return false;
        }
        n = snprintf(buf, len, "%s/.config/", home);
    }
    return n > 0 && (size_t)n < len;
}

// Play the notification sound; returns false if the platform beep path
// reported failure. On WSL, blocking selects a synchronous interop shell
// whose exit status reflects the real beep attempt (--beep uses this);
// non-blocking backgrounds it so powershell's ~1 s startup can't stall
// the poll loop, at the cost of a status that only covers the spawn.
static bool notify_beep(bool blocking) {
    if (getenv("WSL_DISTRO_NAME") != NULL) {
        // Under WSL the sound must come out of Windows; use interop.
        char cmd[192];
        snprintf(cmd, sizeof(cmd),
                 "powershell.exe -NoProfile -Command "
                 "'[console]::beep(%u,%u); [console]::beep(%u,%u)' "
                 ">/dev/null 2>&1%s",
                 BEEP_TONE1_HZ, BEEP_TONE_MS, BEEP_TONE2_HZ, BEEP_TONE_MS,
                 blocking ? "" : " &");
        return system(cmd) == 0;
    } else {
        // Bare Linux: terminal bell.
        (void)blocking;
        bool ok = fputs("\a", stdout) != EOF;
        ok = fflush(stdout) == 0 && ok;
        return ok;
    }
}

// Export one variable to the commands the exec hook runs. setenv() copies
// both strings, so the caller's buffers need not outlive this.
static bool set_env_var(const char *name, const char *value) {
    return setenv(name, value, 1) == 0;
}

// Run cmd through /bin/sh, blocking until it finishes. Returns true when it
// ran and exited zero; otherwise detail gets a short reason for the log line.
static bool run_command(const char *cmd, char *detail, size_t len) {
    // POSIX system() returns a wait status, not an exit code: -1 when the child
    // could not be created or its status could not be obtained, otherwise the
    // status the macros decode. A shell that cannot be executed, and a command
    // the shell cannot find, both surface as exit 127 rather than as -1.
    int rc = system(cmd);
    if (rc == -1) {
        snprintf(detail, len, "could not run a shell: %s", strerror(errno));
        return false;
    }
    if (WIFSIGNALED(rc)) {
        snprintf(detail, len, "killed by signal %d", WTERMSIG(rc));
        return false;
    }
    if (!WIFEXITED(rc)) {
        snprintf(detail, len, "did not exit normally (status %d)", rc);
        return false;
    }
    int code = WEXITSTATUS(rc);
    if (code != 0) {
        snprintf(detail, len, "exit %d", code);
        return false;
    }
    return true;
}

#endif

// ---------------------------------------------------------------------------
// NVML subset - stable C ABI, resolved at runtime (no headers, no toolkit)
// ---------------------------------------------------------------------------

typedef struct nvmlDevice_st *nvmlDevice_t;

typedef struct {
    unsigned int gpu;    // percent of time the graphics/compute engines were busy
    unsigned int memory; // percent of time memory was being read or written
} nvmlUtilization_t;

// Device-wide VRAM accounting, in bytes. This is the v1 layout: newer
// drivers also export nvmlDeviceGetMemoryInfo_v2, whose struct starts with
// a version field, so binding that symbol to this struct would compile and
// then silently misread. Resolve the unsuffixed name only.
//
// v1 defines used as total - free, which folds in the driver's reserved
// block (~260 MiB on a 16 GiB card). nvidia-smi reports that block on its
// own Reserved line, so its Used figure reads that much lower than ours.
// Matching it would mean the v2 struct and its caller-set version field -
// not worth a second code path for a fixed offset that doesn't change
// whether a job fits on the card.
typedef struct {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
} nvmlMemory_t;

static const int NVML_SUCCESS = 0;
static const int NVML_TEMPERATURE_GPU = 0;

typedef int (*nvmlInit_fn)(void);
typedef int (*nvmlShutdown_fn)(void);
typedef int (*nvmlDeviceGetHandleByIndex_fn)(unsigned int, nvmlDevice_t *);
typedef int (*nvmlDeviceGetName_fn)(nvmlDevice_t, char *, unsigned int);
typedef int (*nvmlDeviceGetUtilizationRates_fn)(nvmlDevice_t, nvmlUtilization_t *);
typedef int (*nvmlDeviceGetTemperature_fn)(nvmlDevice_t, int, unsigned int *);
typedef int (*nvmlDeviceGetPowerUsage_fn)(nvmlDevice_t, unsigned int *);
typedef int (*nvmlDeviceGetMemoryInfo_fn)(nvmlDevice_t, nvmlMemory_t *);
typedef const char *(*nvmlErrorString_fn)(int);

static struct {
    nvmlInit_fn init;
    nvmlShutdown_fn shutdown;
    nvmlDeviceGetHandleByIndex_fn get_handle_by_index;
    nvmlDeviceGetName_fn get_name;
    nvmlDeviceGetUtilizationRates_fn get_utilization;
    nvmlDeviceGetTemperature_fn get_temperature;
    nvmlDeviceGetPowerUsage_fn get_power_usage;
    nvmlDeviceGetMemoryInfo_fn get_memory_info;
    nvmlErrorString_fn error_string;
} nvml;

static bool load_nvml(void) {
#ifdef _WIN32
    const char *lib_name = "nvml.dll";
    LibHandle lib = library_open(lib_name);
    if (lib == NULL) {
        // Pre-2018 drivers shipped nvml.dll outside the DLL search path.
        lib = library_open("C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
    }
#else
    const char *lib_name = "libnvidia-ml.so.1";
    LibHandle lib = library_open(lib_name);
#endif
    if (lib == NULL) {
        fprintf(stderr, "Error: could not load %s - is the NVIDIA driver installed?\n", lib_name);
        return false;
    }

    nvml.init = (nvmlInit_fn)library_symbol(lib, "nvmlInit_v2");
    nvml.shutdown = (nvmlShutdown_fn)library_symbol(lib, "nvmlShutdown");
    nvml.get_handle_by_index = (nvmlDeviceGetHandleByIndex_fn)library_symbol(lib, "nvmlDeviceGetHandleByIndex_v2");
    nvml.get_name = (nvmlDeviceGetName_fn)library_symbol(lib, "nvmlDeviceGetName");
    nvml.get_utilization = (nvmlDeviceGetUtilizationRates_fn)library_symbol(lib, "nvmlDeviceGetUtilizationRates");
    nvml.get_temperature = (nvmlDeviceGetTemperature_fn)library_symbol(lib, "nvmlDeviceGetTemperature");
    nvml.get_power_usage = (nvmlDeviceGetPowerUsage_fn)library_symbol(lib, "nvmlDeviceGetPowerUsage");
    nvml.get_memory_info = (nvmlDeviceGetMemoryInfo_fn)library_symbol(lib, "nvmlDeviceGetMemoryInfo");
    nvml.error_string = (nvmlErrorString_fn)library_symbol(lib, "nvmlErrorString");

    // Temperature, power, and memory are display/statistics extras: if the
    // driver's library lacks them, the tool still runs and shows n/a for
    // those fields. Everything else is required.
    if (nvml.init == NULL || nvml.shutdown == NULL || nvml.get_handle_by_index == NULL ||
        nvml.get_name == NULL || nvml.get_utilization == NULL || nvml.error_string == NULL) {
        fprintf(stderr, "Error: %s is missing expected NVML entry points.\n", lib_name);
        return false;
    }
    return true;
}

// One GPU reading. Utilization is the signal the state machine needs;
// temperature, power, and memory are best-effort extras whose _ok flags say
// whether the value is real (entry point present and the read succeeded) or
// must be shown as n/a and kept out of the run statistics.
struct GpuSample {
    nvmlUtilization_t util;
    unsigned int temp_c;
    unsigned int power_mw;
    nvmlMemory_t mem;
    bool temp_ok;
    bool power_ok;
    bool mem_ok;
};

// Read one GPU sample. The utilization NVML return code is passed through;
// a non-success rc means the whole sample is unusable.
static int read_gpu_sample(nvmlDevice_t device, GpuSample *s) {
    memset(s, 0, sizeof(*s));
    int rc = nvml.get_utilization(device, &s->util);
    if (rc != NVML_SUCCESS) {
        return rc;
    }
    s->temp_ok = (nvml.get_temperature != NULL &&
                  nvml.get_temperature(device, NVML_TEMPERATURE_GPU, &s->temp_c) == NVML_SUCCESS);
    s->power_ok = (nvml.get_power_usage != NULL &&
                   nvml.get_power_usage(device, &s->power_mw) == NVML_SUCCESS);
    s->mem_ok = (nvml.get_memory_info != NULL &&
                 nvml.get_memory_info(device, &s->mem) == NVML_SUCCESS);
    return NVML_SUCCESS;
}

// NVML reports memory in bytes. Displays use GiB; the run statistics keep
// MiB, because minmax_update() takes an unsigned int and a byte count on a
// 16 GiB card does not fit one. Deriving the GiB constant from the other two
// keeps the whole ladder to a single definition.
static const unsigned long long BYTES_PER_MIB = 1024 * 1024;
static const double MIB_PER_GIB = 1024.0;
static const double BYTES_PER_GIB = BYTES_PER_MIB * MIB_PER_GIB;

// Integral, so format_duration() can take its remainders from these too.
static const unsigned long SECS_PER_MINUTE = 60;
static const unsigned long SECS_PER_HOUR = 3600;

// NVML reports power in milliwatts. Displays use watts and the summary's
// energy figure uses watt-hours, so that conversion is derived from the two
// it is made of rather than written out as 3.6e6.
static const double MW_PER_W = 1000.0;
static const double MW_SECS_PER_WH = MW_PER_W * SECS_PER_HOUR;

// Render the temperature, power, and memory display fields at fixed widths
// (so the ticker columns stay put), substituting a width-matched "n/a" when
// the reading is unavailable.
static void format_temp_field(char *buf, size_t len, const GpuSample *s) {
    if (s->temp_ok) {
        snprintf(buf, len, "%3u C", s->temp_c);
    } else {
        snprintf(buf, len, "  n/a");
    }
}

static void format_power_field(char *buf, size_t len, const GpuSample *s) {
    if (s->power_ok) {
        snprintf(buf, len, "%6.1f W", s->power_mw / MW_PER_W);
    } else {
        snprintf(buf, len, "     n/a");
    }
}

// Device-wide VRAM in use - the compositor and any other process on the
// card count towards it, not just the job being watched.
static void format_mem_field(char *buf, size_t len, const GpuSample *s) {
    if (s->mem_ok) {
        snprintf(buf, len, "%5.1f GiB", s->mem.used / BYTES_PER_GIB);
    } else {
        snprintf(buf, len, "      n/a");
    }
}

// The optional sensors as one "mem | temp | power" run. Both display paths
// print exactly this, so a fourth sensor is one call and one specifier here
// rather than an edit to each of their format strings. Every field is padded
// to its widest rendering, so the run is a constant width and TICKER_WIDTH
// keeps holding.
static void format_sensor_fields(char *buf, size_t len, const GpuSample *s) {
    char mem[SENSOR_BUF_LEN];
    char temp[SENSOR_BUF_LEN];
    char power[SENSOR_BUF_LEN];
    format_mem_field(mem, sizeof(mem), s);
    format_temp_field(temp, sizeof(temp), s);
    format_power_field(power, sizeof(power), s);
    snprintf(buf, len, "%s | %s | %s", mem, temp, power);
}

// ---------------------------------------------------------------------------
// Detection state machine
// ---------------------------------------------------------------------------

enum Event {
    EVENT_NONE,
    EVENT_BUSY_START,
    EVENT_WORK_DONE
};

struct StateMachine {
    bool busy;
    unsigned int high_count;         // consecutive samples at/above threshold (while idle)
    unsigned int quiet_count;        // consecutive samples below threshold (while busy)
    unsigned long busy_samples;      // samples spent in the current episode, for duration reporting
    unsigned long last_work_samples; // work samples of the last finished episode, captured at WORK_DONE
};

// Feed one utilization sample; returns the event this sample triggered.
// Pure function of (state, sample, config) so it can be driven by the
// synthetic trace in selftest_detection() as well as by live NVML data.
static Event state_machine_update(StateMachine *sm, unsigned int util_pct, const Config *cfg) {
    if (!sm->busy) {
        if (util_pct >= cfg->threshold_pct) {
            sm->high_count++;
            if (sm->high_count * cfg->interval_secs >= cfg->busy_secs) {
                sm->busy = true;
                sm->quiet_count = 0;
                sm->busy_samples = sm->high_count;
                // Zeroed only after busy_samples has taken its value. The
                // counter is unread while busy, so this is symmetry with the
                // quiet_count reset above rather than a correction.
                sm->high_count = 0;
                return EVENT_BUSY_START;
            }
        } else {
            sm->high_count = 0;
        }
        return EVENT_NONE;
    }

    sm->busy_samples++;
    if (util_pct < cfg->threshold_pct) {
        sm->quiet_count++;
        if (sm->quiet_count * cfg->interval_secs >= cfg->idle_secs) {
            sm->busy = false;
            sm->high_count = 0;
            // Actual work = episode samples minus the trailing quiet window
            // that ended it. Captured here so callers can read a stable
            // value instead of depending on leftover counters.
            sm->last_work_samples = sm->busy_samples - sm->quiet_count;
            return EVENT_WORK_DONE;
        }
    } else {
        sm->quiet_count = 0;
    }
    return EVENT_NONE;
}

// Abandon the run of consecutive samples currently being counted, without
// leaving or entering an episode. Both counters mean "consecutive samples",
// and the caller turns them into elapsed time by multiplying by the poll
// interval - a premise a gap in the readings breaks. Callers use this when a
// sample could not be taken, so a window can only ever be delayed by an
// outage, never completed across one.
static void state_machine_break_streak(StateMachine *sm) {
    sm->high_count = 0;
    sm->quiet_count = 0;
}

// Seconds of actual work in the most recently finished episode.
static unsigned long episode_work_seconds(const StateMachine *sm, const Config *cfg) {
    return sm->last_work_samples * cfg->interval_secs;
}

// ---------------------------------------------------------------------------
// Run statistics - accumulated each poll, printed as a summary on exit
// ---------------------------------------------------------------------------

struct RunStats {
    time_t start_time;
    unsigned long util_samples;    // successful utilization reads
    unsigned long failed_samples;  // utilization read failures
    unsigned int util_min;
    unsigned int util_max;
    unsigned long long util_sum;
    unsigned long temp_samples;    // samples with a valid temperature
    unsigned int temp_min;
    unsigned int temp_max;
    unsigned long long temp_sum;
    unsigned long power_samples;   // samples with a valid power reading
    unsigned int power_min_mw;
    unsigned int power_max_mw;
    unsigned long long power_sum_mw;
    unsigned long mem_samples;     // samples with a valid memory reading
    unsigned int mem_min_mib;      // MiB, not bytes: 4 GiB already overflows unsigned int
    unsigned int mem_max_mib;
    unsigned long long mem_sum_mib;
    unsigned long episodes;        // completed busy episodes
    unsigned long work_secs_total; // actual work seconds across completed episodes
};

// Format a duration as "1h 23m 45s", omitting leading zero units.
static void format_duration(char *buf, size_t len, unsigned long secs) {
    unsigned long h = secs / SECS_PER_HOUR;
    unsigned long m = (secs % SECS_PER_HOUR) / SECS_PER_MINUTE;
    unsigned long s = secs % SECS_PER_MINUTE;
    if (h > 0) {
        snprintf(buf, len, "%luh %lum %lus", h, m, s);
    } else if (m > 0) {
        snprintf(buf, len, "%lum %lus", m, s);
    } else {
        snprintf(buf, len, "%lus", s);
    }
}

// Fold one value into a min/max/sum triple; count is how many values the
// triple has already seen (0 means this value initializes min and max).
static void minmax_update(unsigned long count, unsigned int value, unsigned int *min_out, unsigned int *max_out, unsigned long long *sum_out) {
    if (count == 0 || value < *min_out) {
        *min_out = value;
    }
    if (count == 0 || value > *max_out) {
        *max_out = value;
    }
    *sum_out += value;
}

static void stats_update(RunStats *st, const GpuSample *s) {
    minmax_update(st->util_samples, s->util.gpu, &st->util_min, &st->util_max, &st->util_sum);
    st->util_samples++;
    if (s->temp_ok) {
        minmax_update(st->temp_samples, s->temp_c, &st->temp_min, &st->temp_max, &st->temp_sum);
        st->temp_samples++;
    }
    if (s->power_ok) {
        minmax_update(st->power_samples, s->power_mw, &st->power_min_mw, &st->power_max_mw, &st->power_sum_mw);
        st->power_samples++;
    }
    if (s->mem_ok) {
        unsigned int used_mib = (unsigned int)(s->mem.used / BYTES_PER_MIB);
        minmax_update(st->mem_samples, used_mib, &st->mem_min_mib, &st->mem_max_mib, &st->mem_sum_mib);
        st->mem_samples++;
    }
}

// The three VRAM figures the summary prints, in GiB. Split out of
// print_run_summary() so --selftest can check the byte -> MiB -> GiB ladder,
// which it cannot do through a printf. Requires at least one memory sample:
// the average divides by the count.
struct MemSummary {
    double min_gib;
    double avg_gib;
    double max_gib;
};

static MemSummary mem_summary_gib(const RunStats *st) {
    MemSummary m;
    m.min_gib = st->mem_min_mib / MIB_PER_GIB;
    m.avg_gib = (double)st->mem_sum_mib / st->mem_samples / MIB_PER_GIB;
    m.max_gib = st->mem_max_mib / MIB_PER_GIB;
    return m;
}

// The same split for the power block, whose four figures carry three unit
// conversions between them. Requires at least one power sample.
struct PowerSummary {
    double min_w;
    double avg_w;
    double max_w;
    double energy_wh;
};

static PowerSummary power_summary(const RunStats *st, unsigned int interval_secs) {
    PowerSummary p;
    p.min_w = st->power_min_mw / MW_PER_W;
    p.avg_w = (double)st->power_sum_mw / st->power_samples / MW_PER_W;
    p.max_w = st->power_max_mw / MW_PER_W;
    // Rectangle-rule integral: every sample contributes its power for one
    // poll interval, so the total is power_sum x interval. Derived here
    // rather than accumulated, which is why it cannot drift from avg_w.
    p.energy_wh = (double)st->power_sum_mw * interval_secs / MW_SECS_PER_WH;
    return p;
}

// Print the end-of-run summary. Memory/power/temperature lines show n/a when
// no valid reading was collected during the whole run. in_progress_work_secs
// is the unfinished episode's work time at exit (0 = none in progress).
static void print_run_summary(const RunStats *st, unsigned int interval_secs, unsigned long in_progress_work_secs) {
    if (st->util_samples == 0) {
        double dry = difftime(time(NULL), st->start_time);
        char dry_buf[DURATION_BUF_LEN];
        format_duration(dry_buf, sizeof(dry_buf), dry > 0 ? (unsigned long)dry : 0);
        printf("Run summary: no samples collected in %s (%lu read failures).\n",
               dry_buf, st->failed_samples);
        return;
    }

    double elapsed = difftime(time(NULL), st->start_time);
    char dur_buf[DURATION_BUF_LEN];
    char busy_buf[DURATION_BUF_LEN];
    format_duration(dur_buf, sizeof(dur_buf), elapsed > 0 ? (unsigned long)elapsed : 0);
    format_duration(busy_buf, sizeof(busy_buf), st->work_secs_total);

    printf("\nRun summary\n");
    printf("  Duration:     %s (%lu samples", dur_buf, st->util_samples);
    if (st->failed_samples > 0) {
        printf(", %lu read failures", st->failed_samples);
    }
    printf(")\n");
    printf("  Utilization:  min %u%% | avg %.1f%% | max %u%%\n",
           st->util_min, (double)st->util_sum / st->util_samples, st->util_max);
    if (st->mem_samples > 0) {
        MemSummary mem = mem_summary_gib(st);
        printf("  Memory:       min %.1f GiB | avg %.1f GiB | max %.1f GiB\n",
               mem.min_gib, mem.avg_gib, mem.max_gib);
    } else {
        printf("  Memory:       n/a\n");
    }
    if (st->power_samples > 0) {
        PowerSummary power = power_summary(st, interval_secs);
        printf("  Power:        min %.1f W | avg %.1f W | max %.1f W\n",
               power.min_w, power.avg_w, power.max_w);
        printf("  Energy:       %.1f Wh\n", power.energy_wh);
    } else {
        printf("  Power:        n/a\n");
        printf("  Energy:       n/a\n");
    }
    if (st->temp_samples > 0) {
        printf("  Temperature:  min %u C | avg %.1f C | max %u C\n",
               st->temp_min, (double)st->temp_sum / st->temp_samples, st->temp_max);
    } else {
        printf("  Temperature:  n/a\n");
    }
    if (in_progress_work_secs > 0) {
        char prog_buf[DURATION_BUF_LEN];
        format_duration(prog_buf, sizeof(prog_buf), in_progress_work_secs);
        printf("  Episodes:     %lu completed (1 in progress: %s) | busy %s total\n",
               st->episodes, prog_buf, busy_buf);
    } else {
        printf("  Episodes:     %lu completed | busy %s total\n",
               st->episodes, busy_buf);
    }
}

// ---------------------------------------------------------------------------
// CLI and config file
// ---------------------------------------------------------------------------

// The identity line shared by --version and the monitor-mode banner, so
// the two cannot drift if the format ever gains a prefix or build suffix.
static void print_version(void) {
    printf("%s %s\n", PROGRAM_NAME, VERSION);
}

static void print_usage(FILE *out, const char *prog) {
    fprintf(out,
            "Usage: %s [options]\n"
            "\n"
            "Beeps when a burst of GPU work (model load, inference, render) finishes.\n"
            "\n"
            "Options:\n",
            prog);
    // Settings lines come from the SETTINGS table so the help can't drift
    // from the names and ranges the parsers actually enforce.
    for (size_t i = 0; i < NUM_SETTINGS; i++) {
        const SettingDesc *desc = &SETTINGS[i];
        char flag[32];
        snprintf(flag, sizeof(flag), "--%s N", desc->name);
        fprintf(out, "  %-15s %s (default %u, range %u-%u)\n",
                flag, desc->help, DEFAULT_CONFIG.*(desc->field), desc->min, desc->max);
    }
    char exec_flag[32];
    snprintf(exec_flag, sizeof(exec_flag), "--%s CMD", EXEC_SETTING_NAME);
    fprintf(out, "  %-15s run CMD when work completes (the beep still fires)\n", exec_flag);
    fprintf(out,
            "  --config FILE   load settings from FILE (error if missing)\n"
            "  --once          print one reading and exit\n"
            "  --beep          play the notification beep and exit\n"
            "  --selftest      check detection, argument parsing, and statistics, then exit\n"
            "  -h, --help      show this help\n"
            "  --version       show the version and exit\n"
            "\n"
            "Without --config, settings load from %s next to the executable,\n"
            "else from the user config dir (~/.config on Linux, %%APPDATA%% on\n"
            "Windows). File format: one key=value per line, keys named like the\n"
            "long options; CLI flags override file values.\n",
            CONFIG_FILE_NAME);
}

// Parse a whole decimal string, enforcing [min, max].
//
// The digits are walked here rather than handed to strtoul because glibc
// 2.38 redirects strtoul to __isoc23_strtoul, pinning the Linux binary to
// that glibc for a C23 feature base-10 parsing never uses. The same trap
// sits under strtol and the scanf family, so sscanf is no way around it
// (the glibc-floor gotcha in CLAUDE.md has the mechanism).
//
// Accepting digits and nothing else also rules out the leading whitespace
// and sign forms strtoul tolerates: a negated value can wrap back into
// range where unsigned long is 32-bit, as on the Windows target.
static bool parse_uint(const char *text, unsigned int min, unsigned int max, unsigned int *out) {
    if (text[0] == '\0') {
        return false;
    }
    unsigned long long value = 0;
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        value = value * 10 + (*p - '0');
        // Bailing out at the first digit past max keeps the accumulator
        // well inside 64 bits however long the input string is.
        if (value > max) {
            return false;
        }
    }
    if (value < min) {
        return false;
    }
    *out = (unsigned int)value;
    return true;
}

// Whether a value is usable as the exec command. Shared by the CLI and the
// config file so both enforce one rule, and pure so --selftest can pin the
// boundary: a command silently truncated to fit Config::exec_cmd would run
// something other than what was written.
static bool exec_cmd_ok(const char *value) {
    return value[0] != '\0' && strlen(value) < EXEC_CMD_BUF_LEN;
}

// Look up a SETTINGS entry by name ("threshold"), or NULL if unknown.
static const SettingDesc *find_setting(const char *name) {
    for (size_t i = 0; i < NUM_SETTINGS; i++) {
        if (strcmp(SETTINGS[i].name, name) == 0) {
            return &SETTINGS[i];
        }
    }
    return NULL;
}

enum RunMode {
    MODE_MONITOR,
    MODE_ONCE,
    MODE_BEEP,
    MODE_SELFTEST,
    MODE_HELP,
    MODE_VERSION
};

// Everything the CLI said, collected before anything runs, so that bad
// arguments are rejected up front no matter which mode they accompany.
struct CliArgs {
    RunMode mode;
    const char *config_path;           // --config value, or NULL for the default lookup
    const char *exec_cmd;              // --exec value, or NULL if not given
    unsigned int values[NUM_SETTINGS]; // flag values; valid where set[] is true
    bool set[NUM_SETTINGS];            // both arrays indexed like SETTINGS
};

// Record a mode flag on args; the modes are mutually exclusive.
static bool set_mode(CliArgs *args, const char **seen_flag, RunMode mode, const char *flag) {
    if (*seen_flag != NULL && args->mode != mode) {
        fprintf(stderr, "Error: '%s' conflicts with '%s'\n", flag, *seen_flag);
        return false;
    }
    args->mode = mode;
    *seen_flag = flag;
    return true;
}

// Fill *args from argv. Prints its own message and returns false on any
// bad argument.
static bool parse_cli(int argc, char **argv, CliArgs *args) {
    args->mode = MODE_MONITOR;
    args->config_path = NULL;
    args->exec_cmd = NULL;
    memset(args->values, 0, sizeof(args->values));
    memset(args->set, 0, sizeof(args->set));
    bool want_help = false;
    bool want_version = false;
    const char *mode_flag = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            want_help = true;
        } else if (strcmp(argv[i], "--version") == 0) {
            want_version = true;
        } else if (strcmp(argv[i], "--selftest") == 0) {
            if (!set_mode(args, &mode_flag, MODE_SELFTEST, argv[i])) {
                return false;
            }
        } else if (strcmp(argv[i], "--beep") == 0) {
            if (!set_mode(args, &mode_flag, MODE_BEEP, argv[i])) {
                return false;
            }
        } else if (strcmp(argv[i], "--once") == 0) {
            if (!set_mode(args, &mode_flag, MODE_ONCE, argv[i])) {
                return false;
            }
        } else if (strncmp(argv[i], "--", 2) == 0 && strcmp(argv[i] + 2, EXEC_SETTING_NAME) == 0) {
            const char *flag = argv[i];
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: %s needs a value\n", flag);
                return false;
            }
            i += 1;
            if (!exec_cmd_ok(argv[i])) {
                fprintf(stderr, "Error: invalid value for %s: expected 1-%zu characters\n",
                        flag, EXEC_CMD_BUF_LEN - 1);
                return false;
            }
            args->exec_cmd = argv[i];
        } else if (strcmp(argv[i], "--config") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --config needs a value\n");
                return false;
            }
            i += 1;
            args->config_path = argv[i];
        } else {
            // Settings flag: "--<name> N" where <name> is a SETTINGS key.
            const SettingDesc *desc = NULL;
            if (strncmp(argv[i], "--", 2) == 0) {
                desc = find_setting(argv[i] + 2);
            }
            if (desc == NULL) {
                fprintf(stderr, "Error: unknown option '%s'\n", argv[i]);
                print_usage(stderr, argv[0]);
                return false;
            }
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: %s needs a value\n", argv[i]);
                return false;
            }
            const char *text = argv[i + 1];
            unsigned int value = 0;
            if (!parse_uint(text, desc->min, desc->max, &value)) {
                fprintf(stderr, "Error: invalid value for %s: '%s' (range %u-%u)\n",
                        argv[i], text, desc->min, desc->max);
                return false;
            }
            args->values[desc - SETTINGS] = value;
            args->set[desc - SETTINGS] = true;
            i += 1;
        }
    }

    // --help and --version only print and exit, so they override any other
    // mode flag rather than conflicting with it; --help wins over --version.
    if (want_help) {
        args->mode = MODE_HELP;
    } else if (want_version) {
        args->mode = MODE_VERSION;
    }
    return true;
}

// Trim leading/trailing whitespace in place; returns the first non-space
// character of the result.
static char *trim(char *s) {
    while (isspace((unsigned char)*s)) {
        s++;
    }
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) {
        end--;
    }
    *end = '\0';
    return s;
}

// Parse one config file line ("key = value", '#' comments, blank lines)
// into *cfg. Prints a message naming the offending line and returns false
// on any error - a typo must not silently fall back to defaults.
static bool parse_config_line(const char *path, int line_no, char *line, Config *cfg) {
    // Whether a comment was stripped has to be remembered, because the key is
    // not known yet: for every numeric key the removed text really is a
    // comment, but for exec it is part of a shell command.
    bool stripped_comment = false;
    char *hash = strchr(line, '#');
    if (hash != NULL) {
        *hash = '\0';
        stripped_comment = true;
    }
    char *text = trim(line);
    if (*text == '\0') {
        return true;
    }
    char *eq = strchr(text, '=');
    if (eq == NULL) {
        fprintf(stderr, "Error: %s line %d: expected key=value\n", path, line_no);
        return false;
    }
    *eq = '\0';
    const char *key = trim(text);
    const char *value = trim(eq + 1);
    // The exec command is a string, so it is not in SETTINGS[] and needs its
    // own branch.
    if (strcmp(key, EXEC_SETTING_NAME) == 0) {
        // A '#' anywhere on the line has already ended it, so what survives is
        // a shortened command. Running that would defeat the same rule the
        // length check enforces - a truncated command is a different command -
        // so it is refused here rather than silently obeyed. Trailing comments
        // are refused too: nothing can tell one from a '#' inside the command.
        if (stripped_comment) {
            fprintf(stderr, "Error: %s line %d: '#' starts a comment, so it cannot appear on an '%s' line; pass the command with --%s instead\n",
                    path, line_no, key, key);
            return false;
        }
        if (!exec_cmd_ok(value)) {
            fprintf(stderr, "Error: %s line %d: invalid value for '%s': expected 1-%zu characters\n",
                    path, line_no, key, EXEC_CMD_BUF_LEN - 1);
            return false;
        }
        snprintf(cfg->exec_cmd, sizeof(cfg->exec_cmd), "%s", value);
        return true;
    }
    const SettingDesc *desc = find_setting(key);
    if (desc == NULL) {
        fprintf(stderr, "Error: %s line %d: unknown key '%s'\n", path, line_no, key);
        return false;
    }
    unsigned int parsed = 0;
    if (!parse_uint(value, desc->min, desc->max, &parsed)) {
        fprintf(stderr, "Error: %s line %d: invalid value for '%s': '%s' (range %u-%u)\n",
                path, line_no, key, value, desc->min, desc->max);
        return false;
    }
    cfg->*(desc->field) = parsed;
    return true;
}

// Result of trying to load one config file path.
enum ConfigLoadResult {
    CONFIG_LOADED,    // opened and parsed cleanly
    CONFIG_NOT_FOUND, // no file at this path
    CONFIG_INVALID    // exists but unreadable or had errors (already reported)
};

// Apply the settings from one config file onto *cfg.
static ConfigLoadResult load_config_file(const char *path, Config *cfg) {
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        // Only a genuinely absent file counts as not-found; an existing
        // file we cannot open must not silently fall back to a
        // lower-precedence config.
        if (errno == ENOENT || errno == ENOTDIR) {
            return CONFIG_NOT_FOUND;
        }
        fprintf(stderr, "Error: cannot read config file '%s': %s\n", path, strerror(errno));
        return CONFIG_INVALID;
    }
    char line[CONFIG_LINE_BUF_LEN];
    int line_no = 0;
    bool ok = true;
    while (ok && fgets(line, sizeof(line), f) != NULL) {
        line_no++;
        // A chunk without a newline that isn't the final line means fgets
        // split a longer physical line; parsing the fragments would reject
        // a valid file with a wrong line number.
        //
        // The limit reported is two less than the buffer, not one: fgets
        // needs room for the newline as well as the terminator, so a line of
        // sizeof(line) - 1 characters already comes back split.
        if (strchr(line, '\n') == NULL && !feof(f)) {
            fprintf(stderr, "Error: %s line %d: line too long (max %zu characters)\n",
                    path, line_no, sizeof(line) - 2);
            ok = false;
            break;
        }
        ok = parse_config_line(path, line_no, line, cfg);
    }
    // A read failure ends the fgets loop just like EOF does; without this
    // check a directory or a failing disk would count as a clean load.
    if (ok && ferror(f)) {
        fprintf(stderr, "Error: %s: read failed: %s\n", path, strerror(errno));
        ok = false;
    }
    fclose(f);
    return ok ? CONFIG_LOADED : CONFIG_INVALID;
}

// Find and apply the config file onto *cfg. An explicit --config path
// must load; without one, the search tries gpudone.conf next to the
// executable and then in the user config dir, skipping missing files.
// On success *loaded holds the applied path ("" if none was found).
// Returns false on a fatal config error (already reported).
static bool apply_config(const char *cli_path, Config *cfg, char *loaded, size_t len) {
    if (cli_path != NULL) {
        ConfigLoadResult result = load_config_file(cli_path, cfg);
        if (result == CONFIG_NOT_FOUND) {
            fprintf(stderr, "Error: cannot open config file '%s'\n", cli_path);
        }
        if (result != CONFIG_LOADED) {
            return false;
        }
        snprintf(loaded, len, "%s", cli_path);
        return true;
    }

    // Search locations in precedence order. Each entry is a pointer to
    // one of the platform shims, which fill in a directory with its
    // trailing separator.
    bool (*const candidate_dirs[])(char *, size_t) = {executable_dir, user_config_dir};
    for (size_t i = 0; i < sizeof(candidate_dirs) / sizeof(candidate_dirs[0]); i++) {
        if (!candidate_dirs[i](loaded, len)) {
            continue;
        }
        size_t used = strlen(loaded);
        // Checked before the append rather than after: a truncated path would
        // be probed, come back ENOENT, and count as "no config here" - the one
        // silent fallback in a loader that is otherwise strict about never
        // guessing. Reported and skipped rather than fatal, since the user of
        // a deeply nested home directory never asked for a config file here.
        if (used + strlen(CONFIG_FILE_NAME) >= len) {
            fprintf(stderr, "Warning: config search directory too long, skipping: %s\n", loaded);
            continue;
        }
        snprintf(loaded + used, len - used, "%s", CONFIG_FILE_NAME);
        ConfigLoadResult result = load_config_file(loaded, cfg);
        if (result == CONFIG_INVALID) {
            return false;
        }
        if (result == CONFIG_LOADED) {
            return true;
        }
    }
    loaded[0] = '\0';
    return true;
}

// ---------------------------------------------------------------------------
// Self-test - checks the five pieces that are pure logic, so --selftest
// needs neither a GPU nor a config file. Sits after the CLI section because
// it exercises parse_uint().
// ---------------------------------------------------------------------------

// Drive the state machine with a trace shaped like a real job (idle, a short
// blip, model load + spiky inference, then quiet) and check that exactly one
// busy episode is detected at the expected samples.
static bool selftest_detection(void) {
    const Config cfg = {50, 3, 5, 1, 0, ""};
    const unsigned int trace[] = {
        0, 0, 5, 0,                          // idle desktop noise
        100, 100, 0,                         // 2-sample blip: below busy_secs, must NOT trigger
        0, 0,
        100, 100, 100,                       // sustained load -> BUSY_START at sample 11
        0, 0, 100, 0, 0, 0, 90,              // spiky work: quiet runs of 2 and 3, both < idle_secs
        0, 0, 0, 0, 0,                       // real quiet -> WORK_DONE at sample 23
        0, 0, 0                              // stays idle, no further events
    };
    const int expect_busy_at = 11;
    const int expect_done_at = 23;
    const unsigned long expect_work_secs = 10; // samples 9..18 inclusive

    StateMachine sm = {};
    int busy_at = -1;
    int done_at = -1;
    unsigned long work_secs = 0;
    int events = 0;

    for (int i = 0; i < (int)(sizeof(trace) / sizeof(trace[0])); i++) {
        Event ev = state_machine_update(&sm, trace[i], &cfg);
        if (ev == EVENT_BUSY_START) {
            busy_at = i;
            events++;
        } else if (ev == EVENT_WORK_DONE) {
            done_at = i;
            work_secs = episode_work_seconds(&sm, &cfg);
            events++;
        }
    }

    bool pass = (events == 2 && busy_at == expect_busy_at && done_at == expect_done_at && work_secs == expect_work_secs);
    printf("selftest: events=%d busy_at=%d done_at=%d work_secs=%lu -> %s\n",
           events, busy_at, done_at, work_secs, pass ? "PASS" : "FAIL");
    return pass;
}

// Inputs are stored inline rather than as pointers: a pointer per entry
// needs a relocation per entry, which moves the table out of .rodata and
// costs a whole page of the binary. A longer literal than this is
// a compile error, so the bound needs no runtime check.
static const size_t PARSE_CASE_TEXT_LEN = 24;

struct ParseCase {
    char text[PARSE_CASE_TEXT_LEN];
    unsigned int min;
    unsigned int max;
    bool expect_ok;
    unsigned int expect_value; // only checked when expect_ok
};

// parse_uint() does its own digit arithmetic instead of calling libc, so the
// boundaries it has to get right are pinned here rather than left to whoever
// next mistypes a flag value.
static bool selftest_parse_uint(void) {
    static const ParseCase CASES[] = {
        {"5", 1, 100, true, 5},
        {"0005", 1, 100, true, 5},    // leading zeros are still a plain decimal
        {"1", 1, 100, true, 1},       // at min
        {"100", 1, 100, true, 100},   // at max
        {"0", 0, 63, true, 0},        // gpu-index counts from zero
        {"", 0, 63, false, 0},        // min 0, so only the empty-string guard rejects this
        {"0", 1, 100, false, 0},      // below min
        {"101", 1, 100, false, 0},    // above max
        {"5x", 1, 100, false, 0},
        {"x5", 1, 100, false, 0},
        {" 5", 1, 100, false, 0},     // strtoul would have skipped the space
        {"5 ", 1, 100, false, 0},
        {"+5", 1, 100, false, 0},
        {"-1", 1, 100, false, 0},     // wraps into range if a signed parse negates it
        {"3600", 1, 3600, true, 3600},
        {"99999999999999999999", 1, 3600, false, 0},   // must not overflow the accumulator
        {"4294967295", 1, 4294967295u, true, 4294967295u},
        {"4294967296", 1, 4294967295u, false, 0},      // one past 32-bit unsigned
    };
    const size_t num_cases = sizeof(CASES) / sizeof(CASES[0]);
    size_t failures = 0;

    for (size_t i = 0; i < num_cases; i++) {
        const ParseCase *c = &CASES[i];
        unsigned int value = 0;
        bool ok = parse_uint(c->text, c->min, c->max, &value);
        if (ok != c->expect_ok || (ok && value != c->expect_value)) {
            printf("selftest: parse_uint(\"%s\", %u, %u) -> ok=%d value=%u, expected ok=%d value=%u\n",
                   c->text, c->min, c->max, (int)ok, value, (int)c->expect_ok, c->expect_value);
            failures++;
        }
    }

    printf("selftest: parse_uint %zu/%zu cases -> %s\n",
           num_cases - failures, num_cases, failures == 0 ? "PASS" : "FAIL");
    return failures == 0;
}

// exec_cmd_ok() is all that stands between an over-long --exec value and a
// shell command truncated to fit Config::exec_cmd - which would run something
// other than what was typed - so its boundary is pinned rather than left to
// whoever next writes a very long command. No case table like ParseCase: the
// two interesting inputs are buffer-length strings no literal could hold, and
// four checks read better composed than tabulated.
static bool selftest_exec_cmd(void) {
    char longest[EXEC_CMD_BUF_LEN]; // EXEC_CMD_BUF_LEN - 1 characters: fits with its terminator
    memset(longest, 'x', sizeof(longest) - 1);
    longest[sizeof(longest) - 1] = '\0';
    char too_long[EXEC_CMD_BUF_LEN + 1]; // one character more: must be rejected, not shortened
    memset(too_long, 'x', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = '\0';

    bool empty_ok = exec_cmd_ok("");
    bool ordinary_ok = exec_cmd_ok("notify-send done");
    bool longest_ok = exec_cmd_ok(longest);
    bool too_long_ok = exec_cmd_ok(too_long);

    bool pass = (!empty_ok && ordinary_ok && longest_ok && !too_long_ok);
    // Every result is printed, not just the verdict, so a failure names itself.
    printf("selftest: exec_cmd empty=%d ordinary=%d longest(%zu)=%d too_long(%zu)=%d -> %s\n",
           (int)empty_ok, (int)ordinary_ok, strlen(longest), (int)longest_ok,
           strlen(too_long), (int)too_long_ok, pass ? "PASS" : "FAIL");
    return pass;
}

// The memory figures below are power-of-two fractions, exact in a double, so
// exact equality would pass for those; the power figures (26.4, 100.50025,
// 0.2233338888888889) are not, so a tolerance is required rather than merely
// defensive. It also keeps every check on the value rather than on the bit
// pattern a rearranged formula produces.
static bool near_equal(double a, double b) {
    double diff = a - b;
    return diff < 1e-9 && diff > -1e-9;
}

// Check the byte -> MiB -> GiB ladder: the truncating divide and the cast in
// stats_update(), the min/max/sum accumulation, and the GiB conversion the
// run summary prints. An unavailable reading must leave every figure alone.
static bool selftest_mem_stats(void) {
    // Bytes go in, so the whole conversion ladder is under test rather than
    // just its top step.
    static const unsigned long long USED_BYTES[] = {
        17179869184ULL, // 16 GiB, a byte count that does not fit unsigned int
        2097151ULL,     // one byte short of 2 MiB: truncates to 1, rounding would give 2
        1073741824ULL,  // 1 GiB
        6711934976ULL,  // 6401 MiB, leaving the total indivisible by the sample count
    };
    const unsigned long expect_samples = 4;
    // Deliberately not zero: a smallest sample of 0 MiB would convert to
    // 0 GiB whatever constant the conversion used, hiding a wrong one.
    const unsigned int expect_min_mib = 1;
    const unsigned int expect_max_mib = 16384;
    const unsigned long long expect_sum_mib = 23810;
    const double expect_min_gib = 0.0009765625; // 1 / 1024
    // 23810 MiB / 4 samples / 1024. The odd total is what makes this figure
    // worth checking: were the average to divide in integers, a total that
    // happened to divide evenly would hide it.
    const double expect_avg_gib = 5.81298828125;
    const double expect_max_gib = 16.0;

    RunStats st = {};
    for (size_t i = 0; i < sizeof(USED_BYTES) / sizeof(USED_BYTES[0]); i++) {
        GpuSample s = {};
        s.mem.used = USED_BYTES[i];
        s.mem_ok = true;
        stats_update(&st, &s);
    }
    // An unavailable reading must leave every figure alone: were mem_ok
    // ignored, this one would move all four of them.
    GpuSample unavailable = {};
    unavailable.mem.used = 34359738368ULL; // 32 GiB, but mem_ok stays false
    stats_update(&st, &unavailable);

    MemSummary mem = mem_summary_gib(&st);

    bool pass = (st.mem_samples == expect_samples &&
                 st.mem_min_mib == expect_min_mib &&
                 st.mem_max_mib == expect_max_mib &&
                 st.mem_sum_mib == expect_sum_mib &&
                 near_equal(mem.min_gib, expect_min_gib) &&
                 near_equal(mem.avg_gib, expect_avg_gib) &&
                 near_equal(mem.max_gib, expect_max_gib));
    printf("selftest: mem samples=%lu min=%u max=%u sum=%llu MiB | %.4f / %.4f / %.4f GiB -> %s\n",
           st.mem_samples, st.mem_min_mib, st.mem_max_mib, st.mem_sum_mib,
           mem.min_gib, mem.avg_gib, mem.max_gib, pass ? "PASS" : "FAIL");
    return pass;
}

// Check the milliwatt -> watt -> watt-hour ladder: the min/avg/max
// conversions and the energy integral, which is the one figure that also
// depends on the poll interval. An unavailable reading must leave every
// figure alone.
static bool selftest_power_stats(void) {
    static const unsigned int POWER_MW[] = {
        26400u,  // idle draw, and the smallest: deliberately not zero, so a
                 //   wrong constant in the minimum cannot convert to 0 either way
        214300u, // under load
        100000u, // 100 W exactly
        61301u,  // leaves the milliwatt total indivisible by the sample count
    };
    // Not 1: an energy figure that ignored the interval would still match.
    const unsigned int interval_secs = 2;
    const unsigned long expect_samples = 4;
    const unsigned long long expect_sum_mw = 402001;
    const double expect_min_w = 26.4;
    const double expect_avg_w = 100.50025;      // 402001 mW / 4 samples / 1000
    const double expect_max_w = 214.3;
    const double expect_energy_wh = 0.2233338888888889; // 402001 mW x 2 s / 3.6e6

    RunStats st = {};
    for (size_t i = 0; i < sizeof(POWER_MW) / sizeof(POWER_MW[0]); i++) {
        GpuSample s = {};
        s.power_mw = POWER_MW[i];
        s.power_ok = true;
        stats_update(&st, &s);
    }
    GpuSample unavailable = {};
    unavailable.power_mw = 999000u; // 999 W, but power_ok stays false
    stats_update(&st, &unavailable);

    PowerSummary power = power_summary(&st, interval_secs);

    bool pass = (st.power_samples == expect_samples &&
                 st.power_sum_mw == expect_sum_mw &&
                 near_equal(power.min_w, expect_min_w) &&
                 near_equal(power.avg_w, expect_avg_w) &&
                 near_equal(power.max_w, expect_max_w) &&
                 near_equal(power.energy_wh, expect_energy_wh));
    printf("selftest: power samples=%lu sum=%llu mW | %.3f / %.5f / %.3f W | %.7f Wh -> %s\n",
           st.power_samples, st.power_sum_mw,
           power.min_w, power.avg_w, power.max_w, power.energy_wh, pass ? "PASS" : "FAIL");
    return pass;
}

static int run_selftest(void) {
    // All five run before the verdict, so one failure doesn't hide another.
    bool detection_ok = selftest_detection();
    bool parse_ok = selftest_parse_uint();
    bool exec_ok = selftest_exec_cmd();
    bool mem_ok = selftest_mem_stats();
    bool power_ok = selftest_power_stats();
    return (detection_ok && parse_ok && exec_ok && mem_ok && power_ok) ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

// std::atomic rather than volatile sig_atomic_t: on Windows the CRT runs
// the SIGINT handler on a separate thread, so the flag crosses threads.
static std::atomic<bool> g_stop(false);

// Shared by every signal that means "wind up": the loop exits, the run
// summary prints, and NVML is shut down. The signal number is unused
// because all of them are handled the same way.
static void handle_stop_signal(int sig) {
    (void)sig;
    g_stop = true;
}

// Sleep up to total_ms, waking early once Ctrl+C sets g_stop. Windows
// Sleep() is not interrupted by the console handler thread, so sleep in
// one-second slices and re-check the flag between them.
static void sleep_until_stop(unsigned int total_ms) {
    while (total_ms > 0 && !g_stop) {
        unsigned int slice = total_ms < 1000 ? total_ms : 1000;
        sleep_ms(slice);
        total_ms -= slice;
    }
}

static void format_clock(char *buf, size_t len) {
    time_t now = time(NULL);
    struct tm *local = localtime(&now);
    if (local == NULL) {
        snprintf(buf, len, "??:??:??");
        return;
    }
    strftime(buf, len, "%H:%M:%S", local);
}

// Print a full line over the ticker: \r returns to column 0, the padding
// wipes any leftover ticker characters, then the line is committed with \n.
static void print_event_line(const char *msg) {
    printf("\r%-*s\n", TICKER_WIDTH, msg);
    fflush(stdout);
}

// Redraw the status ticker in place: same overwrite trick, but without the
// trailing \n so the next event or ticker line replaces it.
static void print_ticker_line(const char *msg) {
    printf("\r%-*s", TICKER_WIDTH, msg);
    fflush(stdout);
}

// Commit a timestamped "[HH:MM:SS] message" event line over the ticker.
// The attribute lets gcc type-check the arguments like printf's.
static void log_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void log_event(const char *fmt, ...) {
    char clock_buf[CLOCK_BUF_LEN];
    char line_buf[LINE_BUF_LEN];
    format_clock(clock_buf, sizeof(clock_buf));
    int prefix = snprintf(line_buf, sizeof(line_buf), "[%s] ", clock_buf);
    if (prefix < 0 || (size_t)prefix >= sizeof(line_buf)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    vsnprintf(line_buf + prefix, sizeof(line_buf) - (size_t)prefix, fmt, args);
    va_end(args);
    print_event_line(line_buf);
}

// Run the configured command for a completed episode. The episode's facts are
// exported as environment variables rather than substituted into the string:
// the command already goes to a shell, so "$GPUDONE_WORK_HUMAN" expands there
// with no quoting for this code to get wrong.
//
// Blocking, so polls pause for as long as the command takes - a user who wants
// fire-and-forget appends '&', which the shell handles. A failure is reported
// and the run continues: the monitor must not stop because a notification did.
static void run_exec_hook(const char *exec_cmd, unsigned long work_secs, const char *work_human, const char *gpu_name) {
    char secs_text[DURATION_BUF_LEN];
    snprintf(secs_text, sizeof(secs_text), "%lu", work_secs);
    // All three are attempted before the verdict, so one failure doesn't hide
    // the others, and the command runs either way - it may use none of them.
    bool env_ok = set_env_var("GPUDONE_WORK_SECS", secs_text);
    env_ok = set_env_var("GPUDONE_WORK_HUMAN", work_human) && env_ok;
    env_ok = set_env_var("GPUDONE_GPU_NAME", gpu_name) && env_ok;
    if (!env_ok) {
        log_event("Exec: could not export the GPUDONE_* variables");
    }

    char detail[LINE_BUF_LEN];
    if (!run_command(exec_cmd, detail, sizeof(detail))) {
        log_event("Exec failed: %s", detail);
    }
}

int main(int argc, char **argv) {
    CliArgs args;
    if (!parse_cli(argc, argv, &args)) {
        return 1;
    }

    if (args.mode == MODE_HELP) {
        print_usage(stdout, argv[0]);
        return 0;
    }

    if (args.mode == MODE_VERSION) {
        print_version();
        return 0;
    }

    // A flag that cannot act in the chosen mode is an error, not something to
    // accept and drop: silently ignoring it is how someone concludes a feature
    // is broken. The two modes below reject different sets, so they are stated
    // as two rules rather than one parameterised over both.
    //
    // --beep and --selftest touch nothing configurable.
    if (args.mode == MODE_BEEP || args.mode == MODE_SELFTEST) {
        const char *mode_name = (args.mode == MODE_BEEP) ? "--beep" : "--selftest";
        if (args.config_path != NULL) {
            fprintf(stderr, "Error: --config has no effect with %s\n", mode_name);
            return 1;
        }
        if (args.exec_cmd != NULL) {
            fprintf(stderr, "Error: --%s has no effect with %s\n", EXEC_SETTING_NAME, mode_name);
            return 1;
        }
        for (size_t i = 0; i < NUM_SETTINGS; i++) {
            if (args.set[i]) {
                fprintf(stderr, "Error: --%s has no effect with %s\n", SETTINGS[i].name, mode_name);
                return 1;
            }
        }
    }

    // --once does read a GPU and can run the hook, so it takes --gpu-index,
    // --config and --exec; only the settings needing a series of samples are
    // inert there.
    if (args.mode == MODE_ONCE) {
        for (size_t i = 0; i < NUM_SETTINGS; i++) {
            if (args.set[i] && SETTINGS[i].monitor_only) {
                fprintf(stderr, "Error: --%s has no effect with --once\n", SETTINGS[i].name);
                return 1;
            }
        }
    }

    if (args.mode == MODE_SELFTEST) {
        return run_selftest();
    }
    if (args.mode == MODE_BEEP) {
        if (!notify_beep(true)) {
            fprintf(stderr, "Error: beep failed\n");
            return 1;
        }
        return 0;
    }

    // Monitor / once: assemble the effective Config in documented
    // precedence order - defaults, then config file, then CLI flags.
    Config cfg = DEFAULT_CONFIG;
    char config_path[PATH_BUF_LEN];
    if (!apply_config(args.config_path, &cfg, config_path, sizeof(config_path))) {
        return 1;
    }
    for (size_t i = 0; i < NUM_SETTINGS; i++) {
        if (args.set[i]) {
            cfg.*(SETTINGS[i].field) = args.values[i];
        }
    }
    if (args.exec_cmd != NULL) {
        // Already length-checked by parse_cli(); the flag wins over the file
        // like every other setting.
        snprintf(cfg.exec_cmd, sizeof(cfg.exec_cmd), "%s", args.exec_cmd);
    }

    if (!load_nvml()) {
        return 1;
    }

    int rc = nvml.init();
    if (rc != NVML_SUCCESS) {
        fprintf(stderr, "Error: nvmlInit failed: %s\n", nvml.error_string(rc));
        return 1;
    }

    nvmlDevice_t device = NULL;
    rc = nvml.get_handle_by_index(cfg.gpu_index, &device);
    if (rc != NVML_SUCCESS) {
        fprintf(stderr, "Error: no GPU at index %u: %s\n", cfg.gpu_index, nvml.error_string(rc));
        nvml.shutdown();
        return 1;
    }

    // Display-only best-effort read: restore the fallback on failure in
    // case the driver scribbled on the buffer before erroring out.
    char gpu_name[GPU_NAME_BUF_LEN] = "Unknown GPU";
    if (nvml.get_name(device, gpu_name, sizeof(gpu_name)) != NVML_SUCCESS) {
        snprintf(gpu_name, sizeof(gpu_name), "Unknown GPU");
    }

    if (args.mode == MODE_ONCE) {
        // Name the loaded config on stderr: the reading on stdout stays a
        // single machine-readable line, but a config silently steering
        // gpu-index would otherwise be invisible in this mode. The same
        // argument applies with more force to a command it armed.
        if (config_path[0] != '\0') {
            fprintf(stderr, "Config: %s\n", config_path);
        }
        if (cfg.exec_cmd[0] != '\0') {
            fprintf(stderr, "Exec: %s\n", cfg.exec_cmd);
        }
        GpuSample sample;
        rc = read_gpu_sample(device, &sample);
        if (rc != NVML_SUCCESS) {
            fprintf(stderr, "Error: utilization read failed: %s\n", nvml.error_string(rc));
            nvml.shutdown();
            return 1;
        }
        char sensors[SENSOR_LINE_BUF_LEN];
        format_sensor_fields(sensors, sizeof(sensors), &sample);
        printf("%s: util %u%% | %s\n", gpu_name, sample.util.gpu, sensors);
        // Run the hook once, after the reading, so --once is how a command
        // gets tested before a long job is left to run unattended. No episode
        // has happened, so the duration is a real zero rather than an invented
        // figure - what is being checked is that the command runs at all and
        // sees its variables. Printing the reading first keeps it the first
        // line on stdout however much the command then writes.
        if (cfg.exec_cmd[0] != '\0') {
            // Flushed first, or the ordering above is a lie whenever stdout is
            // not a terminal: the reading would sit in a block buffer while
            // the child writes straight to the descriptor, and a caller doing
            // `gpudone --once | head -1` would read the command's output.
            fflush(stdout);
            char dur_buf[DURATION_BUF_LEN];
            format_duration(dur_buf, sizeof(dur_buf), 0);
            run_exec_hook(cfg.exec_cmd, 0, dur_buf, gpu_name);
        }
        nvml.shutdown();
        return 0;
    }

    print_version();
    if (config_path[0] != '\0') {
        printf("Config: %s\n", config_path);
    }
    // Show the command, not just the file that set it. A config file is
    // discovered without being asked for - the executable's own directory is
    // searched first - so an exec line in a forgotten or planted one would
    // otherwise run every episode with nothing on screen naming it. Printed
    // whole rather than truncated: an elided command defeats the point.
    if (cfg.exec_cmd[0] != '\0') {
        printf("Exec: %s\n", cfg.exec_cmd);
    }
    // Total VRAM is a constant, so it belongs in the banner rather than in
    // every ticker line; the ticker then carries only the used figure. The
    // value rides a throwaway sample so that read_gpu_sample() stays the only
    // place an optional sensor's availability is decided. That costs a whole
    // sample (four NVML calls, ~0.7 ms) to read one field, and couples the
    // capacity to the utilization read: a transient failure of either drops
    // the banner to the bare name for this run. Both are one-shot startup
    // costs, and the poll loop reports and recovers from the same failure.
    GpuSample banner_sample;
    if (read_gpu_sample(device, &banner_sample) == NVML_SUCCESS && banner_sample.mem_ok) {
        printf("GPU: %s (%.1f GiB)\n", gpu_name, banner_sample.mem.total / BYTES_PER_GIB);
    } else {
        printf("GPU: %s\n", gpu_name);
    }
    printf("Busy: util >= %u%% for %us | Done: util < %u%% for %us | Poll: %us\n",
           cfg.threshold_pct, cfg.busy_secs, cfg.threshold_pct, cfg.idle_secs, cfg.interval_secs);
    // A poll interval at or above a debounce window collapses that window to a
    // single reading, because the first qualifying sample already satisfies
    // count * interval >= window. The debounce then does no debouncing: one
    // instantaneous reading cannot tell a gap between kernels from a finished
    // job, which is the whole thing the sustained window exists to decide.
    // Warned rather than refused - a deliberately coarse watch is a reasonable
    // thing to want, and this project reports rather than silently adjusts.
    if (cfg.interval_secs >= cfg.busy_secs) {
        printf("Note: poll interval %us is not below busy-secs %us, so work start fires on one sample.\n",
               cfg.interval_secs, cfg.busy_secs);
    }
    if (cfg.interval_secs >= cfg.idle_secs) {
        printf("Note: poll interval %us is not below idle-secs %us, so work done fires on one sample.\n",
               cfg.interval_secs, cfg.idle_secs);
    }
    printf("Press Ctrl+C to stop.\n");

    signal(SIGINT, handle_stop_signal);
    // SIGTERM is what kill, timeout and service managers send by default.
    // Without a handler the process dies outright, discarding the run summary
    // and skipping nvmlShutdown() - so the ordinary scripted stop is the one
    // that loses the statistics.
    signal(SIGTERM, handle_stop_signal);

    StateMachine sm = {};
    RunStats stats = {};
    stats.start_time = time(NULL);
    char clock_buf[CLOCK_BUF_LEN];
    char line_buf[LINE_BUF_LEN];
    int last_util_rc = NVML_SUCCESS;

    while (!g_stop) {
        GpuSample sample;
        rc = read_gpu_sample(device, &sample);
        if (rc != NVML_SUCCESS) {
            // Transient driver hiccup (or GPU reset): report it and keep
            // polling rather than dying mid-watch. Log only when the error
            // changes, so a sustained failure doesn't scroll one identical
            // line per poll.
            stats.failed_samples++;
            // The sample that would have continued a sustained window is
            // missing, so the window is broken: without this, the samples
            // either side of a ten-minute outage would still count as
            // consecutive and could fire a "work done" that never held.
            state_machine_break_streak(&sm);
            if (rc != last_util_rc) {
                log_event("Utilization read failed: %s", nvml.error_string(rc));
                last_util_rc = rc;
            }
            sleep_until_stop(cfg.interval_secs * 1000);
            continue;
        }
        if (last_util_rc != NVML_SUCCESS) {
            log_event("Utilization read recovered");
            last_util_rc = NVML_SUCCESS;
        }

        stats_update(&stats, &sample);
        Event ev = state_machine_update(&sm, sample.util.gpu, &cfg);

        if (ev == EVENT_BUSY_START) {
            log_event("GPU busy - work started (util %u%%)", sample.util.gpu);
        } else if (ev == EVENT_WORK_DONE) {
            unsigned long work_secs = episode_work_seconds(&sm, &cfg);
            stats.episodes++;
            stats.work_secs_total += work_secs;
            char dur_buf[DURATION_BUF_LEN];
            format_duration(dur_buf, sizeof(dur_buf), work_secs);
            log_event("Work done - busy for %s", dur_buf);
            // Beep first: the audible cue shouldn't wait on the command.
            // Reported like every other failure, and once per episode, so it
            // needs none of the dedupe the per-poll read errors above do.
            // Covers the Windows Beep() status and the bare-Linux write; the
            // WSL path backgrounds its interop shell and so returns success
            // once the spawn works, whatever powershell.exe then does.
            if (!notify_beep(false)) {
                log_event("Beep failed");
            }
            if (cfg.exec_cmd[0] != '\0') {
                run_exec_hook(cfg.exec_cmd, work_secs, dur_buf, gpu_name);
            }
        }

        char sensors[SENSOR_LINE_BUF_LEN];
        format_sensor_fields(sensors, sizeof(sensors), &sample);
        format_clock(clock_buf, sizeof(clock_buf));
        snprintf(line_buf, sizeof(line_buf), "[%s] util %3u%% | %s | %s",
                 sm.busy ? "BUSY" : "IDLE", sample.util.gpu, sensors, clock_buf);
        print_ticker_line(line_buf);

        sleep_until_stop(cfg.interval_secs * 1000);
    }

    printf("\nStopped.\n");
    // Work time of an unfinished episode, excluding its current quiet
    // tail - the same convention episode_work_seconds() uses.
    unsigned long in_progress_secs = sm.busy ? (sm.busy_samples - sm.quiet_count) * cfg.interval_secs : 0;
    print_run_summary(&stats, cfg.interval_secs, in_progress_secs);
    nvml.shutdown();
    return 0;
}
