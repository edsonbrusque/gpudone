// gpu_monitor - beeps when GPU work completes.
//
// Watches GPU utilization via NVML and detects work episodes with a
// time-debounced state machine: an episode starts when utilization stays
// above the threshold, and ends (with a notification beep) only after it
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
#include <time.h>
#endif

static const char *VERSION = "0.1.0-dev";

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

struct Config {
    unsigned int threshold_pct; // busy when utilization >= this
    unsigned int busy_secs;     // sustained high time before an episode starts
    unsigned int idle_secs;     // sustained quiet time before work is considered done
    unsigned int interval_secs; // seconds between NVML polls
};

static const Config DEFAULT_CONFIG = {30, 3, 10, 1};

// Width the status ticker line is padded to, so that a shorter line
// printed with \r fully overwrites a longer one without ANSI escapes
// (plain \r + padding works in every console, including old conhost).
static const int TICKER_WIDTH = 52;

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

static void notify_beep(void) {
    // Beep() blocks, but 700 ms once per completed episode is harmless
    // to the 1 s poll loop.
    Beep(BEEP_TONE1_HZ, BEEP_TONE_MS);
    Beep(BEEP_TONE2_HZ, BEEP_TONE_MS);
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

static void notify_beep(void) {
    if (getenv("WSL_DISTRO_NAME") != NULL) {
        // Under WSL the sound must come out of Windows; use interop.
        // Backgrounded so powershell's ~1 s startup doesn't stall the loop.
        char cmd[192];
        snprintf(cmd, sizeof(cmd),
                 "powershell.exe -NoProfile -Command "
                 "'[console]::beep(%u,%u); [console]::beep(%u,%u)' "
                 ">/dev/null 2>&1 &",
                 BEEP_TONE1_HZ, BEEP_TONE_MS, BEEP_TONE2_HZ, BEEP_TONE_MS);
        int rc = system(cmd);
        (void)rc;
    } else {
        // Bare Linux: terminal bell.
        fputs("\a", stdout);
        fflush(stdout);
    }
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

static const int NVML_SUCCESS = 0;
static const int NVML_TEMPERATURE_GPU = 0;

typedef int (*nvmlInit_fn)(void);
typedef int (*nvmlShutdown_fn)(void);
typedef int (*nvmlDeviceGetHandleByIndex_fn)(unsigned int, nvmlDevice_t *);
typedef int (*nvmlDeviceGetName_fn)(nvmlDevice_t, char *, unsigned int);
typedef int (*nvmlDeviceGetUtilizationRates_fn)(nvmlDevice_t, nvmlUtilization_t *);
typedef int (*nvmlDeviceGetTemperature_fn)(nvmlDevice_t, int, unsigned int *);
typedef int (*nvmlDeviceGetPowerUsage_fn)(nvmlDevice_t, unsigned int *);
typedef const char *(*nvmlErrorString_fn)(int);

static struct {
    nvmlInit_fn init;
    nvmlShutdown_fn shutdown;
    nvmlDeviceGetHandleByIndex_fn get_handle_by_index;
    nvmlDeviceGetName_fn get_name;
    nvmlDeviceGetUtilizationRates_fn get_utilization;
    nvmlDeviceGetTemperature_fn get_temperature;
    nvmlDeviceGetPowerUsage_fn get_power_usage;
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
    nvml.error_string = (nvmlErrorString_fn)library_symbol(lib, "nvmlErrorString");

    if (nvml.init == NULL || nvml.shutdown == NULL || nvml.get_handle_by_index == NULL ||
        nvml.get_name == NULL || nvml.get_utilization == NULL || nvml.get_temperature == NULL ||
        nvml.get_power_usage == NULL || nvml.error_string == NULL) {
        fprintf(stderr, "Error: %s is missing expected NVML entry points.\n", lib_name);
        return false;
    }
    return true;
}

// Read one GPU sample. Utilization is the signal the state machine needs,
// so its NVML return code is passed through; temperature and power are
// display-only best-effort reads that leave the zeroed defaults on failure.
static int read_gpu_sample(nvmlDevice_t device, nvmlUtilization_t *util, unsigned int *temp_c, unsigned int *power_mw) {
    util->gpu = 0;
    util->memory = 0;
    *temp_c = 0;
    *power_mw = 0;
    int rc = nvml.get_utilization(device, util);
    if (rc != NVML_SUCCESS) {
        return rc;
    }
    nvml.get_temperature(device, NVML_TEMPERATURE_GPU, temp_c);
    nvml.get_power_usage(device, power_mw);
    return NVML_SUCCESS;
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
// synthetic trace in run_selftest() as well as by live NVML data.
static Event state_machine_update(StateMachine *sm, unsigned int util_pct, const Config *cfg) {
    if (!sm->busy) {
        if (util_pct >= cfg->threshold_pct) {
            sm->high_count++;
            if (sm->high_count * cfg->interval_secs >= cfg->busy_secs) {
                sm->busy = true;
                sm->quiet_count = 0;
                sm->busy_samples = sm->high_count;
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

// Seconds of actual work in the most recently finished episode.
static unsigned long episode_work_seconds(const StateMachine *sm, const Config *cfg) {
    return sm->last_work_samples * cfg->interval_secs;
}

// ---------------------------------------------------------------------------
// Self-test: drive the state machine with a trace shaped like a real job
// (idle, a short blip, model load + spiky inference, then quiet) and check
// that exactly one busy episode is detected at the expected samples.
// ---------------------------------------------------------------------------

static int run_selftest(void) {
    const Config cfg = {50, 3, 5, 1};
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
    return pass ? 0 : 1;
}

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

static void print_usage(FILE *out, const char *prog) {
    fprintf(out,
            "Usage: %s [options]\n"
            "\n"
            "Beeps when a burst of GPU work (model load, inference, render) finishes.\n"
            "\n"
            "Options:\n"
            "  --threshold N   busy when GPU utilization >= N%% (default %u, range 1-100)\n"
            "  --busy-secs N   sustained high seconds before an episode starts (default %u, range 1-3600)\n"
            "  --idle-secs N   sustained quiet seconds before work counts as done (default %u, range 1-3600)\n"
            "  --interval N    seconds between polls (default %u, range 1-60)\n"
            "  --once          print one reading and exit\n"
            "  --beep          play the notification beep and exit\n"
            "  --selftest      run the detection logic against a synthetic trace and exit\n"
            "  -h, --help      show this help\n",
            prog, DEFAULT_CONFIG.threshold_pct, DEFAULT_CONFIG.busy_secs,
            DEFAULT_CONFIG.idle_secs, DEFAULT_CONFIG.interval_secs);
}

static bool parse_uint_option(int argc, char **argv, int *i, unsigned int min, unsigned int max, unsigned int *out) {
    if (*i + 1 >= argc) {
        fprintf(stderr, "Error: %s needs a value\n", argv[*i]);
        return false;
    }
    const char *text = argv[*i + 1];
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value < min || value > max) {
        fprintf(stderr, "Error: invalid value for %s: '%s' (range %u-%u)\n", argv[*i], text, min, max);
        return false;
    }
    *out = (unsigned int)value;
    *i += 1;
    return true;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

// std::atomic rather than volatile sig_atomic_t: on Windows the CRT runs
// the SIGINT handler on a separate thread, so the flag crosses threads.
static std::atomic<bool> g_stop(false);

static void handle_sigint(int sig) {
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

int main(int argc, char **argv) {
    Config cfg = DEFAULT_CONFIG;
    bool once = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout, argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--selftest") == 0) {
            return run_selftest();
        } else if (strcmp(argv[i], "--beep") == 0) {
            notify_beep();
            return 0;
        } else if (strcmp(argv[i], "--once") == 0) {
            once = true;
        } else if (strcmp(argv[i], "--threshold") == 0) {
            if (!parse_uint_option(argc, argv, &i, 1, 100, &cfg.threshold_pct)) {
                return 1;
            }
        } else if (strcmp(argv[i], "--busy-secs") == 0) {
            if (!parse_uint_option(argc, argv, &i, 1, 3600, &cfg.busy_secs)) {
                return 1;
            }
        } else if (strcmp(argv[i], "--idle-secs") == 0) {
            if (!parse_uint_option(argc, argv, &i, 1, 3600, &cfg.idle_secs)) {
                return 1;
            }
        } else if (strcmp(argv[i], "--interval") == 0) {
            if (!parse_uint_option(argc, argv, &i, 1, 60, &cfg.interval_secs)) {
                return 1;
            }
        } else {
            fprintf(stderr, "Error: unknown option '%s'\n", argv[i]);
            print_usage(stderr, argv[0]);
            return 1;
        }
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
    rc = nvml.get_handle_by_index(0, &device);
    if (rc != NVML_SUCCESS) {
        fprintf(stderr, "Error: no GPU at index 0: %s\n", nvml.error_string(rc));
        nvml.shutdown();
        return 1;
    }

    // Display-only best-effort read: restore the fallback on failure in
    // case the driver scribbled on the buffer before erroring out.
    char gpu_name[96] = "Unknown GPU";
    if (nvml.get_name(device, gpu_name, sizeof(gpu_name)) != NVML_SUCCESS) {
        snprintf(gpu_name, sizeof(gpu_name), "Unknown GPU");
    }

    if (once) {
        nvmlUtilization_t util;
        unsigned int temp_c;
        unsigned int power_mw;
        rc = read_gpu_sample(device, &util, &temp_c, &power_mw);
        if (rc != NVML_SUCCESS) {
            fprintf(stderr, "Error: utilization read failed: %s\n", nvml.error_string(rc));
            nvml.shutdown();
            return 1;
        }
        printf("%s: util %u%% | %u C | %.1f W\n", gpu_name, util.gpu, temp_c, power_mw / 1000.0);
        nvml.shutdown();
        return 0;
    }

    printf("GPU Monitor %s\n", VERSION);
    printf("GPU: %s\n", gpu_name);
    printf("Busy: util >= %u%% for %us | Done: util < %u%% for %us | Poll: %us\n",
           cfg.threshold_pct, cfg.busy_secs, cfg.threshold_pct, cfg.idle_secs, cfg.interval_secs);
    printf("Press Ctrl+C to stop.\n");

    signal(SIGINT, handle_sigint);

    StateMachine sm = {};
    char clock_buf[CLOCK_BUF_LEN];
    char line_buf[LINE_BUF_LEN];
    int last_util_rc = NVML_SUCCESS;

    while (!g_stop) {
        nvmlUtilization_t util;
        unsigned int temp_c;
        unsigned int power_mw;
        rc = read_gpu_sample(device, &util, &temp_c, &power_mw);
        if (rc != NVML_SUCCESS) {
            // Transient driver hiccup (or GPU reset): report it and keep
            // polling rather than dying mid-watch. Log only when the error
            // changes, so a sustained failure doesn't scroll one identical
            // line per poll.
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

        Event ev = state_machine_update(&sm, util.gpu, &cfg);

        if (ev == EVENT_BUSY_START) {
            log_event("GPU busy - work started (util %u%%)", util.gpu);
        } else if (ev == EVENT_WORK_DONE) {
            unsigned long work_secs = episode_work_seconds(&sm, &cfg);
            log_event("Work done - busy for %lum %02lus", work_secs / 60, work_secs % 60);
            notify_beep();
        }

        format_clock(clock_buf, sizeof(clock_buf));
        snprintf(line_buf, sizeof(line_buf), "[%s] util %3u%% | %2u C | %5.1f W | %s",
                 sm.busy ? "BUSY" : "IDLE", util.gpu, temp_c, power_mw / 1000.0, clock_buf);
        print_ticker_line(line_buf);

        sleep_until_stop(cfg.interval_secs * 1000);
    }

    printf("\nStopped.\n");
    nvml.shutdown();
    return 0;
}
