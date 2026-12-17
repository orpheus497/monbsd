#include <sys/types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>
#include <unistd.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <net/if.h>
#include <net/if_mib.h>
#include <net80211/ieee80211_ioctl.h>
#include <sys/vmmeter.h>
#include <dev/acpica/acpiio.h>
#if defined(__amd64__) || defined(__i386__)
#define MONBSD_X86 1
#include <machine/cpufunc.h>
#include <sys/ioccom.h>
#include <sys/cpuctl.h>
#else
#define MONBSD_X86 0
#endif
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pwd.h>
#include <sys/user.h>
#include <pthread.h>
#include <sys/wait.h>
#include <sys/pciio.h>
#include <sys/file.h>
#include <grp.h>
#include <dev/pci/pcireg.h>

/*
 * monbsd - terminal-based system monitor for FreeBSD laptops.
 *
 * Architecture
 * ------------
 *  1. Terminal control  - raw-mode setup/teardown, cursor/color escapes,
 *                          SIGWINCH-driven resize handling.
 *  2. Hardware access   - kernel-provided sysctl telemetry first (cpufreq,
 *                          coretemp/amdtemp, ACPI thermal zones, drm-kmod
 *                          sysfs nodes), PCI enumeration through /dev/pci
 *                          (PCIOCGETCONF/PCIOCREAD), and - only as an
 *                          optional extra - direct MSR reads via
 *                          /dev/cpuctl0, which must be opened with an
 *                          elevated effective uid (see "Privilege model").
 *  3. Subprocess helpers - privilege-dropping fork/exec wrappers used to
 *                          invoke read-only system utilities (pkg,
 *                          pciconf, swapinfo, nvidia-smi) without a shell.
 *  4. Data gathering     - gather_data() populates a single, reused
 *                          struct mon_data snapshot per tick by combining
 *                          sysctl(3) queries, the helpers above, and a
 *                          small ring buffer (history[]) used to derive
 *                          rates (CPU%, network throughput) between ticks.
 *  5. Rendering          - stateless draw_box/print_val/print_bar and the
 *                          render_*_box helpers turn a struct mon_data
 *                          snapshot into ANSI
 *                          escape sequences; render() is the entry point.
 *  6. main()             - sanitizes the environment, resolves the
 *                          invoking (pre-sudo) user's home directory,
 *                          acquires the privileged device descriptors,
 *                          drops privileges, then drives the raw-mode
 *                          render loop.
 *
 * Privilege model
 * ----------------
 * monbsd may be installed setuid root (see the Makefile's `install`
 * target) so that it can open /dev/cpuctl0. That descriptor is opened
 * once, early in main(), while the effective uid is still root, and with
 * O_CLOEXEC so that no forked child inherits it. Because credentials are
 * checked at open(2) time, the later RDMSR ioctls keep working once the
 * descriptor is held. Everything else (including PCI enumeration, which
 * opens /dev/pci read-only; mode 0644) works unprivileged, but PCIe link
 * detail needs a read-write /dev/pci, opened while root. main() then permanently drops the effective, real and saved gid
 * and uid back to the invoking user's (setresgid/setresuid) before the
 * UI starts, and treats a failed drop as fatal - so the render loop does
 * not run with an elevated effective uid.
 *
 * Note that the drop lowers privileges to the *real* uid, so when monbsd
 * is genuinely invoked by root (via sudo, say) there is nothing to drop
 * and the process legitimately stays root. Two narrower mechanisms limit
 * exposure regardless of how the program was started:
 *   - count_dir_executables() lowers the effective uid to the real uid
 *     for the duration of each scan, so its file-access checks carry the
 *     invoking user's authority rather than root's; it restores the
 *     previous euid afterwards (or exits if it cannot).
 *   - popen_safe() permanently drops both uid and gid (via setresuid/
 *     setresgid) in the forked child *before* exec, so subprocesses like
 *     pkg(8) or pciconf(8) never run with root privileges. This only
 *     affects the child; the parent's credentials are unchanged.
 *
 * Memory model
 * ------------
 * There is no long-lived heap allocation on the hot path: struct
 * mon_data is a single fixed-size, statically-sized instance owned by
 * main() and passed by pointer; all string fields use fixed-size buffers
 * filled with strlcpy()/snprintf() (never sprintf/strcpy). The only
 * heap allocations are short-lived and always freed on every path:
 * getfsstat()'s struct statfs array in gather_data(), and the TERM
 * string duplicated in main(). The background threads
 * (update_pkg_counts_thread, update_nvidia_thread) are created
 * PTHREAD_CREATE_DETACHED, so they need no explicit join/cleanup.
 */

#define VERSION "0.2.0"
#define HISTORY_SIZE 10
#define MAX_DISKS 8
#define MAX_NET_IF 4
#define MAX_GPUS 2
#define NVIDIA_SMI_PATH "/usr/local/bin/nvidia-smi"

static int g_cpuctl_fd = -1;   /* /dev/cpuctl0, open for process lifetime */

struct gpu_data {
    char model[128];
    double freq_mhz;      /* current/requested frequency (0 = unavailable) */
    double freq_act_mhz;  /* actual (measured) frequency (0 = unavailable) */
    double freq_max_mhz;  /* hardware maximum (RP0) frequency (0 = unavailable) */
    int kms;              /* 1 = a drm-kmod (drmn) driver is attached to this device */
    int throttled;        /* 1 = hardware reports a throttle reason, 0 = none, -1 = unknown */
    double temp_c;
    double util_pct;      /* GPU core utilization % (-1 = unavailable) */
    long vram_used_mib;   /* VRAM used in MiB (-1 = unavailable) */
    long vram_total_mib;  /* VRAM total in MiB (-1 = unavailable) */
    int active;
};

struct net_iface_data {
    char name[32];
    char ip[INET_ADDRSTRLEN];
    double rx_rate_kb, tx_rate_kb;
    double total_rx_gb, total_tx_gb;
    int is_wifi;
    int active;
};

struct disk_entry {
    char mount[MAXPATHLEN];
    long long total_bytes;
    long long used_bytes;
    double usage;
};

/*
 * A single point-in-time snapshot of everything the UI renders. Owned
 * by main() as one persistent instance and refilled in place by
 * gather_data() every tick (never reallocated) - see the "Memory
 * model" note at the top of this file. All string members are
 * fixed-size buffers written only through strlcpy()/snprintf().
 */
struct mon_data {
    char time_str[16];
    char date_str[16];
    char host[MAXHOSTNAMELEN];
    char uptime_str[32];
    double load[3];
    char cpu_model[256];
    double cpu_freq_ghz; 
    int cpu_threads;
    double cpu_usage;
    long long mem_total, mem_used;
    double mem_usage;
    int pkg_count, ports_count, linux_count;
    int user_bin_count;
    int pci_device_count;
    int pcie_device_count;    /* functions with a PCI Express capability (-1 = unknown) */
    int pcie_aspm_count;      /* ... of which have ASPM enabled (-1 = unknown) */

    double cpu_temp;
    char cpu_temp_src[8];     /* "core", "msr" or "acpi" */
    double cpu_tjmax;         /* TCC activation temperature (-1 = unknown) */
    int cpu_tcc_tripped;      /* coretemp throttle_log: 1/0, -1 = unknown */
    double tz_temp;           /* hottest ACPI thermal zone (-1 = none) */
    double tz_psv, tz_hot, tz_crt;   /* that zone's trip points (-1 = unset) */
    char thermal_state[32];
    char cpufreq_driver[32];  /* dev.cpufreq.0.freq_driver, e.g. "hwpstate_intel0" (kern_cpu.c puts it on
                               * the cpufreq device, not on dev.cpu.0 like freq/freq_levels) */
    int epp;                  /* energy/performance preference, -1 = n/a */
    int epp_max;              /* top of its scale: 100 (14.x/15.0) or 255 (main) */
    int cx_count;             /* C-states in dev.cpu.0.cx_supported (0 = unknown) */
    int acline;               /* hw.acpi.acline: 1 online, 0 offline, -1 unknown */
    double live_freq_mhz; 
    int freq_trend; 
    char fan_status[32];
    char cx_lowest[16];
    char cx_usage[128];
    int powerd_running;
    int powerdxx_running;
    pid_t powerd_pid;          /* pid of the one power daemon seen, 0 if none/several */
    char bat_source[32];
    int bat_life;
    char bat_state[32];
    int has_battery;
    char freq_levels[4096];

    struct gpu_data gpus[MAX_GPUS];
    int gpu_count;

    struct net_iface_data ifaces[MAX_NET_IF];
    int if_count;

    long long swap_total, swap_used;
    double swap_usage;
    struct disk_entry disks[MAX_DISKS];
    int disk_count;
    char home_path[MAXPATHLEN];
    char home_dir[MAXPATHLEN];
};

struct iface_history {
    char name[32];
    long long rx, tx;
    struct timespec ts;
};

/*
 * Fixed-size ring buffer of past CPU/network counters, used to derive
 * rates (CPU load %, network KB/s) as a delta against a sample from
 * `history[HISTORY_SIZE - 1]` ticks ago (see the `oidx` lookups in
 * gather_data()). `valid` guards each slot until it has been written
 * at least once, so early ticks (before the ring buffer has wrapped)
 * skip rate calculations instead of reading uninitialized data.
 */
struct {
    long cp_time[CPUSTATES];
    struct iface_history ifaces[MAX_NET_IF];
    int if_count;
    struct timespec ts;
    int valid;
} history[HISTORY_SIZE];
int hist_idx = 0;

struct termios orig_termios;
int term_width = 120, term_height = 40;
volatile sig_atomic_t resize_pending = 0;
static volatile sig_atomic_t exit_signo = 0;
unsigned int tick_count = 0;

/* ===================== Terminal control & raw mode ===================== */

void move_cursor(int y, int x) { printf("\033[%d;%dH", y, x); }
void set_color(int color) { printf("\033[%dm", color); }
void reset_color() { printf("\033[0m"); }
void clear_screen() { printf("\033[2J\033[H"); }

static void draw_heading(int y, int x, int w, int color, const char *text) {
    if (y < 1 || w < 1) return;
    move_cursor(y, x);
    if (color > 0) set_color(color);
    printf("%-*.*s", w, w, text);
    if (color > 0) reset_color();
}

void get_terminal_size() {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        term_width = ws.ws_col;
        term_height = ws.ws_row;
    }
}

void handle_sigwinch(int sig) { (void)sig; resize_pending = 1; }

static void handle_exit_signal(int sig) { exit_signo = sig; }   /* async-signal-safe */

/*
 * Terminal ownership. The UI runs on the alternate screen (so the user's
 * scrollback and prompt come back untouched), in raw mode, with the cursor
 * hidden. Everything that can run inside a signal handler - restoring,
 * re-entering - uses only write(2) and tcsetattr(3), which POSIX lists as
 * async-signal-safe; stdio is never touched from a handler.
 */
static struct termios g_raw_termios;
static volatile sig_atomic_t g_term_ready = 0;     /* orig_termios/g_raw_termios are valid */
static volatile sig_atomic_t g_term_active = 0;    /* the UI currently owns the terminal */

static void term_write(const char *str) {
    size_t n = strlen(str);
    while (n > 0) {
        ssize_t w = write(STDOUT_FILENO, str, n);
        if (w < 0) { if (errno == EINTR) continue; return; }
        str += w; n -= (size_t)w;
    }
}

static void term_restore(void) {          /* async-signal-safe; idempotent */
    if (!g_term_active) return;
    g_term_active = 0;
    term_write("\033[0m\033[?25h\033[?1049l");
    if (g_term_ready) tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios);
}

static void term_enter(void) {            /* async-signal-safe; idempotent */
    if (g_term_active || !g_term_ready) return;
    g_term_active = 1;      /* claim ownership first: a signal during entry still restores */
    tcsetattr(STDIN_FILENO, TCSANOW, &g_raw_termios);
    term_write("\033[?1049h\033[?25l\033[2J");
}

static void kill_children(void);          /* defined with popen_safe() */

static void on_exit_cleanup(void) {
    fflush(stdout);                       /* push any buffered frame out first */
    kill_children();
    term_restore();
}

void disable_raw_mode() { term_restore(); }

void enable_raw_mode() {
    if (tcgetattr(STDIN_FILENO, &orig_termios) != 0) return;
    g_raw_termios = orig_termios;
    g_raw_termios.c_lflag &= ~(ECHO | ICANON | ISIG | IEXTEN);
    g_raw_termios.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    g_raw_termios.c_cc[VMIN] = 0;
    g_raw_termios.c_cc[VTIME] = 0;
    g_term_ready = 1;
    atexit(on_exit_cleanup);
    term_enter();
}

/* Crash/abort/quit/pipe-closed: put the terminal back, then die the normal way. */
static void fatal_signal(int sig) {
    term_restore();
    signal(sig, SIG_DFL);
    raise(sig);
}

/* SIGTSTP (kill -TSTP, job control from outside): give the terminal back,
 * stop, and take it again on resume. ISIG is off, so Ctrl+Z is not generated
 * from the keyboard. */
static void tstp_signal(int sig) {
    sigset_t set;
    (void)sig;
    term_restore();
    signal(SIGTSTP, SIG_DFL);
    sigemptyset(&set);
    sigaddset(&set, SIGTSTP);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    raise(SIGTSTP);                       /* stops here until SIGCONT */
    signal(SIGTSTP, tstp_signal);
    term_enter();
    resize_pending = 1;
}

static void cont_signal(int sig) {        /* resumed (also after SIGSTOP, which cannot be caught) */
    (void)sig;
    term_enter();
    resize_pending = 1;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    static const int fatal[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGQUIT, SIGSYS};
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = fatal_signal;
    sa.sa_flags = SA_RESETHAND | SA_NODEFER;
    for (size_t i = 0; i < sizeof(fatal) / sizeof(fatal[0]); i++) sigaction(fatal[i], &sa, NULL);

    sa.sa_flags = 0;                      /* no SA_RESTART: let usleep()/read() return early */
    sa.sa_handler = handle_exit_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = tstp_signal;
    sigaction(SIGTSTP, &sa, NULL);
    sa.sa_handler = cont_signal;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCONT, &sa, NULL);
    signal(SIGWINCH, handle_sigwinch);
    signal(SIGPIPE, SIG_IGN);             /* a closed terminal shows up as a write error: see the main loop */
}

/* Replace terminal-hostile control bytes (incl. ESC) with spaces.
 * Bytes >= 0x80 are left intact so valid UTF-8 survives. */
static void sanitize_str(char *s) {
    for (; *s != '\0'; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7f) *s = ' ';
    }
}

static void get_ip_address(struct ifaddrs *ifaddr, const char *ifname, char *ip_buf, size_t buf_size) {
    struct ifaddrs *ifa;
    strlcpy(ip_buf, "Unknown", buf_size);
    if (ifaddr == NULL) return;
    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL) continue;
        if (ifa->ifa_addr->sa_family == AF_INET && strcmp(ifa->ifa_name, ifname) == 0) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr, ip_buf, buf_size);
            break;
        }
    }
}

/* ========= Direct hardware access (via the pre-opened privileged fds) ========= */

/* Logical processor (thread) count per package, from CPUID leaf 1 EBX[23:16],
 * cached after the first successful read. Used only as a fallback when the
 * kern.smp.cpus sysctl fails; returns >= 1 on x86 and 1 elsewhere. */
int direct_cpu_cores() {
#if MONBSD_X86
    static int cached_cores = 0;
    if (cached_cores > 0) return cached_cores;

    u_int regs[4];
    do_cpuid(1, regs);
    int cores = (regs[1] >> 16) & 0xFF;
    cached_cores = cores > 0 ? cores : 1;
    return cached_cores;
#else
    return 1;
#endif
}

/*
 * sysctl(8) temperature nodes of type "IK" hold deci-Kelvin (acpi_thermal(4),
 * coretemp(4), amdtemp(4) all use TZ_ZEROC = 2732). ik_node() returns 0 if
 * the node is missing, else 1 with *celsius in degrees (or -1.0 if the value
 * is implausible); read_ik_sysctl() folds both "missing" and "implausible"
 * into -1.0.
 */
static int ik_node(const char *name, double *celsius) {
    int v;
    size_t sz = sizeof(v);
    *celsius = -1.0;
    if (sysctlbyname(name, &v, &sz, NULL, 0) != 0 || sz != sizeof(v)) return 0;
    double c = (v - 2732) / 10.0;
    if (c > 0.0 && c < 200.0) *celsius = c;
    return 1;                           /* the node exists, even if its value is implausible */
}

static double read_ik_sysctl(const char *name) {
    double c;
    (void)ik_node(name, &c);
    return c;
}

/*
 * CPU temperature in degrees Celsius, or -1.0 if unavailable. Sources, in
 * order (the first that answers wins, *src names it):
 *   "core"  dev.cpu.N.temperature, published by coretemp(4) (Intel) and
 *           amdtemp(4) (AMD); unprivileged; hottest of the first `ncpu`
 *           CPUs is reported.
 *   "msr"   IA32_THERM_STATUS via /dev/cpuctl0 (Intel only; needs the
 *           privileged descriptor opened in main()).
 *   "acpi"  hottest hw.acpi.thermal.tzN.temperature (see read_thermal_zone()).
 */
double direct_cpu_temp(int ncpu, double acpi_temp, char *src, size_t srclen) {
    char name[48];
    double hottest = -1.0;
    if (ncpu > 256) ncpu = 256;
    for (int i = 0; i < ncpu; i++) {
        snprintf(name, sizeof(name), "dev.cpu.%d.temperature", i);
        double t = read_ik_sysctl(name);
        if (t < 0) continue;              /* a failed core must not hide the others */
        if (t > hottest) hottest = t;
    }
    if (hottest >= 0) { strlcpy(src, "core", srclen); return hottest; }
#if MONBSD_X86
    if (g_cpuctl_fd >= 0) {
        cpuctl_msr_args_t args;
        memset(&args, 0, sizeof(args));
        args.msr = 0x1A2; // MSR_TEMPERATURE_TARGET
        int tjmax = 100;
        if (ioctl(g_cpuctl_fd, CPUCTL_RDMSR, &args) == 0) tjmax = (args.data >> 16) & 0xFF;
        memset(&args, 0, sizeof(args));
        args.msr = 0x19C; // IA32_THERM_STATUS
        if (ioctl(g_cpuctl_fd, CPUCTL_RDMSR, &args) == 0 && (args.data & (1ULL << 31))) {
            /* bit 31 = reading valid */
            int temp_offset = (args.data >> 16) & 0x7F;
            strlcpy(src, "msr", srclen);
            return (double)(tjmax - temp_offset);
        }
    }
#endif
    if (acpi_temp >= 0) { strlcpy(src, "acpi", srclen); return acpi_temp; }
    src[0] = '\0';
    return -1.0;
}

/*
 * Reads the hottest ACPI thermal zone (hw.acpi.thermal.tzN, acpi_thermal(4))
 * and its trip points: _PSV (passive cooling starts), _HOT, _CRT (critical
 * shutdown). Zones are numbered consecutively from 0. Unset trip points
 * (the kernel reports them as invalid Kelvin values) come back as -1.0.
 * Fills the tz_* fields of `d`; tz_temp is -1.0 when no zone exists.
 */
static void read_thermal_zone(struct mon_data *d) {
    char name[64];
    int best = -1;
    d->tz_temp = d->tz_psv = d->tz_hot = d->tz_crt = -1.0;
    for (int z = 0; z < 16; z++) {
        snprintf(name, sizeof(name), "hw.acpi.thermal.tz%d.temperature", z);
        double t;
        if (!ik_node(name, &t)) break;      /* zones are consecutive: no node, no more zones */
        if (t < 0) continue;                /* implausible reading: skip this zone only */
        if (t > d->tz_temp) { d->tz_temp = t; best = z; }
    }
    if (best < 0) return;
    snprintf(name, sizeof(name), "hw.acpi.thermal.tz%d._PSV", best);
    d->tz_psv = read_ik_sysctl(name);
    snprintf(name, sizeof(name), "hw.acpi.thermal.tz%d._HOT", best);
    d->tz_hot = read_ik_sysctl(name);
    snprintf(name, sizeof(name), "hw.acpi.thermal.tz%d._CRT", best);
    d->tz_crt = read_ik_sysctl(name);
}

/*
 * coretemp(4) per-CPU thermal data for CPU 0: TCC activation temperature
 * (tjmax) and whether the sensor has tripped since last cleared
 * (throttle_log). Both stay -1 where coretemp(4) is absent (e.g. AMD).
 */
static void read_coretemp_info(struct mon_data *d) {
    int v;
    size_t sz = sizeof(v);
    d->cpu_tjmax = read_ik_sysctl("dev.cpu.0.coretemp.tjmax");
    d->cpu_tcc_tripped = -1;
    if (sysctlbyname("dev.cpu.0.coretemp.throttle_log", &v, &sz, NULL, 0) == 0 && sz == sizeof(v))
        d->cpu_tcc_tripped = v != 0;
}

/*
 * Thermal state derived from the hottest zone against its own trip points.
 * (hw.acpi.thermal.tzN.passive_cooling is only the *enable* flag - it is 1
 * by default - so it says nothing about whether cooling is engaged.)
 */
static void derive_thermal_state(struct mon_data *d) {
    const char *st;
    if (d->tz_temp < 0) st = "N/A";                 /* no trip points to compare a core reading with */
    else if (d->tz_crt > 0 && d->tz_temp >= d->tz_crt) st = "Critical";
    else if (d->tz_hot > 0 && d->tz_temp >= d->tz_hot) st = "Hot";
    else if (d->tz_psv > 0 && d->tz_temp >= d->tz_psv) st = "Passive cooling";
    else st = "Normal";
    strlcpy(d->thermal_state, st, sizeof(d->thermal_state));
}

/*
 * Instantaneous CPU frequency (MHz) derived from the change in the
 * APERF/MPERF MSR pair since the previous call. Returns fallback_freq
 * on the first call (no prior sample) or if /dev/cpuctl0 is unavailable.
 * Keeps its previous-sample state in static locals, so it is not
 * reentrant/thread-safe; it is only ever called from gather_data() on
 * the main thread.
 */
double direct_cpu_live_freq(double fallback_freq, double base_freq) {
#if !MONBSD_X86
    (void)base_freq;
#endif
#if MONBSD_X86
    static uint64_t last_mperf = 0, last_aperf = 0;
    if (g_cpuctl_fd >= 0) {
        cpuctl_msr_args_t m_args = { .msr = 0xE7 }; // MPERF
        cpuctl_msr_args_t a_args = { .msr = 0xE8 }; // APERF
        if (ioctl(g_cpuctl_fd, CPUCTL_RDMSR, &m_args) == 0 && ioctl(g_cpuctl_fd, CPUCTL_RDMSR, &a_args) == 0) {
            uint64_t mperf = m_args.data;
            uint64_t aperf = a_args.data;
            double freq = fallback_freq;
            if (last_mperf != 0 && mperf > last_mperf && aperf > last_aperf) {
                freq = base_freq * ((double)(aperf - last_aperf) / (mperf - last_mperf));
            }
            last_mperf = mperf; last_aperf = aperf;
            return freq;
        }
    }
#endif
    return fallback_freq;
}

/* Unprivileged fallback used when /dev/pci cannot be queried. */
static int pciconf_pci_count(void);

/*
 * PCI Express link status of one function, read through PCIOCREAD on the
 * already-open /dev/pci descriptor. The descriptor must be opened
 * O_RDWR: pci_ioctl() answers EPERM to PCIOCREAD on a read-only one
 * (sys/dev/pci/pci_user.c: only PCIOCGETCONF, PCIOCGETBAR and PCIOCLISTVPD
 * are allowed without FWRITE), and /dev/pci is root:wheel 0644, so only root
 * can open it that way. Walks the standard
 * capability list for PCIY_EXPRESS and returns 1 (PCIe function) or 0.
 * *aspm is set to 1 if either ASPM state (L0s/L1) is enabled in the
 * Link Control register. Offsets are the ones in <dev/pci/pcireg.h>.
 */
static int pci_read_cfg(int fd, const struct pcisel *sel, int reg, int width, uint32_t *out) {
    struct pci_io pi;
    memset(&pi, 0, sizeof(pi));
    pi.pi_sel = *sel;
    pi.pi_reg = reg;
    pi.pi_width = width;
    if (ioctl(fd, PCIOCREAD, &pi) == -1) return -1;
    *out = pi.pi_data;
    return 0;
}

static int pci_pcie_probe(int fd, const struct pci_conf *c, int *aspm) {
    uint32_t v;
    *aspm = 0;
    if (pci_read_cfg(fd, &c->pc_sel, PCIR_STATUS, 2, &v) != 0) return 0;
    if (!(v & PCIM_STATUS_CAPPRESENT)) return 0;
    int hdr = c->pc_hdr & PCIM_HDRTYPE;
    int ptr_reg = (hdr == PCIM_HDRTYPE_CARDBUS) ? PCIR_CAP_PTR_2 : PCIR_CAP_PTR;
    if (pci_read_cfg(fd, &c->pc_sel, ptr_reg, 1, &v) != 0) return 0;
    uint32_t ptr = v & 0xfc;
    for (int guard = 0; ptr >= 0x40 && guard < 48; guard++) {   /* <= 48 caps fit in 256 B */
        uint32_t idnext;
        if (pci_read_cfg(fd, &c->pc_sel, (int)ptr + PCICAP_ID, 2, &idnext) != 0) return 0;
        if ((idnext & 0xff) == PCIY_EXPRESS) {
            if (pci_read_cfg(fd, &c->pc_sel, (int)ptr + PCIER_LINK_CTL, 2, &v) == 0)
                *aspm = (v & PCIEM_LINK_CTL_ASPMC) != 0;
            return 1;
        }
        ptr = (idnext >> 8) & 0xfc;
    }
    return 0;
}

/*
 * Enumerates PCI functions through PCIOCGETCONF on /dev/pci - the kernel's
 * own view of the device tree, which (unlike a CF8/CFC port scan) covers
 * every PCI domain, needs no I/O privilege and is not blocked by
 * securelevel. Also counts PCIe functions and those with ASPM enabled.
 * Returns the function count, or -1 on failure (caller falls back to
 * pciconf(8)); *pcie / *aspm receive the PCIe / ASPM-enabled counts.
 * Restarts (at most 3 times) on PCI_GETCONF_LIST_CHANGED.
 */
int pci_scan_fd(int fd, int *pcie, int *aspm) {
    enum { BATCH = 64 };
    static struct pci_conf conf[BATCH];   /* only ever used from the main thread */
    struct pci_conf_io pc;
    int total = 0, n_pcie = 0, n_aspm = 0, restarts = 0;
    memset(&pc, 0, sizeof(pc));
    pc.match_buf_len = sizeof(conf);
    pc.matches = conf;
    for (;;) {
        memset(conf, 0, sizeof(conf));
        if (ioctl(fd, PCIOCGETCONF, &pc) == -1 || pc.status == PCI_GETCONF_ERROR)
            return -1;
        if (pc.status == PCI_GETCONF_LIST_CHANGED) {
            /* Device list changed under us: start over. (An explicit loop,
             * not do/while+continue: continue would jump to the loop
             * condition, which is false for this status, and end the scan.) */
            if (++restarts > 3) return -1;
            total = n_pcie = n_aspm = 0;
            pc.offset = 0;
            continue;
        }
        for (u_int i = 0; i < pc.num_matches && i < BATCH; i++) {
            int a = 0;
            total++;
            if (pci_pcie_probe(fd, &conf[i], &a)) { n_pcie++; n_aspm += a; }
        }
        if (pc.status != PCI_GETCONF_MORE_DEVS) break;
    }
    *pcie = n_pcie;
    *aspm = n_aspm;
    return total;
}

/*
 * Descriptor opened O_RDWR at startup while still root (see main()); -1 when
 * that was not possible (not setuid/root, or securelevel > 0 refuses a write
 * open). Like the cpuctl descriptor it is credential-checked at open time and
 * stays usable after the privilege drop.
 */
static int g_pci_rw_fd = -1;

/*
 * With the read-write descriptor: device count plus PCIe/ASPM counts. Without
 * it: a read-only open still enumerates (PCIOCGETCONF is allowed), but the
 * PCIe detail needs PCIOCREAD, so it is reported unknown (-1) - never as a
 * misleading 0.
 */
int pci_scan(int *pcie, int *aspm) {
    if (g_pci_rw_fd >= 0) return pci_scan_fd(g_pci_rw_fd, pcie, aspm);
    int fd = open("/dev/pci", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int dummy_pcie, dummy_aspm;
    int n = pci_scan_fd(fd, &dummy_pcie, &dummy_aspm);
    close(fd);
    *pcie = *aspm = -1;
    return n;
}

/* ==================== Privilege-dropping helper functions ==================== */

/*
 * Counts executable regular files directly inside `path`. Temporarily
 * drops the effective uid to the real (invoking) uid for the duration
 * of the scan, so a setuid-root monbsd cannot be used to enumerate or
 * probe files in the invoking user's home directory that the user
 * themselves could not already access. Any failure to restore the
 * original euid afterwards is treated as fatal (exit(1)) rather than
 * silently continuing with the wrong privilege level.
 */
static int count_dir_executables(const char *path) {
    uid_t orig_euid = geteuid();
    uid_t ruid = getuid();

    if (seteuid(ruid) != 0)
        return 0;

    DIR *dir = opendir(path);
    if (!dir) {
        if (seteuid(orig_euid) != 0) exit(1);
        return 0;
    }
    int count = 0;
    struct dirent *e;
    int dfd = dirfd(dir);

    uid_t euid = geteuid();
    gid_t egid = getegid();
    int ngroups = getgroups(0, NULL);
    gid_t *groups = NULL;
    if (ngroups > 0) {
        groups = malloc(ngroups * sizeof(gid_t));
        if (groups) {
            if (getgroups(ngroups, groups) == -1) {
                free(groups);
                groups = NULL;
                ngroups = 0;
            }
        } else {
            ngroups = 0;
        }
    }

    while ((e = readdir(dir))) {
        if (e->d_name[0] == '.') continue;

        if (e->d_type != DT_UNKNOWN && e->d_type != DT_REG && e->d_type != DT_LNK)
            continue;

        struct stat st;
        if (fstatat(dfd, e->d_name, &st, 0) == 0 && S_ISREG(st.st_mode)) {
            int is_exec = 0;
            if (euid == 0) {
                is_exec = (st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
            } else if (st.st_uid == euid) {
                is_exec = (st.st_mode & S_IXUSR) != 0;
            } else if (st.st_gid == egid) {
                is_exec = (st.st_mode & S_IXGRP) != 0;
            } else {
                int in_group = 0;
                for (int i = 0; i < ngroups; i++) {
                    if (st.st_gid == groups[i]) {
                        in_group = 1;
                        break;
                    }
                }
                if (in_group) {
                    is_exec = (st.st_mode & S_IXGRP) != 0;
                } else {
                    is_exec = (st.st_mode & S_IXOTH) != 0;
                }
            }

            if (is_exec)
                count++;
        }
    }
    free(groups);
    closedir(dir);

    if (seteuid(orig_euid) != 0) exit(1);

    return count;
}

/* ========================= Subprocess helpers ========================= */

/*
 * popen(3)-like helper that execv()s `path` directly (no shell, so no
 * shell-metacharacter injection risk) and permanently drops the child
 * to the real uid/gid before exec, so subprocesses never inherit
 * monbsd's setuid-root privilege. The child's stderr is redirected to
 * /dev/null to avoid corrupting the parent's raw-mode terminal display.
 * On success, returns a FILE* open for reading the child's stdout and
 * stores its pid in *pid_out; the caller must eventually call
 * pclose_safe() to reap the child and avoid a zombie process. Returns
 * NULL on failure with no fd/resource left open.
 */
/*
 * Children started by popen_safe() are remembered so that quitting can stop
 * them instead of leaving pkg/nvidia-smi/pciconf running. Slots are claimed
 * and released with atomic operations (threads start children too); a pid is
 * released *before* it is reaped so a recycled pid is never signalled.
 */
#define MAX_CHILDREN 16
static pid_t g_children[MAX_CHILDREN];

static void child_register(pid_t pid) {
    for (int i = 0; i < MAX_CHILDREN; i++) {
        pid_t expect = 0;
        if (__atomic_compare_exchange_n(&g_children[i], &expect, pid, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    }
}

static void child_release(pid_t pid) {
    for (int i = 0; i < MAX_CHILDREN; i++) {
        pid_t expect = pid;
        if (__atomic_compare_exchange_n(&g_children[i], &expect, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    }
}

static void kill_children(void) {
    for (int i = 0; i < MAX_CHILDREN; i++) {
        pid_t pid = __atomic_load_n(&g_children[i], __ATOMIC_ACQUIRE);
        if (pid > 0) kill(pid, SIGTERM);
    }
}

static FILE *popen_safe(const char *path, char *const argv[], pid_t *pid_out) {
    int pipe_fds[2];
    /* O_CLOEXEC: another thread's child must not inherit this pipe, or the
     * reader would not see EOF until that unrelated child exits. dup2() onto
     * stdout in the child clears the flag on the one descriptor that must stay. */
    if (pipe2(pipe_fds, O_CLOEXEC) == -1) return NULL;
    pid_t pid = fork();
    if (pid == -1) { close(pipe_fds[0]); close(pipe_fds[1]); return NULL; }
    if (pid == 0) {
        close(pipe_fds[0]);
        dup2(pipe_fds[1], STDOUT_FILENO);
        close(pipe_fds[1]);
        int dev_null = open("/dev/null", O_WRONLY);
        if (dev_null != -1) { dup2(dev_null, STDERR_FILENO); close(dev_null); }
        gid_t rgid = getgid();
        uid_t ruid = getuid();
        if (setresgid(rgid, rgid, rgid) == -1) _exit(1);
        if (setresuid(ruid, ruid, ruid) == -1) _exit(1);
        execv(path, argv);
        _exit(1);
    }
    close(pipe_fds[1]);
    child_register(pid);
    *pid_out = pid;
    FILE *fp = fdopen(pipe_fds[0], "r");
    if (fp == NULL) {
        close(pipe_fds[0]);
        kill(pid, SIGTERM);
        child_release(pid);
        (void)waitpid(pid, NULL, 0);
    }
    return fp;
}

/* Closes a popen_safe() pipe and reaps its child, preventing zombies. */
static int pclose_safe(FILE *fp, pid_t pid) {
    fclose(fp);
    child_release(pid);
    int status;
    if (waitpid(pid, &status, 0) == -1) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* Count PCI devices via pciconf(8): one output line per enumerated
 * device/function. Unprivileged and architecture-neutral; used when the
 * /dev/pci query is unavailable. Returns -1 on failure. */
static int pciconf_pci_count(void) {
    pid_t p_pid;
    char *pciconf_argv[] = {"pciconf", "-l", NULL};
    FILE *fp = popen_safe("/usr/sbin/pciconf", pciconf_argv, &p_pid);
    if (fp == NULL) return -1;
    int count = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp))
        if (line[0] != '\n' && line[0] != '\0') count++;
    if (pclose_safe(fp, p_pid) != 0) return -1;
    return count;
}

/* ===================== Background package-count thread ===================== */
/*
 * pkg(8) queries are slow enough to stall the render loop, so they run
 * on a detached background thread every ~600 ticks (see pkg_ticks in
 * gather_data()). g_pkg_count/g_ports_count/g_pkg_thread_running are
 * the only state shared with the main thread, and all access to them
 * goes through __atomic_*, so no mutex/join is required: the main
 * thread just reads the last-published values each tick. Both counters
 * start at -1, meaning "no successful query yet", and render as "N/A"
 * until a query succeeds.
 */
static int g_pkg_count = -1;    /* -1 = no successful query yet (rendered N/A) */
static int g_ports_count = -1;
static int g_pkg_thread_running = 0;

static void *update_pkg_counts_thread(void *arg) {
    (void)arg;
    pid_t p_pid;
    char *pkg_info_argv[] = {"pkg", "info", "-q", NULL};
    FILE *fp = popen_safe("/usr/local/sbin/pkg", pkg_info_argv, &p_pid);
    if (fp) {
        int count = 0;
        char line[256];
        while (fgets(line, sizeof(line), fp)) count++;
        if (pclose_safe(fp, p_pid) == 0)
            __atomic_store_n(&g_pkg_count, count, __ATOMIC_RELAXED);
    }
    /* Current pkg requires a suffix on the repository format ('%rn');
     * older releases accepted the bare '%r'. Try the modern form first,
     * retry once with the legacy form on non-zero exit, and only store on
     * success so a failed query never overwrites a last-known-good count. */
    const char *repo_fmts[] = {"%rn", "%r"};
    for (size_t a = 0; a < sizeof(repo_fmts) / sizeof(repo_fmts[0]); a++) {
        char *pkg_query_argv[] = {"pkg", "query", (char *)repo_fmts[a], NULL};
        fp = popen_safe("/usr/local/sbin/pkg", pkg_query_argv, &p_pid);
        if (fp == NULL) break;
        int count = 0;
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            line[strcspn(line, "\r\n")] = '\0';
            char *p = line;
            while (isspace((unsigned char)*p)) p++;
            size_t L = strlen(p);
            while (L > 0 && isspace((unsigned char)p[L - 1])) p[--L] = '\0';
            if (strcmp(p, "local") == 0) count++;
        }
        if (pclose_safe(fp, p_pid) == 0) {
            __atomic_store_n(&g_ports_count, count, __ATOMIC_RELAXED);
            break;
        }
    }

    // Ensure memory is visibly updated before clearing the flag
    __atomic_store_n(&g_pkg_thread_running, 0, __ATOMIC_RELEASE);
    return NULL;
}

struct nv_sample { float util; int mem_used, mem_total, temp; int valid; };
static struct nv_sample g_nv_samples[MAX_GPUS];
static int g_nv_samples_ready = 0;    /* atomic: release-store / acquire-load */
static int g_nv_thread_running = 0;   /* atomic guard, like g_pkg_thread_running */
static pthread_mutex_t g_nv_samples_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned int g_nv_samples_tick = 0;
static char g_privileged_note[128];
static int g_privileged_note_visible = 0;

static void *update_nvidia_thread(void *arg) {
    (void)arg;
    struct nv_sample local[MAX_GPUS];
    memset(local, 0, sizeof(local));
    pid_t p_pid;
    char *nvidia_argv[] = {
        "nvidia-smi",
        "--query-gpu=utilization.gpu,memory.used,memory.total,temperature.gpu",
        "--format=csv,noheader,nounits",
        NULL
    };
    FILE *fp = popen_safe(NVIDIA_SMI_PATH, nvidia_argv, &p_pid);
    if (fp) {
        char sbuf[256];
        int nv_line = 0;
        while (fgets(sbuf, sizeof(sbuf), fp) && nv_line < MAX_GPUS) {
            float util; int mem_used, mem_total, gtemp;
            if (sscanf(sbuf, " %f , %d , %d , %d", &util, &mem_used, &mem_total, &gtemp) == 4) {
                local[nv_line].util = util;
                local[nv_line].mem_used = mem_used;
                local[nv_line].mem_total = mem_total;
                local[nv_line].temp = gtemp;
                local[nv_line].valid = 1;
                nv_line++;
            }
        }
        if (pclose_safe(fp, p_pid) == 0) {
            unsigned int sample_tick = __atomic_load_n(&tick_count, __ATOMIC_ACQUIRE);
            pthread_mutex_lock(&g_nv_samples_mutex);
            memcpy(g_nv_samples, local, sizeof(g_nv_samples));
            g_nv_samples_tick = sample_tick;
            pthread_mutex_unlock(&g_nv_samples_mutex);
            __atomic_store_n(&g_nv_samples_ready, 1, __ATOMIC_RELEASE);
        } else {
            pthread_mutex_lock(&g_nv_samples_mutex);
            memset(g_nv_samples, 0, sizeof(g_nv_samples));
            g_nv_samples_tick = 0;
            pthread_mutex_unlock(&g_nv_samples_mutex);
            __atomic_store_n(&g_nv_samples_ready, 0, __ATOMIC_RELEASE);
        }
    } else {
        pthread_mutex_lock(&g_nv_samples_mutex);
        memset(g_nv_samples, 0, sizeof(g_nv_samples));
        g_nv_samples_tick = 0;
        pthread_mutex_unlock(&g_nv_samples_mutex);
        __atomic_store_n(&g_nv_samples_ready, 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_nv_thread_running, 0, __ATOMIC_RELEASE);
    return NULL;
}

/*
 * Classifies a process's ki_comm: 1 = base-system powerd(8), 2 = powerd++
 * (sysutils/powerdxx installs the binary as powerd++ and symlinks powerdxx
 * to it; ki_comm holds whichever name it was exec'd as), 0 = neither.
 * Exact matches only, so e.g. upowerd or powerdns never count.
 */
static int power_daemon_kind(const char *comm) {
    if (strcmp(comm, "powerd") == 0) return 1;
    if (strcmp(comm, "powerd++") == 0 || strcmp(comm, "powerdxx") == 0) return 2;
    return 0;
}

/*
 * cpufreq(4) control-plane state: which driver owns dev.cpu.0.freq and, for
 * drivers that publish one, the energy/performance preference. EPP exists
 * for hwpstate_intel (Intel HWP) and for hwpstate_amd only when CPPC is in
 * use; under AMD's Cool'n'Quiet P-state mode the node is absent and d->epp
 * stays -1. Also counts the supported C-states.
 */
/*
 * The kernel states the scale of an "epp" node in its description: FreeBSD
 * 14.x/15.0 hwpstate_intel says "(range from 0, most performant, through 100,
 * most efficient)" and takes percentages; main says "through 255" and takes the
 * raw register value; hwpstate_amd (main only) says "to 255". The description
 * is read through sysctl.oiddescr (CTL_SYSCTL/CTL_SYSCTL_OIDDESCR, the same
 * path sysctl -d uses). Returns the upper bound, or -1 if it cannot be read.
 */
static int epp_range_max(const char *node) {
    int mib[CTL_MAXNAME + 2], name[CTL_MAXNAME];
    size_t nlen = CTL_MAXNAME, dsz;
    char descr[256];
    const char *p;

    if (sysctlnametomib(node, name, &nlen) != 0 || nlen == 0 || nlen > CTL_MAXNAME) return -1;
    mib[0] = CTL_SYSCTL;
    mib[1] = CTL_SYSCTL_OIDDESCR;
    memcpy(mib + 2, name, nlen * sizeof(int));
    dsz = sizeof(descr) - 1;
    memset(descr, 0, sizeof(descr));
    if (sysctl(mib, (u_int)(nlen + 2), descr, &dsz, NULL, 0) != 0) return -1;
    descr[sizeof(descr) - 1] = '\0';
    p = strstr(descr, "through ");
    if (p != NULL) p += 8;
    else if ((p = strstr(descr, " to ")) != NULL) p += 4;
    else return -1;
    if (*p < '0' || *p > '9') return -1;
    long v = strtol(p, NULL, 10);
    return (v == 100 || v == 255) ? (int)v : -1;
}

static void read_cpufreq_policy(struct mon_data *d) {
    size_t size = sizeof(d->cpufreq_driver);
    if (sysctlbyname("dev.cpufreq.0.freq_driver", d->cpufreq_driver, &size, NULL, 0) != 0)
        strlcpy(d->cpufreq_driver, "N/A", sizeof(d->cpufreq_driver));
    sanitize_str(d->cpufreq_driver);
    d->epp = -1;
    const char *epp_node = NULL;
    if (strncmp(d->cpufreq_driver, "hwpstate_intel", 14) == 0) epp_node = "dev.hwpstate_intel.0.epp";
    else if (strncmp(d->cpufreq_driver, "hwpstate_amd", 12) == 0) epp_node = "dev.hwpstate_amd.0.epp";
    if (epp_node != NULL) {
        int e; size_t esz = sizeof(e);
        if (sysctlbyname(epp_node, &e, &esz, NULL, 0) == 0 && esz == sizeof(e) && e >= 0 && e <= 255) {
            d->epp = e;
            d->epp_max = epp_range_max(epp_node);
            if (d->epp_max < 0) d->epp_max = e > 100 ? 255 : 100;   /* unreadable: infer from the value */
        }
    }
    char cx[64]; size_t csz = sizeof(cx);
    d->cx_count = 0;
    memset(cx, 0, sizeof(cx));
    if (sysctlbyname("dev.cpu.0.cx_supported", cx, &csz, NULL, 0) == 0) {
        cx[sizeof(cx) - 1] = '\0';
        /* "C1/1/1 C2/2/127 ..." - one entry per state */
        for (const char *q = cx; *q; q++)
            if (*q == 'C' && (q == cx || q[-1] == ' ')) d->cx_count++;
    }
}

/* ============================ Control (monbsd-ctl) ============================ */
/*
 * monbsd never writes sysctls itself (it has dropped privilege for good).
 * Policy changes are delegated to the setuid helper monbsd-ctl, which
 * validates everything and logs to syslog; see docs/CONTROL-DESIGN.md.
 */
#ifndef MONBSD_CTL_PATH
#define MONBSD_CTL_PATH "/usr/local/libexec/monbsd-ctl"
#endif
static int g_pd_rescan = 0;                /* force the power-daemon scan on the next tick */
static char g_ctl_msg[96];
static unsigned int g_ctl_msg_until = 0;   /* tick_count at which the message expires */

/*
 * Draws `msg` on the bottom line immediately. Used before a helper call that
 * can block for seconds (powerd restart), when the main loop cannot redraw.
 * g_ctl_flashes counts calls so tests can check it without a terminal.
 */
static int g_ctl_flashes = 0;
static void ctl_flash(const char *msg) {
    g_ctl_flashes++;
    if (!isatty(STDOUT_FILENO)) return;
    char clean[96];
    strlcpy(clean, msg, sizeof(clean));
    sanitize_str(clean);
    printf("\033[%d;1H\033[2K\033[7m %s \033[0m", term_height, clean);
    fflush(stdout);
}

static void ctl_say(const char *msg) {
    strlcpy(g_ctl_msg, msg, sizeof(g_ctl_msg));
    sanitize_str(g_ctl_msg);
    g_ctl_msg_until = tick_count + 40;     /* ~4 s */
}

/*
 * Runs `monbsd-ctl verb arg` and returns its exit status, or -1 if it could
 * not be run or timed out. Unlike popen_safe() the child must keep its
 * setuid-root effective uid, so credentials are NOT dropped here; the
 * environment was already cleared in main(). stdin/stdout/stderr go to
 * /dev/null so the raw-mode terminal is never written to. A hung helper is
 * killed after ~3 s (allowed: its real uid is ours).
 */
static int run_ctl_t(const char *verb, const char *arg, int tenths) {
    pid_t pid = fork();
    if (pid == -1) return -1;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (nul != -1) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); if (nul > 2) close(nul); }
        char *argv[] = {"monbsd-ctl", (char *)verb, (char *)arg, NULL};
        execv(MONBSD_CTL_PATH, argv);
        _exit(127);
    }
    int status = 0;
    for (int i = 0; i < tenths; i++) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (w == -1 && errno != EINTR) return -1;
        usleep(100000);
    }
    kill(pid, SIGKILL);
    (void)waitpid(pid, &status, 0);
    return -1;
}

static int run_ctl(const char *verb, const char *arg) { return run_ctl_t(verb, arg, 30); }

static void ctl_report(const char *what, int rc) {
    char m[96];
    const char *why;
    switch (rc) {
    case 0:   snprintf(m, sizeof(m), "%s: applied", what); ctl_say(m); return;
    case 64:  why = "rejected as invalid"; break;
    case 69:  why = "not available on this system"; break;
    case 75:  why = "kernel refused or helper busy (see syslog)"; break;
    case 77:  why = "not permitted (need group wheel)"; break;
    case 71:  why = "FAILED: no power daemon running, start it manually"; break;
    case 78:  why = "refused (power daemon running/several/on a terminal)"; break;
    case 127: why = "monbsd-ctl not installed (sudo make install)"; break;
    default:  why = "helper failed or timed out"; break;
    }
    snprintf(m, sizeof(m), "%s: %s", what, why);
    ctl_say(m);
}

/* 'e': step EPP through four presets (0, 1/4, 1/2 and all of the way to
 * efficiency) expressed in the kernel's own scale: 0/25/50/100 or 0/64/128/255. */
static void ctl_cycle_epp(struct mon_data *d) {
    if (d->epp < 0) { ctl_say("EPP: not available (needs HWP or AMD CPPC)"); return; }
    int mx = d->epp_max > 0 ? d->epp_max : 255;
    int presets[4], next;
    for (int k = 0; k < 4; k++) presets[k] = (mx * (k == 3 ? 4 : k) + 2) / 4;   /* 0, 1/4, 1/2, all */
    next = presets[0];
    for (int k = 0; k < 4; k++)
        if (presets[k] > d->epp) { next = presets[k]; break; }
    char arg[16], what[40];
    snprintf(arg, sizeof(arg), "%d", next);
    snprintf(what, sizeof(what), "EPP %d", next);
    ctl_report(what, run_ctl("epp", arg));
    read_cpufreq_policy(d);
}

/* 'x': step the deepest allowed C-state C1 -> ... -> Cn -> C1. */
static void ctl_cycle_cx(struct mon_data *d) {
    if (d->cx_count < 1) { ctl_say("Cx: no C-state information"); return; }
    int cur = (d->cx_lowest[0] == 'C' && d->cx_lowest[1] >= '1' && d->cx_lowest[1] <= '9')
        ? d->cx_lowest[1] - '0' : d->cx_count;     /* "Cmax"/unknown counts as deepest */
    int next = cur + 1 > d->cx_count ? 1 : cur + 1;
    char arg[16], what[40];
    snprintf(arg, sizeof(arg), "C%d", next);
    snprintf(what, sizeof(what), "Cx limit %s", arg);
    ctl_report(what, run_ctl("cx", arg));
}

/*
 * 'p': cycle the power daemon's AC/battery mode. powerd(8) and powerd++ read
 * the mode only from their command line, so the helper restarts the daemon
 * (which can take several seconds; the helper bounds itself at ~10 s, so
 * allow 14 s before giving up on it). A busy line is drawn first and keys
 * typed during the wait are discarded afterwards. The current AC mode is read from the
 * daemon's own arguments (kern.proc.args, readable unprivileged): the last
 * "-a X" / "-aX" / "--ac X" / "--ac=X" wins; with none given both daemons
 * default to hiadaptive on AC.
 */
static const char *const pd_modes[] = {"adaptive", "hiadaptive", "max", "min"};

static int pd_mode_index(const char *m) {
    static const char *const alias[][2] = {
        {"adaptive", "adp"}, {"hiadaptive", "hadp"}, {"maximum", "max"}, {"minimum", "min"}};
    for (int i = 0; i < 4; i++)
        if (strcmp(m, pd_modes[i]) == 0 || strcmp(m, alias[i][0]) == 0 || strcmp(m, alias[i][1]) == 0) return i;
    return -1;
}

/* AC mode index from a NUL-separated argv text (len bytes, buf[len] == 0). */
static int pd_ac_mode_from_args(const char *buf, size_t len) {
    int cur = 1, want = 0;                      /* default: hiadaptive */
    for (const char *p = buf; p < buf + len; p += strlen(p) + 1) {
        const char *val = NULL;
        if (want) { val = p; want = 0; }
        else if (strcmp(p, "-a") == 0 || strcmp(p, "--ac") == 0) { want = 1; continue; }
        else if (strncmp(p, "--ac=", 5) == 0) val = p + 5;
        else if (strncmp(p, "-a", 2) == 0 && p[2] != '\0') val = p + 2;
        if (val != NULL) { int i = pd_mode_index(val); if (i >= 0) cur = i; }
    }
    return cur;
}

static int powerd_ac_mode(pid_t pid) {
    char buf[4096];
    size_t len = sizeof(buf) - 1;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ARGS, (int)pid};
    if (pid <= 0 || sysctl(mib, 4, buf, &len, NULL, 0) != 0) return -1;
    buf[len] = '\0';
    return pd_ac_mode_from_args(buf, len);
}

static void ctl_cycle_powerd(struct mon_data *d) {
    if (d->powerd_pid <= 0) {
        ctl_say(d->powerd_running && d->powerdxx_running ? "powerd: both daemons running, stop one"
                                                         : "powerd: no power daemon running");
        return;
    }
    int cur = powerd_ac_mode(d->powerd_pid);
    /* Argv unreadable (e.g. security.bsd.see_other_uids=0): do not guess the
     * current mode, say so and start the cycle at its first entry. */
    const char *next = pd_modes[cur < 0 ? 0 : (cur + 1) % 4];
    char what[64];
    snprintf(what, sizeof(what), cur < 0 ? "powerd mode %s (was unknown)" : "powerd mode %s", next);
    char busy[96];
    snprintf(busy, sizeof(busy), "powerd: restarting in mode %s - up to 14 s, please wait...", next);
    ctl_flash(busy);
    int rc = run_ctl_t("powerd", next, 140);
    tcflush(STDIN_FILENO, TCIFLUSH);   /* drop keys typed while the screen was frozen */
    ctl_report(what, rc);
    /* The daemon has a new pid now (or none): rescan on the next tick so the
     * following press reads the live process, not the dead one. */
    d->powerd_pid = 0;
    g_pd_rescan = 1;
}

/*
 * 'f': pin all CPUs to the next lower listed frequency (wrapping to the
 * highest). Only meaningful for drivers that publish dev.cpu.0.freq_levels
 * (hwpstate_intel and AMD CPPC publish "0"/nothing) and only without a
 * running power daemon, which would undo the pin: both checks are repeated
 * authoritatively inside monbsd-ctl. The kernel lists levels highest first.
 */
static int parse_freq_levels(const char *s, int *out, int max) {
    int n = 0;
    while (*s != '\0' && n < max) {
        char *end;
        long f = strtol(s, &end, 10);
        if (end == s || *end != '/' || f <= 0 || f > 100000) break;
        out[n++] = (int)f;
        s = strchr(end, ' ');
        if (s == NULL) break;
        while (*s == ' ') s++;
    }
    return n;
}

static void ctl_cycle_freq(struct mon_data *d) {
    int lv[64], n = parse_freq_levels(d->freq_levels, lv, 64);
    if (n < 1) { ctl_say("Freq: no settable levels (hardware-managed)"); return; }
    if (d->powerd_running || d->powerdxx_running) { ctl_say("Freq: stop powerd/powerd++ first"); return; }
    /* The cached reading is up to a second old: a quick second press would
     * otherwise pick the level it just applied. Re-read it first. */
    int live = 0;
    size_t lsz = sizeof(live);
    if (sysctlbyname("dev.cpu.0.freq", &live, &lsz, NULL, 0) != 0 || lsz != sizeof(live) || live <= 0) {
        ctl_say("Freq: current frequency unavailable");   /* never step from a stale reading */
        return;
    }
    d->cpu_freq_ghz = live / 1000.0;
    int cur = live, best = 0;
    for (int i = 1; i < n; i++)
        if (abs(lv[i] - cur) < abs(lv[best] - cur)) best = i;
    int next = lv[(best + 1) % n];
    char arg[16], what[40];
    snprintf(arg, sizeof(arg), "%d", next);
    snprintf(what, sizeof(what), "Freq %d MHz", next);
    ctl_report(what, run_ctl("freq", arg));
}

/* ============================ Keyboard, footer ============================ */
/*
 * Input is read in batches and fed through a tiny state machine that swallows
 * escape sequences whole: arrow/Home/End/function keys arrive as ESC [ ... or
 * ESC O x, and their final byte must never be mistaken for a command (End is
 * ESC [ F, F1 is ESC O P, F2 is ESC O Q). Commands are lowercase only;
 * 'Q' and Ctrl+C also quit.
 */
static int g_key_state = 0;      /* 0 normal, 1 after ESC, 2 inside CSI, 3 after ESC O */

static long long g_key_since_ms;  /* when the pending sequence began */
static long long g_key_now_ms;    /* clock sample for the batch being fed */

static void key_reset(void) { g_key_state = 0; }

/* The parser state persists across frames (a sequence may be split by a read
 * boundary). A sequence still incomplete after KEY_SEQ_MS is abandoned, so a
 * lone ESC cannot swallow later commands indefinitely. */
#define KEY_SEQ_MS 1000
static void key_expire(long long now_ms) {
    if (g_key_state != 0 && now_ms - g_key_since_ms > KEY_SEQ_MS) g_key_state = 0;
}

/* Returns a command byte ('e','x','p','f','q','Q',3) or 0 for anything else. */
static int key_feed(unsigned char c) {
    if (c == 3) { g_key_state = 0; return 3; }     /* Ctrl+C always quits, even mid-sequence */
    switch (g_key_state) {
    case 0:
        if (c == 0x1b) { g_key_state = 1; g_key_since_ms = g_key_now_ms; return 0; }
        if (c == 3 || c == 'Q' || c == 'q' || c == 'e' || c == 'x' || c == 'p' || c == 'f') return c;
        return 0;
    case 1:
        g_key_state = (c == '[') ? 2 : (c == 'O') ? 3 : 0;   /* ESC <other> = Alt+key: dropped */
        return 0;
    case 2:
        if (c >= 0x40 && c <= 0x7e) g_key_state = 0;          /* final byte of the sequence */
        return 0;
    default:
        g_key_state = 0;                                      /* ESC O <x> */
        return 0;
    }
}

/*
 * Actions that interrupt power management ('p' restarts the daemon, 'f' pins
 * the clock) need a second press of the same key within ~3 s; any other
 * command cancels. The prompt shows on the status line.
 */
static int g_confirm_key = 0;
static long long g_confirm_deadline_ms = 0;      /* CLOCK_MONOTONIC: a suspend must expire it */

static long long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int ctl_confirm(int key, const char *prompt) {
    if (g_confirm_key == key && mono_ms() <= g_confirm_deadline_ms) { g_confirm_key = 0; return 1; }
    g_confirm_key = key;
    g_confirm_deadline_ms = mono_ms() + 3000;
    ctl_say(prompt);
    return 0;
}

static void handle_command(struct mon_data *d, int c) {
    if (c != 'p' && c != 'f') g_confirm_key = 0;
    switch (c) {
    case 'e': ctl_cycle_epp(d); break;
    case 'x': ctl_cycle_cx(d); break;
    case 'p':
        if (ctl_confirm('p', "p: restart powerd in the next mode - press p again within 3 s to confirm"))
            ctl_cycle_powerd(d);
        break;
    case 'f':
        if (ctl_confirm('f', "f: pin CPUs to the next lower frequency - press f again within 3 s to confirm"))
            ctl_cycle_freq(d);
        break;
    default: break;
    }
}

/* Minimum size the three-column layout is laid out for. */
#define MIN_W 80
#define MIN_H 24

/* Status line: the current message if there is one, else the key hint,
 * padded/truncated to width-1 so it can never wrap (a wrap on the last row
 * scrolls the whole screen). */
static void build_footer(char *out, size_t outsz, int width) {
    char line[256];
    if (g_ctl_msg_until > tick_count && g_ctl_msg[0])
        snprintf(line, sizeof(line), " %s", g_ctl_msg);
    else
        snprintf(line, sizeof(line), " q quit | e EPP | x Cx | f freq | p powerd | %s", VERSION);
    int w = width - 1;
    if (w < 0) w = 0;
    if ((size_t)w >= outsz) w = (int)outsz - 1;
    snprintf(out, outsz, "%-*.*s", w, w, line);
}

static void draw_too_small(void) {
    char m[96];
    int w = term_width - 1;
    if (w < 1) return;
    snprintf(m, sizeof(m), "Terminal too small: %dx%d (need %dx%d)", term_width, term_height, MIN_W, MIN_H);
    move_cursor(1, 1);
    printf("%-*.*s", w, w, m);
}

/* ============================ GPU helpers ============================ */
/*
 * drm-kmod (i915kms/amdgpu) runs on linuxkpi, which publishes Linux sysfs
 * attributes as *string* sysctls rooted at "sys": /sys/class/drm/card0/x is
 * sysctl sys.class.drm.card0.x (linux_compat.c linux_compat_init(),
 * sysfs.h sysfs_create_file()). Reads a decimal attribute; -1 on failure.
 */
static long read_lkpi_long(const char *name) {
    char buf[32];
    size_t sz = sizeof(buf) - 1;
    memset(buf, 0, sizeof(buf));
    if (sysctlbyname(name, buf, &sz, NULL, 0) != 0) return -1;
    char *end;
    errno = 0;
    long v = strtol(buf, &end, 10);
    if (end == buf || errno != 0 || v < 0) return -1;
    return v;
}

/*
 * Maps a vgapciN device to its drmN unit: the drm-kmod driver attaches to
 * the PCI device as newbus driver "drmn" (linux_pci.c), so
 * dev.drmn.N.%parent reads "vgapciN". Returns N, or -1 if no KMS driver has
 * attached to that PCI device.
 */
static int find_drm_unit(int pci_unit) {
    char name[48], parent[32], want[32];
    if (pci_unit < 0) return -1;
    snprintf(want, sizeof(want), "vgapci%d", pci_unit);
    for (int n = 0; n < 8; n++) {
        size_t sz = sizeof(parent);
        snprintf(name, sizeof(name), "dev.drmn.%d.%%parent", n);
        if (sysctlbyname(name, parent, &sz, NULL, 0) == 0 && strcmp(parent, want) == 0)
            return n;
    }
    return -1;
}

/*
 * Intel i915 frequency/throttle telemetry from the legacy per-card sysfs
 * attributes (i915 gt/intel_gt_sysfs_pm.c): gt_cur_freq_mhz (requested),
 * gt_act_freq_mhz (actual), gt_RP0_freq_mhz (hardware maximum) and
 * gt/gt0/throttle_reason_status. The DRM minor number (cardN) is taken to
 * equal the drmn unit; if cardN does not answer, the values stay unknown
 * (0 / -1) rather than borrowing another card's.
 */
static void read_intel_gpu(struct gpu_data *g, int drm_unit) {
    char name[96];
    long cur = -1;
    int card = drm_unit;
    if (card < 0) return;
    /* Only this GPU's own node: another card answering would put its
     * numbers on this row. An unreadable node leaves the values unknown. */
    snprintf(name, sizeof(name), "sys.class.drm.card%d.gt_cur_freq_mhz", card);
    cur = read_lkpi_long(name);
    if (cur < 0) return;
    g->freq_mhz = (double)cur;
    snprintf(name, sizeof(name), "sys.class.drm.card%d.gt_act_freq_mhz", card);
    long v = read_lkpi_long(name);
    if (v >= 0) g->freq_act_mhz = (double)v;
    snprintf(name, sizeof(name), "sys.class.drm.card%d.gt_RP0_freq_mhz", card);
    v = read_lkpi_long(name);
    if (v >= 0) g->freq_max_mhz = (double)v;
    snprintf(name, sizeof(name), "sys.class.drm.card%d.gt.gt0.throttle_reason_status", card);
    v = read_lkpi_long(name);
    if (v >= 0) g->throttled = v != 0;
}

/* ============================== Battery ============================== */
/*
 * Source: sys/dev/acpica/acpi_battery.c and acpiio.h (FreeBSD main).
 *  - hw.acpi.battery.{state,life} are int nodes whose handler calls
 *    acpi_battery_get_battinfo() and *ignores its return value*; the node
 *    exists once a battery driver attached (acpi_battery_init), so ENOENT
 *    means "no battery driver", while any other outcome is a sample.
 *  - acpi_battery_get_battinfo() resets the result to
 *    state = ACPI_BATT_STAT_NOT_PRESENT, cap = -1 whenever a _BST/_BIX
 *    call fails or returns invalid values ("If a battery is not installed,
 *    we sometimes get strange values"), e.g. while the embedded controller
 *    is busy right after the charger is plugged or unplugged.
 *  - ACPI_BATT_STAT_NOT_PRESENT is ACPI_BATT_STAT_BST_MASK = 0x7, i.e.
 *    DISCHARG|CHARGING|CRITICAL all set. It is a value, not a flag: testing
 *    (state & NOT_PRESENT) is true for any single bit, so a discharging (1),
 *    charging (2) or critical (4) battery was reported as "No battery".
 * So: compare the masked state for equality, and treat a NOT_PRESENT sample
 * or a failed read as transient for BAT_HOLD_CALLS calls (~3 s) after a good
 * one, showing the last good values meanwhile.
 */
#define BAT_HOLD_CALLS 30

static struct {
    int have_good;                 /* a valid battery sample has been seen */
    int misses;                    /* consecutive invalid samples since */
    int life;
    int state_bits;                /* last good hw.acpi.battery.state */
} g_bat;

static void battery_apply(struct mon_data *d, int bits, int life) {
    d->has_battery = 1;
    d->bat_life = life;
    if ((bits & ACPI_BATT_STAT_INVALID) == ACPI_BATT_STAT_INVALID) {
        strlcpy(d->bat_source, "AC Power", sizeof(d->bat_source));
        strlcpy(d->bat_state, "Invalid", sizeof(d->bat_state));
    } else if (bits & ACPI_BATT_STAT_CRITICAL) {
        strlcpy(d->bat_source, "Battery", sizeof(d->bat_source));
        strlcpy(d->bat_state, "Critical", sizeof(d->bat_state));
    } else if (bits & ACPI_BATT_STAT_DISCHARG) {
        strlcpy(d->bat_source, "Battery", sizeof(d->bat_source));
        strlcpy(d->bat_state, "Discharging", sizeof(d->bat_state));
    } else if (bits & ACPI_BATT_STAT_CHARGING) {
        strlcpy(d->bat_source, "AC Power", sizeof(d->bat_source));
        strlcpy(d->bat_state, "Charging", sizeof(d->bat_state));
    } else {
        strlcpy(d->bat_source, "AC Power", sizeof(d->bat_source));
        strlcpy(d->bat_state, life >= 100 ? "Full" : "Idle", sizeof(d->bat_state));
    }
}

static void battery_absent(struct mon_data *d) {
    d->has_battery = 0;
    d->bat_life = -1;
    strlcpy(d->bat_source, "AC Power", sizeof(d->bat_source));
    strlcpy(d->bat_state, "No battery", sizeof(d->bat_state));
}

static void battery_update(struct mon_data *d) {
    int bits = 0, life = -1, have_state, have_life, nodes_absent, state_enoent;
    size_t sz = sizeof(bits);

    have_state = sysctlbyname("hw.acpi.battery.state", &bits, &sz, NULL, 0) == 0;
    state_enoent = !have_state && errno == ENOENT;
    nodes_absent = state_enoent;
    sz = sizeof(life);
    have_life = sysctlbyname("hw.acpi.battery.life", &life, &sz, NULL, 0) == 0;
    if (!have_life) { if (errno != ENOENT) nodes_absent = 0; life = -1; }
    else if (life < 0 || life > 100) life = -1;      /* cap -1 = unknown */
    if (nodes_absent && have_life) nodes_absent = 0; /* state node alone missing: use life */

    if (nodes_absent) {                  /* really no battery driver: no hold */
        g_bat.have_good = 0; g_bat.misses = 0;
        battery_absent(d);
        return;
    }

    if (have_state && (bits & ACPI_BATT_STAT_BST_MASK) != ACPI_BATT_STAT_NOT_PRESENT) {
        /* A real sample. An unknown percentage keeps the last known one. */
        if (life < 0 && g_bat.have_good) life = g_bat.life;
        g_bat.have_good = 1; g_bat.misses = 0;
        g_bat.life = life; g_bat.state_bits = bits;
        battery_apply(d, bits, life);
        return;
    }

    if (!have_state && have_life && life >= 0 && (state_enoent || !g_bat.have_good)) {
        /* Fallback when the state node does not exist (or was never read):
         * the AC line says whether it is charging or being drained. A
         * transient failure of an existing node falls through to the hold
         * below so the last good state (even Critical) is kept. */
        int ac = d->acline;
        g_bat.have_good = 1; g_bat.misses = 0; g_bat.life = life;
        g_bat.state_bits = ac == 1 ? (life >= 100 ? 0 : ACPI_BATT_STAT_CHARGING) : ACPI_BATT_STAT_DISCHARG;
        battery_apply(d, g_bat.state_bits, life);
        return;
    }

    /* NOT_PRESENT sample or failed read: transient until proven otherwise. */
    if (g_bat.have_good && ++g_bat.misses <= BAT_HOLD_CALLS) {
        if (have_life && life >= 0) g_bat.life = life;        /* fresher percentage, same state */
        battery_apply(d, g_bat.state_bits, g_bat.life);      /* keep the last good values */
        return;
    }
    g_bat.have_good = 0;
    battery_absent(d);
}

/* ============================ Data gathering ============================ */
/*
 * Refreshes every field of `d` for one render tick. Cheap sysctl(3)
 * reads happen every tick; expensive operations (pkg counts, PCI scan,
 * home-directory executable counts, GPU/swap/disk enumeration) are
 * cached in function-local statics and refreshed only every N ticks or
 * on the first call, to keep the render loop responsive. `d` is a
 * single long-lived instance reused every tick, not reallocated, so
 * fields that a given refresh path skips simply retain their previous
 * value rather than being reset.
 */
void gather_data(struct mon_data *d) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    strftime(d->time_str, sizeof(d->time_str), "%H:%M:%S", t);
    strftime(d->date_str, sizeof(d->date_str), "%Y-%m-%d", t);
    gethostname(d->host, sizeof(d->host));
    d->host[sizeof(d->host) - 1] = '\0';
    sanitize_str(d->host);

    struct timeval boottime; size_t size = sizeof(boottime);
    if (sysctlbyname("kern.boottime", &boottime, &size, NULL, 0) == 0) {
        long upt = now - boottime.tv_sec;
        snprintf(d->uptime_str, sizeof(d->uptime_str), "%ldh %ldm", upt / 3600, (upt % 3600) / 60);
    }
    getloadavg(d->load, 3);

    static char cpu_brand[256] = "";
    if (cpu_brand[0] == '\0') {
#if MONBSD_X86
        u_int regs[4]; do_cpuid(0x80000000, regs);
        if (regs[0] >= 0x80000004) {
            uint32_t *brand = (uint32_t *)cpu_brand;
            do_cpuid(0x80000002, regs); brand[0] = regs[0]; brand[1] = regs[1]; brand[2] = regs[2]; brand[3] = regs[3];
            do_cpuid(0x80000003, regs); brand[4] = regs[0]; brand[5] = regs[1]; brand[6] = regs[2]; brand[7] = regs[3];
            do_cpuid(0x80000004, regs); brand[8] = regs[0]; brand[9] = regs[1]; brand[10] = regs[2]; brand[11] = regs[3];
            cpu_brand[48] = '\0';
        } else {
            size = sizeof(cpu_brand); sysctlbyname("hw.model", cpu_brand, &size, NULL, 0);
        }
#else
        size = sizeof(cpu_brand); sysctlbyname("hw.model", cpu_brand, &size, NULL, 0);
#endif
    }
    strlcpy(d->cpu_model, cpu_brand, sizeof(d->cpu_model));
    sanitize_str(d->cpu_model);

    /*
     * dev.cpu.0.freq is CTLFLAG_NEEDGIANT in kern_cpu.c and, with
     * hwpstate_intel(4) (Intel HWP), UNCACHED: every read runs
     * cpu_est_clockrate(), which binds to the CPU and busy-waits ~1 ms with
     * interrupts disabled. Read it only on the ticks that consume it.
     */
    if (tick_count % 5 == 0) {
        int freq; size = sizeof(freq);
        if (sysctlbyname("dev.cpu.0.freq", &freq, &size, NULL, 0) == 0) {
            uint64_t tsc_freq = 0; size_t tsc_sz = sizeof(tsc_freq);
            sysctlbyname("machdep.tsc_freq", &tsc_freq, &tsc_sz, NULL, 0);
            double base_mhz = tsc_freq > 0 ? (double)tsc_freq / 1000000.0 : (double)freq;

            double new_live = direct_cpu_live_freq((double)freq, base_mhz);
            if (d->live_freq_mhz > 0) d->freq_trend = (new_live > d->live_freq_mhz ? 1 : (new_live < d->live_freq_mhz ? -1 : 0));
            d->live_freq_mhz = new_live;
            if (tick_count % 10 == 0) d->cpu_freq_ghz = freq / 1000.0;
        }
    }

    int ncpu = 0; size = sizeof(ncpu);
    if (sysctlbyname("kern.smp.cpus", &ncpu, &size, NULL, 0) != 0 || ncpu <= 0)
        ncpu = direct_cpu_cores();   /* x86 fallback; returns >= 1 */
    d->cpu_threads = ncpu;

    static int hw_initialized = 0;
    static long long cached_mem_total = 0;
    static int cached_pagesize = 0;

    if (!hw_initialized) {
        size = sizeof(cached_mem_total); sysctlbyname("hw.physmem", &cached_mem_total, &size, NULL, 0);
        size = sizeof(cached_pagesize); sysctlbyname("hw.pagesize", &cached_pagesize, &size, NULL, 0);
        hw_initialized = 1;
    }

    d->mem_total = cached_mem_total;
    unsigned int active = 0, wire = 0, v_free = 0;
    int pagesize = cached_pagesize;
    size = sizeof(active); sysctlbyname("vm.stats.vm.v_active_count", &active, &size, NULL, 0);
    size = sizeof(wire); sysctlbyname("vm.stats.vm.v_wire_count", &wire, &size, NULL, 0);
    size = sizeof(v_free); sysctlbyname("vm.stats.vm.v_free_count", &v_free, &size, NULL, 0);
    /* Widen to long long before adding to avoid unsigned-int wraparound
     * on systems with an extreme page count, then guard mem_total==0
     * (e.g. hw.physmem sysctl failed) to avoid a divide-by-zero. */
    d->mem_used = ((long long)active + (long long)wire) * pagesize;
    d->mem_usage = (d->mem_total > 0) ? (100.0 * d->mem_used / d->mem_total) : 0.0;

    static int pkg_ticks = 0;
    if (pkg_ticks-- <= 0) {
        pkg_ticks = 600;

        if (__atomic_load_n(&g_pkg_thread_running, __ATOMIC_ACQUIRE) == 0) {
            __atomic_store_n(&g_pkg_thread_running, 1, __ATOMIC_RELEASE);
            pthread_t t;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&t, &attr, update_pkg_counts_thread, NULL) != 0) {
                __atomic_store_n(&g_pkg_thread_running, 0, __ATOMIC_RELEASE);
            }
            pthread_attr_destroy(&attr);
        }
    }

    static int soft_ticks = 0;
    if (soft_ticks-- <= 0) {
        soft_ticks = 10;

        d->linux_count = 0;
        DIR *dir = opendir("/compat/linux/usr/bin");
        if (dir) { struct dirent *e; while ((e = readdir(dir))) if (e->d_name[0] != '.') d->linux_count++; closedir(dir); }

        /* PCI topology changes only on hot-plug (Thunderbolt/USB4, ExpressCard):
         * rescan every ~100 soft ticks, keep the last good answer on failure. */
        static int cached_pci_count = -1, cached_pcie = -1, cached_aspm = -1;
        static int pci_ticks = 0;
        if (pci_ticks-- <= 0) {
            int pcie = -1, aspm = -1;
            int n = pci_scan(&pcie, &aspm);
            if (n >= 0) {
                cached_pci_count = n; cached_pcie = pcie; cached_aspm = aspm;
            } else {
                int fb = pciconf_pci_count();   /* count only: no PCIe detail */
                if (fb >= 0) { cached_pci_count = fb; cached_pcie = cached_aspm = -1; }
            }
            pci_ticks = 100;
        }
        d->pci_device_count = cached_pci_count;
        d->pcie_device_count = cached_pcie;
        d->pcie_aspm_count = cached_aspm;

        static int cached_user_bin_count = -1;
        if (cached_user_bin_count == -1 || tick_count % 100 == 0) {
            int current_user_bin_count = 0;
            if (d->home_dir[0]) {
                char probe[MAXPATHLEN];
                snprintf(probe, sizeof(probe), "%s/.local/bin", d->home_dir);
                current_user_bin_count += count_dir_executables(probe);
                snprintf(probe, sizeof(probe), "%s/bin", d->home_dir);
                current_user_bin_count += count_dir_executables(probe);
                snprintf(probe, sizeof(probe), "%s/local/bin", d->home_dir);
                current_user_bin_count += count_dir_executables(probe);
            }
            cached_user_bin_count = current_user_bin_count;
        }
        d->user_bin_count = cached_user_bin_count;
    }

    d->pkg_count = __atomic_load_n(&g_pkg_count, __ATOMIC_RELAXED);
    d->ports_count = __atomic_load_n(&g_ports_count, __ATOMIC_RELAXED);

    static int thermal_ticks = 0;
    if (thermal_ticks-- <= 0) {
        thermal_ticks = 4;   /* every 5th tick (~500 ms) */
        read_thermal_zone(d);
        d->cpu_temp = direct_cpu_temp(d->cpu_threads, d->tz_temp, d->cpu_temp_src, sizeof(d->cpu_temp_src));
        read_coretemp_info(d);
        derive_thermal_state(d);
    }

    int itmp; size = sizeof(itmp);
    if (sysctlbyname("dev.acpi_ibm.0.fan_speed", &itmp, &size, NULL, 0) != 0)
        if (sysctlbyname("dev.aibs.0.fan0.speed", &itmp, &size, NULL, 0) != 0) itmp = -1;
    if (itmp >= 0) snprintf(d->fan_status, sizeof(d->fan_status), "%d RPM", itmp);
    else strlcpy(d->fan_status, "No sensor detected", sizeof(d->fan_status));

    size = sizeof(d->cx_lowest);
    if (sysctlbyname("hw.acpi.cpu.cx_lowest", d->cx_lowest, &size, NULL, 0) != 0) strlcpy(d->cx_lowest, "N/A", sizeof(d->cx_lowest));
    sanitize_str(d->cx_lowest);
    size = sizeof(d->cx_usage);
    if (sysctlbyname("dev.cpu.0.cx_usage", d->cx_usage, &size, NULL, 0) != 0) strlcpy(d->cx_usage, "N/A", sizeof(d->cx_usage));
    sanitize_str(d->cx_usage);

    static int cached_powerd = 0;
    static int cached_powerdxx = 0;
    static pid_t cached_pdpid = 0;

    if (tick_count % 20 == 0 || g_pd_rescan) {
        g_pd_rescan = 0;
        /* Name-exact process scan via the kern.proc sysctl: unprivileged
         * under the default security.bsd.see_other_uids=1, immune to pidfile
         * permissions and PID recycling, and matches only "powerd",
         * "powerd++" and "powerdxx" exactly. */
        int mib[3];
        size_t len;
        struct kinfo_proc *kp;

        mib[0] = CTL_KERN;
        mib[1] = KERN_PROC;
        mib[2] = KERN_PROC_ALL;

        if (sysctl(mib, 3, NULL, &len, NULL, 0) == 0) {
            len = len * 4 / 3; /* Allocate extra buffer to prevent race conditions */
            kp = malloc(len);
            if (kp != NULL) {
                if (sysctl(mib, 3, kp, &len, NULL, 0) == 0) {
                    int found_powerd = 0;
                    int found_powerdxx = 0;
                    int nfound = 0;
                    pid_t fpid = 0;
                    int nproc = len / sizeof(struct kinfo_proc);
                    for (int i = 0; i < nproc; i++) {
                        int kind = power_daemon_kind(kp[i].ki_comm);
                        if (kind == 1) found_powerd = 1;
                        else if (kind == 2) found_powerdxx = 1;
                        if (kind != 0) { nfound++; fpid = kp[i].ki_pid; }
                    }
                    cached_powerd = found_powerd;
                    cached_powerdxx = found_powerdxx;
                    cached_pdpid = nfound == 1 ? fpid : 0;
                }
                free(kp);
            }
        }
    }

    d->powerd_running = cached_powerd;
    d->powerdxx_running = cached_powerdxx;
    d->powerd_pid = cached_pdpid;

    /* AC line: the same source powerd(8)/powerd++ poll (hw.acpi.acline). */
    size = sizeof(itmp);
    if (sysctlbyname("hw.acpi.acline", &itmp, &size, NULL, 0) == 0) d->acline = itmp != 0;
    else d->acline = -1;

    /* cpufreq(4) control plane: which driver owns dev.cpu.0.freq and, for the
     * hardware-managed drivers, the energy/performance preference hint.
     * Changes only on driver (un)load, so poll rarely. */
    if (tick_count % 50 == 0) read_cpufreq_policy(d);   /* changes only on driver (un)load */

    battery_update(d);

    if (tick_count % 50 == 0) {   /* changes only when a cpufreq driver (un)loads */
        size = sizeof(d->freq_levels);
        if (sysctlbyname("dev.cpu.0.freq_levels", d->freq_levels, &size, NULL, 0) == 0) {
            sanitize_str(d->freq_levels);
            /* kern_cpu.c reports "0" for a driver that offers no settable levels */
            if (strcmp(d->freq_levels, "0") == 0) d->freq_levels[0] = '\0';
        } else {
            strlcpy(d->freq_levels, "?", sizeof(d->freq_levels));   /* read failed: no cpufreq at all */
        }
    }

    {
        static struct gpu_info_cache {
            char model[128];
            int is_nvidia;
            int is_intel;
            int pci_unit;        /* vgapciN unit, -1 if no vgapci driver attached */
            int drm_unit;        /* drmnN unit, -1 while no KMS driver is attached */
            struct gpu_data tele;   /* last Intel telemetry sample */
        } g_cache[MAX_GPUS];
        static int g_cached_count = 0;
        static int g_init = 0;

        if (!g_init) {
            pid_t p_pid;
            char *pciconf_argv[] = {"pciconf", "-lv", NULL};
            FILE *fp = popen_safe("/usr/sbin/pciconf", pciconf_argv, &p_pid);
            if (fp) {
                char line[256];
                int in_gpu = 0;
                int pending_nvidia = 0, pending_intel = 0, pending_unit = -1;
                while (fgets(line, sizeof(line), fp)) {
                    if (strstr(line, "class=0x03")) {
                        in_gpu = 1;
                        pending_nvidia = pending_intel = 0;
                        /* header is "vgapci0@pci0:0:2:0:" - unit follows the name */
                        pending_unit = strncmp(line, "vgapci", 6) == 0 ? atoi(line + 6) : -1;
                        continue;
                    }
                    if (in_gpu && line[0] != ' ' && line[0] != '\t') {
                        in_gpu = 0;
                        pending_nvidia = pending_intel = 0;
                    }
                    if (!in_gpu) continue;
                    if (strstr(line, "vendor") && strstr(line, "=")) {
                        if (strstr(line, "NVIDIA") || strstr(line, "nvidia"))
                            pending_nvidia = 1;
                        if (strstr(line, "Intel"))
                            pending_intel = 1;
                    }
                    if (strstr(line, "device") && strstr(line, "=") && g_cached_count < MAX_GPUS) {
                        char *start = strchr(line, '\'');
                        if (start) {
                            char *end = strchr(start + 1, '\'');
                            if (end) {
                                *end = '\0';
                                strlcpy(g_cache[g_cached_count].model, start + 1, sizeof(g_cache[g_cached_count].model));
                                sanitize_str(g_cache[g_cached_count].model);
                                g_cache[g_cached_count].is_nvidia = pending_nvidia ||
                                    (strstr(g_cache[g_cached_count].model, "NVIDIA") != NULL) ||
                                    (strstr(g_cache[g_cached_count].model, "GeForce") != NULL) ||
                                    (strstr(g_cache[g_cached_count].model, "Quadro") != NULL) ||
                                    (strstr(g_cache[g_cached_count].model, "Tesla") != NULL);
                                g_cache[g_cached_count].is_intel = pending_intel && !g_cache[g_cached_count].is_nvidia;
                                g_cache[g_cached_count].pci_unit = pending_unit;
                                g_cache[g_cached_count].drm_unit = -1;
                                g_cached_count++;
                                in_gpu = 0;
                                pending_nvidia = pending_intel = 0;
                            }
                        }
                    }
                }
                if (pclose_safe(fp, p_pid) != 0)
                    g_cached_count = 0;   /* discard partial scan on failure */
            }
            g_init = 1;
        }
        d->gpu_count = g_cached_count;

        for (int i = 0; i < d->gpu_count; i++) {
            strlcpy(d->gpus[i].model, g_cache[i].model, sizeof(d->gpus[i].model));
            d->gpus[i].active = 1;
            d->gpus[i].freq_mhz = 0; d->gpus[i].temp_c = -1;
            d->gpus[i].freq_act_mhz = 0; d->gpus[i].freq_max_mhz = 0; d->gpus[i].throttled = -1;
            d->gpus[i].util_pct = -1; d->gpus[i].vram_used_mib = -1; d->gpus[i].vram_total_mib = -1;
            d->gpus[i].kms = 0;
        }

        int have_nvidia = 0;
        for (int i = 0; i < d->gpu_count; i++)
            if (g_cache[i].is_nvidia) { have_nvidia = 1; break; }

        if (have_nvidia && tick_count % 5 == 0 &&
            __atomic_load_n(&g_nv_thread_running, __ATOMIC_ACQUIRE) == 0) {
            __atomic_store_n(&g_nv_thread_running, 1, __ATOMIC_RELEASE);
            pthread_t t;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&t, &attr, update_nvidia_thread, NULL) != 0) {
                __atomic_store_n(&g_nv_thread_running, 0, __ATOMIC_RELEASE);
            }
            pthread_attr_destroy(&attr);
        }

        if (__atomic_load_n(&g_nv_samples_ready, __ATOMIC_ACQUIRE)) {
            struct nv_sample samples[MAX_GPUS];
            unsigned int sample_tick;
            pthread_mutex_lock(&g_nv_samples_mutex);
            memcpy(samples, g_nv_samples, sizeof(samples));
            sample_tick = g_nv_samples_tick;
            pthread_mutex_unlock(&g_nv_samples_mutex);
            if (tick_count - sample_tick <= 10) {
                int nv_line = 0;
                for (int i = 0; i < d->gpu_count; i++) {
                    if (!g_cache[i].is_nvidia) continue;
                    if (nv_line < MAX_GPUS && samples[nv_line].valid) {
                        d->gpus[i].util_pct = samples[nv_line].util;
                        d->gpus[i].vram_used_mib = samples[nv_line].mem_used;
                        d->gpus[i].vram_total_mib = samples[nv_line].mem_total;
                        d->gpus[i].temp_c = samples[nv_line].temp;
                    }
                    nv_line++;
                }
            }
        }

        for (int i = 0; i < d->gpu_count; i++) {
            if (g_cache[i].is_nvidia) {
                if (d->gpus[i].util_pct < 0) {
                    char sysnode[64]; int gtemp; size_t sz = sizeof(gtemp);
                    int nv_idx = 0;
                    for (int j = 0; j < i; j++)
                        if (g_cache[j].is_nvidia) nv_idx++;
                    snprintf(sysnode, sizeof(sysnode), "dev.nvidia.%d.temperature", nv_idx);
                    if (sysctlbyname(sysnode, &gtemp, &sz, NULL, 0) == 0) d->gpus[i].temp_c = gtemp;
                }
            } else {
                /* The KMS driver (i915kms/amdgpu) may be kldloaded after
                 * monbsd starts, so keep looking until it shows up. */
                if ((g_cache[i].drm_unit < 0 && tick_count % 5 == 0) ||
                    (g_cache[i].drm_unit >= 0 && tick_count % 50 == 0))      /* also notice a detach */
                    g_cache[i].drm_unit = find_drm_unit(g_cache[i].pci_unit);
                d->gpus[i].kms = g_cache[i].drm_unit >= 0;
                if (g_cache[i].is_intel && tick_count % 5 == 0) {
                    memset(&g_cache[i].tele, 0, sizeof(g_cache[i].tele));
                    g_cache[i].tele.throttled = -1;
                    if (g_cache[i].drm_unit >= 0)
                        read_intel_gpu(&g_cache[i].tele, g_cache[i].drm_unit);
                }
                if (g_cache[i].is_intel) {
                    d->gpus[i].freq_mhz = g_cache[i].tele.freq_mhz;
                    d->gpus[i].freq_act_mhz = g_cache[i].tele.freq_act_mhz;
                    d->gpus[i].freq_max_mhz = g_cache[i].tele.freq_max_mhz;
                    d->gpus[i].throttled = g_cache[i].tele.throttled;
                }
            }
        }
    }

    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    long cp_time[CPUSTATES] = {0}; size = sizeof(cp_time); sysctlbyname("kern.cp_time", cp_time, &size, NULL, 0);
    
    int ifc = 0; size = sizeof(ifc); sysctlbyname("net.link.generic.system.ifcount", &ifc, &size, NULL, 0);
    d->if_count = 0;

    static struct ifaddrs *cached_ifaddr = NULL;
    if (cached_ifaddr == NULL || tick_count % 50 == 0) {
        if (cached_ifaddr != NULL) {
            freeifaddrs(cached_ifaddr);
            cached_ifaddr = NULL;
        }
        if (getifaddrs(&cached_ifaddr) == -1) {
            cached_ifaddr = NULL;
        }
    }
    struct ifaddrs *ifaddr = cached_ifaddr;

    for (int i = 1; i <= ifc && d->if_count < MAX_NET_IF; i++) {
        int mib[6] = {CTL_NET, PF_LINK, NETLINK_GENERIC, IFMIB_IFDATA, i, IFDATA_GENERAL};
        struct ifmibdata ifmd; size = sizeof(ifmd);
        if (sysctl(mib, 6, &ifmd, &size, NULL, 0) == 0) {
            if (strcmp(ifmd.ifmd_name, "lo0") == 0) continue;
            if (ifmd.ifmd_data.ifi_link_state != LINK_STATE_UP) continue;
            char ip_buf[INET_ADDRSTRLEN];
            get_ip_address(ifaddr, ifmd.ifmd_name, ip_buf, sizeof(ip_buf));
            if (strcmp(ip_buf, "Unknown") == 0) continue;
            strlcpy(d->ifaces[d->if_count].name, ifmd.ifmd_name, sizeof(d->ifaces[d->if_count].name));
            strlcpy(d->ifaces[d->if_count].ip, ip_buf, sizeof(d->ifaces[d->if_count].ip));
            d->ifaces[d->if_count].total_rx_gb = ifmd.ifmd_data.ifi_ibytes / (1024.0*1024.0*1024.0);
            d->ifaces[d->if_count].total_tx_gb = ifmd.ifmd_data.ifi_obytes / (1024.0*1024.0*1024.0);
            d->ifaces[d->if_count].is_wifi = (strncmp(ifmd.ifmd_name, "wlan", 4) == 0);
            d->ifaces[d->if_count].active = 1;
            
            int oidx = (hist_idx + 1) % HISTORY_SIZE;
            if (history[oidx].valid) {
                double dt = (ts.tv_sec - history[oidx].ts.tv_sec) + (ts.tv_nsec - history[oidx].ts.tv_nsec) / 1e9;
                if (dt > 0.1) {
                    for(int h=0; h<history[oidx].if_count; h++) {
                        if (strcmp(history[oidx].ifaces[h].name, ifmd.ifmd_name) == 0) {
                            d->ifaces[d->if_count].rx_rate_kb = (ifmd.ifmd_data.ifi_ibytes - history[oidx].ifaces[h].rx) / 1024.0 / dt;
                            d->ifaces[d->if_count].tx_rate_kb = (ifmd.ifmd_data.ifi_obytes - history[oidx].ifaces[h].tx) / 1024.0 / dt;
                            break;
                        }
                    }
                }
            }
            d->if_count++;
        }
    }

    int oidx = (hist_idx + 1) % HISTORY_SIZE;
    if (history[oidx].valid && tick_count % 10 == 0) {
        double dt = (ts.tv_sec - history[oidx].ts.tv_sec) + (ts.tv_nsec - history[oidx].ts.tv_nsec) / 1e9;
        if (dt > 0.1) {
            long tot = 0, ltot = 0; for (int i = 0; i < CPUSTATES; i++) { tot += cp_time[i]; ltot += history[oidx].cp_time[i]; }
            if (tot > ltot) d->cpu_usage = 100.0 * (1.0 - (double)(cp_time[CP_IDLE] - history[oidx].cp_time[CP_IDLE]) / (tot - ltot));
        }
    }

    memcpy(history[hist_idx].cp_time, cp_time, sizeof(cp_time));
    history[hist_idx].if_count = d->if_count;
    for(int h=0; h<d->if_count; h++) {
        strlcpy(history[hist_idx].ifaces[h].name, d->ifaces[h].name, sizeof(history[hist_idx].ifaces[h].name));
        history[hist_idx].ifaces[h].rx = (long long)(d->ifaces[h].total_rx_gb * 1024.0 * 1024.0 * 1024.0);
        history[hist_idx].ifaces[h].tx = (long long)(d->ifaces[h].total_tx_gb * 1024.0 * 1024.0 * 1024.0);
    }
    history[hist_idx].ts = ts; history[hist_idx].valid = 1; hist_idx = (hist_idx + 1) % HISTORY_SIZE;

    static long long cached_swap_total = 0, cached_swap_used = 0;
    static int swap_init = 0;
    if (!swap_init || tick_count % 50 == 0) {
        pid_t swapinfo_pid;
        char *swapinfo_argv[] = {"swapinfo", "-k", NULL};
        FILE *fsw = popen_safe("/usr/sbin/swapinfo", swapinfo_argv, &swapinfo_pid);
        if (fsw) {
            char line[1024];
            long long total = 0, used = 0;
            if (fgets(line, sizeof(line), fsw)) { // skip header
                while (fgets(line, sizeof(line), fsw)) {
                    if (strncasecmp(line, "Total", 5) == 0) continue;
                    char device[64];
                    long long t, u;
                    if (sscanf(line, "%63s %lld %lld", device, &t, &u) == 3) {
                        total += t * 1024;
                        used += u * 1024;
                    }
                }
            }
            if (pclose_safe(fsw, swapinfo_pid) != -1) {
                cached_swap_total = total;
                cached_swap_used = used;
            }
        }
        swap_init = 1;
    }
    d->swap_total = cached_swap_total; d->swap_used = cached_swap_used;

    d->swap_usage = (d->swap_total > 0) ? (100.0 * d->swap_used / d->swap_total) : 0;

    static struct disk_entry cached_disks[MAX_DISKS];
    static int cached_disk_count = 0;
    static int disk_init = 0;

    if (!disk_init || tick_count % 50 == 0) {
        cached_disk_count = 0;
        int nfs = getfsstat(NULL, 0, MNT_NOWAIT);
        if (nfs > 0 && (size_t)nfs <= SIZE_MAX / sizeof(struct statfs)) {
            struct statfs *fs = malloc(sizeof(struct statfs) * (size_t)nfs);
            if (fs != NULL) {
                nfs = getfsstat(fs, sizeof(struct statfs) * (size_t)nfs, MNT_NOWAIT);
                if (nfs < 0) nfs = 0;
                const char *targets[] = {"/", "/boot/efi", "/tmp", "/zroot", d->home_path};
                for (int j = 0; j < 5; j++) {
                    if (targets[j][0] == '\0') continue;
                    int dup = 0;
                    for (int k = 0; k < j; k++)
                        if (strcmp(targets[j], targets[k]) == 0) { dup = 1; break; }
                    if (dup) continue;
                    for (int i = 0; i < nfs && cached_disk_count < MAX_DISKS; i++) {
                        if (strcmp(fs[i].f_mntonname, targets[j]) == 0) {
                            if (fs[i].f_blocks > 0) {
                                strlcpy(cached_disks[cached_disk_count].mount, fs[i].f_mntonname, sizeof(cached_disks[cached_disk_count].mount));
                                cached_disks[cached_disk_count].total_bytes = (long long)fs[i].f_blocks * fs[i].f_bsize;
                                cached_disks[cached_disk_count].used_bytes = (long long)(fs[i].f_blocks - fs[i].f_bfree) * fs[i].f_bsize;
                                cached_disks[cached_disk_count].usage = 100.0 * cached_disks[cached_disk_count].used_bytes / cached_disks[cached_disk_count].total_bytes;
                                cached_disk_count++;
                            }
                            break;
                        }
                    }
                }
                free(fs);
            }
        }
        disk_init = 1;
    }

    d->disk_count = cached_disk_count;
    for (int i = 0; i < d->disk_count; i++) {
        strlcpy(d->disks[i].mount, cached_disks[i].mount, sizeof(d->disks[i].mount));
        d->disks[i].total_bytes = cached_disks[i].total_bytes;
        d->disks[i].used_bytes = cached_disks[i].used_bytes;
        d->disks[i].usage = cached_disks[i].usage;
    }
}

/* ============================== Rendering ============================== */
/*
 * The draw_box/print_val/print_bar/render_*_box functions below are pure output: they
 * only read from `struct mon_data *d` and write ANSI escape sequences
 * to stdout, never allocating or mutating shared state. Every helper
 * takes an explicit width/height and clips its output to it (see the
 * `w < N` / `r < box_bot` guards throughout), so a too-small terminal
 * degrades to fewer visible rows rather than misrendering.
 */
void draw_box(int y, int x, int h, int w, const char *title) {
    if (w < 5) return;
    int tlen = strlen(title); if (tlen > w - 6) tlen = w - 6;
    move_cursor(y, x); printf("┌─ %.*s ", tlen, title); for (int i = 0; i < w - 5 - tlen; i++) printf("─"); printf("┐");
    for (int i = 1; i < h - 1; i++) { move_cursor(y + i, x); printf("│"); move_cursor(y + i, x + w - 1); printf("│"); }
    move_cursor(y + h - 1, x); printf("└"); for (int i = 0; i < w - 2; i++) printf("─"); printf("┘");
}

void print_val(int y, int x, int w, const char *lbl, const char *val) {
    if (w < 5 || y < 1) return;
    move_cursor(y, x);
    set_color(37);
    int lbl_len = strlen(lbl);
    if (lbl_len > w - 6) lbl_len = w - 6;
    if (lbl_len < 0) lbl_len = 0;
    printf("%.*s", lbl_len, lbl); reset_color();
    int avail = w - lbl_len - 1;
    if (avail <= 0) return;
    int vlen = strlen(val);
    if (vlen > avail - 1) {
        if (avail >= 4) printf(" %*.*s..", avail - 3, avail - 3, val);
        else printf(" %.*s", avail - 1, val);
    } else {
        printf("%*s ", avail, val);
    }
}

void print_bar(int y, int x, int w, double pct, const char *lbl) {
    if (w < 15 || y < 1) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    move_cursor(y, x); set_color(37); 
    int lbl_len = strlen(lbl); if (lbl_len > w / 2) lbl_len = w / 2;
    printf("%.*s ", lbl_len, lbl); reset_color();
    int bar_w = w - lbl_len - 10;
    if (bar_w < 5) bar_w = 5;
    printf("[");
    int filled = (int)(pct / 100.0 * bar_w);
    set_color(pct > 80 ? 31 : (pct > 50 ? 33 : 32));
    for (int i = 0; i < filled; i++) printf("█");
    reset_color();
    for (int i = 0; i < bar_w - filled; i++) printf("░");
    printf("] %5.1f%%", pct);
}

static void render_system_box(struct mon_data *d, int box_top, int box_bot, int h, int col_w) {
    draw_box(box_top, 1, h, col_w, "SYSTEM");
    char buf[256];
    int r = box_top + 2;

    print_val(r++, 3, col_w - 4, "Time:", d->time_str);
    print_val(r++, 3, col_w - 4, "Date:", d->date_str);
    print_val(r++, 3, col_w - 4, "Host:", d->host);
    print_val(r++, 3, col_w - 4, "Uptime:", d->uptime_str);
    snprintf(buf, sizeof(buf), "%.2f %.2f %.2f", d->load[0], d->load[1], d->load[2]);
    print_val(r++, 3, col_w - 4, "Load:", buf);
    r++;
    if (r < box_bot) draw_heading(r++, 3, col_w - 4, 36, "CPU");
    if (r < box_bot) draw_heading(r++, 3, col_w - 4, 0, d->cpu_model);
    snprintf(buf, sizeof(buf), "%.2f GHz", d->cpu_freq_ghz);
    if (r < box_bot) print_val(r++, 3, col_w - 4, "Frequency:", buf);
    snprintf(buf, sizeof(buf), "%d", d->cpu_threads);
    if (r < box_bot) print_val(r++, 3, col_w - 4, "Threads:", buf);
    if (r < box_bot) print_bar(r++, 3, col_w - 4, d->cpu_usage, "Usage");
    r++;
    if (r < box_bot) draw_heading(r++, 3, col_w - 4, 36, "MEMORY");
    snprintf(buf, sizeof(buf), "%.2f GB", d->mem_total / (1024.0*1024.0*1024.0));
    if (r < box_bot) print_val(r++, 3, col_w - 4, "Total:", buf);
    snprintf(buf, sizeof(buf), "%.2f GB", d->mem_used / (1024.0*1024.0*1024.0));
    if (r < box_bot) print_val(r++, 3, col_w - 4, "Used:", buf);
    if (r < box_bot) print_bar(r++, 3, col_w - 4, d->mem_usage, "Usage");
    r++;
    if (r < box_bot) draw_heading(r++, 3, col_w - 4, 36, "SOFTWARE & BUS");
    if (d->pci_device_count >= 0) snprintf(buf, sizeof(buf), "%d devices", d->pci_device_count);
    else strlcpy(buf, "N/A", sizeof(buf));
    if (r < box_bot) print_val(r++, 3, col_w - 4, "PCI Devices:", buf);
    if (d->pcie_device_count >= 0)
        snprintf(buf, sizeof(buf), "%d (ASPM on: %d)", d->pcie_device_count, d->pcie_aspm_count);
    else
        strlcpy(buf, "N/A (needs root)", sizeof(buf));
    if (d->pci_device_count >= 0 && r < box_bot) print_val(r++, 3, col_w - 4, "PCIe Links:", buf);
    if (g_privileged_note_visible && r < box_bot) print_val(r++, 3, col_w - 4, "Note:", g_privileged_note);
    if (d->pkg_count >= 0) snprintf(buf, sizeof(buf), "%d installed", d->pkg_count);
    else strlcpy(buf, "N/A", sizeof(buf));
    if (r < box_bot) print_val(r++, 3, col_w - 4, "pkg Packages:", buf);
    if (d->ports_count >= 0) snprintf(buf, sizeof(buf), "%d built", d->ports_count);
    else strlcpy(buf, "N/A", sizeof(buf));
    if (r < box_bot) print_val(r++, 3, col_w - 4, "Ports:", buf);
    snprintf(buf, sizeof(buf), "%d program(s)", d->linux_count);
    if (r < box_bot) print_val(r++, 3, col_w - 4, "Linux Compat:", buf);
    if (d->user_bin_count > 0 && r < box_bot) {
        snprintf(buf, sizeof(buf), "%d program(s)", d->user_bin_count);
        print_val(r++, 3, col_w - 4, "User Binaries:", buf);
    }
}

static void render_thermal_power_box(struct mon_data *d, int box_top, int box_bot, int h, int col_w) {
    int c2x = col_w + 1;
    int c2w = col_w;
    int c2inner = c2w - 4;
    draw_box(box_top, c2x, h, c2w, "THERMAL & POWER");
    char buf[256];
    int r = box_top + 2;
    if (r < box_bot) draw_heading(r++, c2x + 2, c2inner, 36, "THERMAL");
    if (d->cpu_temp >= 0) snprintf(buf, sizeof(buf), "%.1f °C (%s)", d->cpu_temp, d->cpu_temp_src);
    else strlcpy(buf, "N/A", sizeof(buf));
    if (r < box_bot) print_val(r++, c2x + 2, c2inner, "CPU Temp:", buf);
    if (d->cpu_tjmax >= 0 && r < box_bot) {
        snprintf(buf, sizeof(buf), "%.0f °C%s", d->cpu_tjmax,
            d->cpu_tcc_tripped > 0 ? " (TCC tripped)" : "");
        print_val(r++, c2x + 2, c2inner, "TjMax:", buf);
    }
    if (d->tz_temp >= 0 && r < box_bot) {
        snprintf(buf, sizeof(buf), "%.1f °C", d->tz_temp);
        if (d->tz_psv > 0) {
            size_t len = strlen(buf);
            snprintf(buf + len, sizeof(buf) - len, " (psv %.0f", d->tz_psv);
            len = strlen(buf);
            if (d->tz_crt > 0) snprintf(buf + len, sizeof(buf) - len, ", crt %.0f)", d->tz_crt);
            else snprintf(buf + len, sizeof(buf) - len, ")");
        }
        print_val(r++, c2x + 2, c2inner, "ACPI Zone:", buf);
    }
    if (r < box_bot) print_val(r++, c2x + 2, c2inner, "State:", d->thermal_state);
    snprintf(buf, sizeof(buf), "%.0f MHz (%c)", d->live_freq_mhz, d->freq_trend > 0 ? '+' : (d->freq_trend < 0 ? '-' : '='));
    if (r < box_bot) print_val(r++, c2x + 2, c2inner, "Live Freq:", buf);
    r++;

    if (r < box_bot) draw_heading(r++, c2x + 2, c2inner, 36, "GPU HARDWARE");
    if (d->gpu_count == 0) {
        if (r < box_bot) print_val(r++, c2x + 2, c2inner, "  Status:", "No GPU detected");
    }
    for (int i = 0; i < d->gpu_count && r < box_bot; i++) {
        draw_heading(r++, c2x + 2, c2inner, 0, d->gpus[i].model);

        if (d->gpus[i].util_pct >= 0) {
            snprintf(buf, sizeof(buf), "%.0f%%", d->gpus[i].util_pct);
            if (d->gpus[i].temp_c >= 0) {
                size_t len = strlen(buf);
                snprintf(buf + len, sizeof(buf) - len, " | %.0f C", d->gpus[i].temp_c);
            }
        } else if (d->gpus[i].freq_act_mhz > 0 || d->gpus[i].freq_mhz > 0) {
            /* Intel i915: actual frequency (requested in parentheses when
             * it differs), hardware maximum, throttle flag. */
            double act = d->gpus[i].freq_act_mhz > 0 ? d->gpus[i].freq_act_mhz : d->gpus[i].freq_mhz;
            snprintf(buf, sizeof(buf), "%.0f MHz", act);
            size_t len = strlen(buf);
            if (d->gpus[i].freq_act_mhz > 0 && d->gpus[i].freq_mhz > 0 &&
                d->gpus[i].freq_act_mhz != d->gpus[i].freq_mhz) {
                snprintf(buf + len, sizeof(buf) - len, " (req %.0f)", d->gpus[i].freq_mhz);
                len = strlen(buf);
            }
            if (d->gpus[i].freq_max_mhz > 0)
                snprintf(buf + len, sizeof(buf) - len, " / %.0f", d->gpus[i].freq_max_mhz);
            len = strlen(buf);
            if (d->gpus[i].temp_c >= 0)
                snprintf(buf + len, sizeof(buf) - len, " | %.0f C", d->gpus[i].temp_c);
            if (d->gpus[i].throttled > 0) {
                len = strlen(buf);
                snprintf(buf + len, sizeof(buf) - len, " THROTTLED");
            }
        } else if (d->gpus[i].temp_c >= 0) {
            snprintf(buf, sizeof(buf), "%.0f C", d->gpus[i].temp_c);
        } else if (d->gpus[i].kms) {
            strlcpy(buf, "drm-kmod loaded", sizeof(buf));
        } else {
            strlcpy(buf, "No KMS driver", sizeof(buf));
        }
        if (r < box_bot) print_val(r++, c2x + 2, c2inner, "  Status:", buf);

        if (d->gpus[i].util_pct >= 0 && r < box_bot) {
            print_bar(r++, c2x + 2, c2inner, d->gpus[i].util_pct, "  GPU");
        }

        if (d->gpus[i].vram_used_mib >= 0 && d->gpus[i].vram_total_mib > 0 && r < box_bot) {
            double vram_pct = 100.0 * d->gpus[i].vram_used_mib / d->gpus[i].vram_total_mib;
            snprintf(buf, sizeof(buf), "%ld/%ldM", d->gpus[i].vram_used_mib, d->gpus[i].vram_total_mib);
            print_bar(r++, c2x + 2, c2inner, vram_pct, buf);
        }
    }
    r++;

    if (r < box_bot) draw_heading(r++, c2x + 2, c2inner, 36, "POWER & ACPI");
    if (r < box_bot) print_val(r++, c2x + 2, c2inner, "powerd:", d->powerd_running ? "Running ✓" : "Stopped ✗");
    if (r < box_bot) print_val(r++, c2x + 2, c2inner, "powerdxx:", d->powerdxx_running ? "Running ✓" : "Stopped ✗");
    if (d->powerd_running && d->powerdxx_running && r < box_bot)
        print_val(r++, c2x + 2, c2inner, "Warning:", "both daemons running");
    if (r < box_bot) print_val(r++, c2x + 2, c2inner, "cpufreq:", d->cpufreq_driver);
    if (d->epp >= 0 && r < box_bot) {
        snprintf(buf, sizeof(buf), "%d (0=perf, %d=eff)", d->epp, d->epp_max > 0 ? d->epp_max : 255);
        print_val(r++, c2x + 2, c2inner, "EPP:", buf);
    }
    if (d->acline >= 0 && r < box_bot)
        print_val(r++, c2x + 2, c2inner, "AC Line:", d->acline ? "Online" : "Offline");
    if (r < box_bot) print_val(r++, c2x + 2, c2inner, "Cx Lowest:", d->cx_lowest);
    if (r < box_bot) {
        char cx_buf[256];
        snprintf(cx_buf, sizeof(cx_buf), "Cx Usage: %s", d->cx_usage);
        draw_heading(r++, c2x + 2, c2inner, 0, cx_buf);
    }
    r++;
    if (r < box_bot) draw_heading(r++, c2x + 2, c2inner, 36, "BATTERY");
    if (r < box_bot) print_val(r++, c2x + 2, c2inner, "Source:", d->bat_source);
    if (d->has_battery && d->bat_life >= 0 && r < box_bot)
        print_bar(r++, c2x + 2, c2inner, (double)d->bat_life, "Bat");
    if (r < box_bot) print_val(r++, c2x + 2, c2inner, "State:", d->bat_state);
    r++;
    if (r < box_bot) draw_heading(r++, c2x + 2, c2inner, 36, "FREQ RANGE");
    char *pp = d->freq_levels;
    if (*pp == '\0' && r < box_bot)
        draw_heading(r++, c2x + 4, c2inner - 2, 0, "hardware-managed (no levels)");
    else if (*pp == '?' && r < box_bot) {
        draw_heading(r++, c2x + 4, c2inner - 2, 0, "no cpufreq driver");
        pp++;
    }
    while (*pp && r < box_bot) {
        char level[32]; int n; if (sscanf(pp, "%31s%n", level, &n) != 1) break;
        char *slash = strchr(level, '/');
        if (slash != NULL) *slash = '\0';   /* strip "/power_mW" suffix */
        char l_buf[64]; snprintf(l_buf, sizeof(l_buf), "%s MHz", level);
        draw_heading(r++, c2x + 4, c2inner - 2, 0, l_buf);
        pp += n; while (*pp == ' ') pp++;
    }
}

static void render_network_disks_box(struct mon_data *d, int box_top, int box_bot, int h, int col_w) {
    int c3x = 2 * col_w + 1;
    int c3w = term_width - 2 * col_w;
    int c3inner = c3w - 4;
    draw_box(box_top, c3x, h, c3w, "NETWORK & DISKS");
    char buf[256];
    int r = box_top + 2;

    for (int i = 0; i < d->if_count && r < box_bot; i++) {
        char n_buf[64];
        snprintf(n_buf, sizeof(n_buf), "NET: %s (%s)", d->ifaces[i].name, d->ifaces[i].is_wifi ? "WiFi" : "Ethernet");
        draw_heading(r++, c3x + 2, c3inner, 36, n_buf);
        if (r < box_bot) print_val(r++, c3x + 2, c3inner, "IP:", d->ifaces[i].ip);
        snprintf(buf, sizeof(buf), "%.2f KB/s", d->ifaces[i].rx_rate_kb);
        if (r < box_bot) print_val(r++, c3x + 2, c3inner, "Down:", buf);
        snprintf(buf, sizeof(buf), "%.2f KB/s", d->ifaces[i].tx_rate_kb);
        if (r < box_bot) print_val(r++, c3x + 2, c3inner, "Up:", buf);
        snprintf(buf, sizeof(buf), "%.2f GB", d->ifaces[i].total_rx_gb);
        if (r < box_bot) print_val(r++, c3x + 2, c3inner, "Total Rx:", buf);
        snprintf(buf, sizeof(buf), "%.2f GB", d->ifaces[i].total_tx_gb);
        if (r < box_bot) print_val(r++, c3x + 2, c3inner, "Total Tx:", buf);
        r++;
    }

    if (r < box_bot) draw_heading(r++, c3x + 2, c3inner, 36, "SWAP");
    snprintf(buf, sizeof(buf), "%.2f GB", d->swap_total / (1024.0*1024.0*1024.0));
    if (r < box_bot) print_val(r++, c3x + 2, c3inner, "Total:", buf);
    if (r < box_bot) print_bar(r++, c3x + 2, c3inner, d->swap_usage, "Usage");
    r++;

    if (r < box_bot) draw_heading(r++, c3x + 2, c3inner, 36, "DISKS");
    for (int i = 0; i < d->disk_count && r < box_bot; i++) {
        draw_heading(r++, c3x + 2, c3inner, 0, d->disks[i].mount);
        if (r < box_bot) {
            snprintf(buf, sizeof(buf), "%.1f/%.1fG", d->disks[i].used_bytes / (1024.0*1024.0*1024.0), d->disks[i].total_bytes / (1024.0*1024.0*1024.0));
            print_bar(r++, c3x + 2, c3inner, d->disks[i].usage, buf);
        }
    }
}

void render(struct mon_data *d) {
    int col_w = term_width / 3 - 1;
    int h = term_height - 6;
    int box_top = 5;
    int box_bot = box_top + h - 1;

    move_cursor(2, (term_width - 26) / 2); printf("║ FreeBSD System Monitor ║");
    move_cursor(3, (term_width - 26) / 2); printf("╚════════════════════════╝");

    render_system_box(d, box_top, box_bot, h, col_w);
    render_thermal_power_box(d, box_top, box_bot, h, col_w);
    render_network_disks_box(d, box_top, box_bot, h, col_w);
}

/* ============================ Single instance ============================ */
/*
 * One monbsd per user: an exclusive flock(2) on a per-uid file in /tmp. The
 * kernel drops the lock when the process dies, so a crash never leaves a
 * stale lock. The file is opened O_NOFOLLOW and must be a regular file owned
 * by us with a single link, so another user cannot redirect it with a
 * symlink or hard link. Returns 0 (locked), -1 (held; *holder = its pid or
 * 0) or -2 (file unusable: carry on without the lock).
 */
static int g_lock_fd = -1;

static int acquire_instance_lock(const char *path, pid_t *holder) {
    struct stat st;
    char buf[32];
    int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    *holder = 0;
    if (fd < 0) return -2;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || st.st_nlink != 1) {
        close(fd);
        return -2;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK) {
            ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
            if (n > 0) { buf[n] = '\0'; *holder = (pid_t)atoi(buf); }
            close(fd);
            return -1;
        }
        close(fd);
        return -2;
    }
    if (ftruncate(fd, 0) == 0) {
        int n = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
        if (pwrite(fd, buf, (size_t)n, 0) < 0) { /* the pid is only informational */ }
    }
    g_lock_fd = fd;                       /* held for the life of the process */
    return 0;
}

/* ================================ --check ================================ */
/*
 * Reports, without starting the UI, which probes work on this machine and the
 * exact line that fixes each one that does not. Every fix is a FreeBSD
 * command or loader.conf/rc.conf setting.
 */
static int g_chk_warn = 0, g_chk_fail = 0;

static void chk(FILE *o, const char *lvl, const char *what, const char *fix) {
    fprintf(o, "[%s] %s\n", lvl, what);
    if (fix != NULL) fprintf(o, "       fix: %s\n", fix);
    if (strcmp(lvl, "WARN") == 0) g_chk_warn++;
    else if (strcmp(lvl, "FAIL") == 0) g_chk_fail++;
}

static int chk_sysctl_exists(const char *name) {
    size_t sz = 0;
    return sysctlbyname(name, NULL, &sz, NULL, 0) == 0;
}

static int chk_exec(const char *path) { return access(path, X_OK) == 0; }

/* Counts of powerd(8) / powerd++ processes by exact ki_comm; -1 if unreadable. */
static int chk_power_daemons(int *nd, int *ndxx) {
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
    size_t len = 0;
    *nd = *ndxx = 0;
    if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0) return -1;
    len += len / 4 + 8 * sizeof(struct kinfo_proc);
    struct kinfo_proc *kp = malloc(len);
    if (kp == NULL) return -1;
    if (sysctl(mib, 3, kp, &len, NULL, 0) != 0) { free(kp); return -1; }
    for (size_t i = 0; i < len / sizeof(*kp); i++) {
        int k = power_daemon_kind(kp[i].ki_comm);
        if (k == 1) (*nd)++;
        else if (k == 2) (*ndxx)++;
    }
    free(kp);
    return 0;
}

int run_check(FILE *o) {
    char b[256], w[4096];
    size_t sz;
    g_chk_warn = g_chk_fail = 0;

    fprintf(o, "monbsd %s configuration check\n\n", VERSION);

    sz = sizeof(b); memset(b, 0, sizeof(b));
    if (sysctlbyname("kern.osrelease", b, &sz, NULL, 0) == 0) { snprintf(w, sizeof(w), "FreeBSD %s", b); chk(o, " OK ", w, NULL); }
    else chk(o, "FAIL", "kern.osrelease unreadable: monbsd needs FreeBSD", NULL);

    sz = sizeof(b); memset(b, 0, sizeof(b));
    int is_amd = sysctlbyname("hw.model", b, &sz, NULL, 0) == 0 && strstr(b, "AMD") != NULL;

    if (g_cpuctl_fd >= 0) chk(o, " OK ", "/dev/cpuctl0 open: live frequency from APERF/MPERF", NULL);
    else if (access("/dev/cpuctl0", F_OK) != 0)
        chk(o, "WARN", "/dev/cpuctl0 missing: no live frequency (the cpufreq sysctl is shown instead)",
            "kldload cpuctl && sysrc -f /boot/loader.conf cpuctl_load=YES");
    else chk(o, "WARN", "/dev/cpuctl0 exists but monbsd could not open it (needs root at startup)",
            "install the setuid binary: sudo make install");

    if (chk_sysctl_exists("dev.cpu.0.temperature")) chk(o, " OK ", "CPU temperature sensor (dev.cpu.0.temperature)", NULL);
    else if (is_amd) chk(o, "WARN", "no CPU temperature sensor", "kldload amdtemp && sysrc -f /boot/loader.conf amdtemp_load=YES");
    else chk(o, "WARN", "no CPU temperature sensor", "kldload coretemp && sysrc -f /boot/loader.conf coretemp_load=YES");

    if (chk_sysctl_exists("hw.acpi.thermal.tz0.temperature")) chk(o, " OK ", "ACPI thermal zone (hw.acpi.thermal.tz0)", NULL);
    else chk(o, "INFO", "no ACPI thermal zone: the thermal state row shows the CPU sensor only", NULL);

    sz = sizeof(b); memset(b, 0, sizeof(b));
    int have_drv = sysctlbyname("dev.cpufreq.0.freq_driver", b, &sz, NULL, 0) == 0;
    int hwp = have_drv && (strncmp(b, "hwpstate_intel", 14) == 0 || strncmp(b, "hwpstate_amd", 12) == 0);
    if (have_drv) { snprintf(w, sizeof(w), "cpufreq driver: %s", b); chk(o, " OK ", w, NULL); }
    else chk(o, "WARN", "no cpufreq driver (virtual machine or unsupported CPU): frequency control unavailable",
            "check 'sysctl dev.cpufreq' and the machdep.hwpstate_* tunables in loader.conf(5)");

    sz = sizeof(w); memset(w, 0, sizeof(w));
    if (sysctlbyname("dev.cpu.0.freq_levels", w, &sz, NULL, 0) == 0 && strcmp(w, "0") != 0 && w[0] != '\0')
        chk(o, " OK ", "frequency levels listed: the 'f' key can pin a frequency", NULL);
    else if (hwp) chk(o, "INFO", "frequency is hardware-managed (no levels): use 'e' (EPP) instead of 'f'", NULL);
    else chk(o, "INFO", "no frequency levels: the 'f' key is unavailable", NULL);

    if (chk_sysctl_exists("dev.hwpstate_intel.0.epp") || chk_sysctl_exists("dev.hwpstate_amd.0.epp"))
        chk(o, " OK ", "energy/performance preference (EPP) available: the 'e' key works", NULL);
    else chk(o, "INFO", "no EPP node (needs Intel HWP or AMD CPPC): the 'e' key is unavailable", NULL);

    int nd, ndxx;
    if (chk_power_daemons(&nd, &ndxx) != 0) chk(o, "INFO", "could not read the process table to look for powerd", NULL);
    else if (nd + ndxx > 1) chk(o, "WARN", "both powerd and powerd++ are running: they fight over the frequency",
            "stop one: service powerd stop   (or: service powerdxx stop)");
    else if (nd + ndxx == 1) chk(o, " OK ", nd ? "powerd is running" : "powerd++ is running", NULL);
    else if (hwp) chk(o, "INFO", "no power daemon: not needed, the CPU manages its own frequency", NULL);
    else chk(o, "WARN", "no power daemon running: the frequency will not follow load",
            "sysrc powerd_enable=YES && service powerd start   (or pkg install powerdxx)");

    if (g_pci_rw_fd >= 0) chk(o, " OK ", "/dev/pci open read-write: PCI enumeration and PCIe/ASPM link status", NULL);
    else {
        int fd = open("/dev/pci", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { close(fd); chk(o, "WARN", "/dev/pci is read-only here: device count works, PCIe/ASPM shows N/A (root-only: /dev/pci is root:wheel 0644 and PCIOCREAD needs a write open)", "install the setuid binary (sudo make install); securelevel must be -1 or 0"); }
        else chk(o, "WARN", "/dev/pci not readable: falling back to pciconf(8)", "check the devfs rules for /dev/pci");
    }

    if (!chk_exec("/usr/sbin/pciconf")) chk(o, "WARN", "/usr/sbin/pciconf missing: GPU names unavailable", "it is part of the FreeBSD base system");
    if (!chk_exec("/usr/sbin/swapinfo")) chk(o, "WARN", "/usr/sbin/swapinfo missing: swap shows 0", "it is part of the FreeBSD base system");
    if (chk_exec("/usr/local/sbin/pkg")) chk(o, " OK ", "pkg(8) found: package counts", NULL);
    else chk(o, "INFO", "pkg(8) not bootstrapped: package/port counts show N/A", "pkg bootstrap");
    if (chk_exec(NVIDIA_SMI_PATH)) chk(o, " OK ", "nvidia-smi found: NVIDIA utilization, VRAM, temperature", NULL);
    else chk(o, "INFO", "nvidia-smi not found: only matters for NVIDIA GPUs (it comes with the NVIDIA driver)", NULL);

    if (chk_sysctl_exists("dev.drmn.0.%parent")) chk(o, " OK ", "a drm-kmod KMS driver is attached: GPU frequency and throttle state", NULL);
    else if (chk_sysctl_exists("dev.vgapci.0.%desc"))
        chk(o, "INFO", "no drm-kmod driver attached to the display adapter: GPU telemetry is limited to its name",
            "pkg install drm-kmod && sysrc kld_list+=i915kms   (amdgpu for AMD)");

    if (chk_sysctl_exists("hw.acpi.battery.life")) chk(o, " OK ", "battery present", NULL);
    else chk(o, "INFO", "no ACPI battery: the battery section shows AC power", NULL);

    struct stat st;
    if (stat(MONBSD_CTL_PATH, &st) != 0)
        chk(o, "WARN", "control helper not installed: the e / x / p / f keys do nothing", "sudo make install");
    else if (!(st.st_mode & S_ISUID))
        chk(o, "WARN", "control helper is not setuid: the control keys will be refused", "sudo make install");
    else {
        int ok = getuid() == 0 || getgid() == st.st_gid;
        gid_t groups[NGROUPS_MAX + 1];
        int n = ok ? 0 : getgroups(NGROUPS_MAX, groups);
        for (int i = 0; i < n && !ok; i++) ok = groups[i] == st.st_gid;
        struct group *gr = getgrgid(st.st_gid);
        const char *gname = gr != NULL ? gr->gr_name : "?";
        if (ok) { snprintf(w, sizeof(w), "control helper installed; you are in group %s", gname); chk(o, " OK ", w, NULL); }
        else {
            snprintf(w, sizeof(w), "control helper installed but you are not in group %s: the control keys will be refused", gname);
            snprintf(b, sizeof(b), "pw groupmod %s -m <your-login>   (then log in again)", gname);
            chk(o, "WARN", w, b);
        }
    }

    fprintf(o, "\n%d warning(s), %d failure(s)\n", g_chk_warn, g_chk_fail);
    return g_chk_fail ? 1 : 0;
}

static void usage(FILE *o) {
    fprintf(o,
        "usage: monbsd [-c | --check] [-h | --help] [-V | --version] [--no-lock]\n"
        "  -c, --check    check this system's dependencies and print the fix for each gap\n"
        "  -V, --version  print the version\n"
        "  --no-lock      allow a second instance (normally one per user)\n"
        "keys: q quit  e EPP  x Cx limit  f pin frequency  p powerd mode (f, p ask twice)\n");
}

/* ================================ main ================================ */
/*
 * Resolves the invoking (pre-sudo) user's home directory and its mount
 * point, sanitizes the environment down to a fixed PATH plus a
 * validated TERM, then drives the raw-mode render loop until 'q' is
 * pressed. Must run before enable_raw_mode()/gather_data() so that
 * privilege-sensitive setup (env sanitization) happens first.
 */
int main(int argc, char **argv) {
    int opt_check = 0, opt_nolock = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) { usage(stdout); return 0; }
        else if (strcmp(argv[i], "-V") == 0 || strcmp(argv[i], "--version") == 0) { printf("monbsd %s\n", VERSION); return 0; }
        else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--check") == 0) opt_check = 1;
        else if (strcmp(argv[i], "--no-lock") == 0) opt_nolock = 1;
        else { fprintf(stderr, "monbsd: unknown option '%s'\n", argv[i]); usage(stderr); return 64; }
    }
    char resolved_home[MAXPATHLEN] = "";
    char resolved_home_dir[MAXPATHLEN] = "";
    {
        uid_t target_uid = getuid();
        if (target_uid == 0) {
            const char *login = getlogin();
            if (login != NULL) {
                struct passwd *login_pw = getpwnam(login);
                if (login_pw != NULL) {
                    target_uid = login_pw->pw_uid;
                }
            }
        }
        struct passwd *pw = getpwuid(target_uid);
        if (pw != NULL && pw->pw_dir != NULL) {
            strlcpy(resolved_home_dir, pw->pw_dir, sizeof(resolved_home_dir));
            struct statfs home_fs;
            if (statfs(pw->pw_dir, &home_fs) == 0) {
                if (!(home_fs.f_mntonname[0] == '/' && home_fs.f_mntonname[1] == '\0')) {
                    strlcpy(resolved_home, home_fs.f_mntonname, sizeof(resolved_home));
                }
            } else {
                if (!(pw->pw_dir[0] == '/' && pw->pw_dir[1] == '\0')) {
                    strlcpy(resolved_home, pw->pw_dir, sizeof(resolved_home));
                }
            }
        }
    }

    const char *term_env = getenv("TERM");
    char *term = NULL;
    if (term_env != NULL) {
        int valid = 1;
        for (int i = 0; i < 64 && term_env[i] != '\0'; i++) {
            char c = term_env[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) &&
                c != '-' && c != '_' && c != '.' && c != '+') {
                valid = 0;
                break;
            }
        }
        if (valid) {
            term = strndup(term_env, 64);
        }
    }

    if (clearenv() != 0 ||
        setenv("PATH", "/bin:/usr/bin:/sbin:/usr/sbin:/usr/local/sbin:/usr/local/bin", 1) != 0 ||
        (term != NULL && setenv("TERM", term, 1) != 0)) {
        fprintf(stderr, "Failed to sanitize environment: %s\n", strerror(errno));
        free(term);
        exit(1);
    }
    free(term);

    /* /dev/pci must be opened O_RDWR for PCIOCREAD (PCIe link status); it is
     * root-only that way, so take it now and keep it after the drop. Failure
     * is normal for a non-root, non-setuid run: PCIe detail shows N/A. */
    g_pci_rw_fd = open("/dev/pci", O_RDWR | O_CLOEXEC);

#if MONBSD_X86
    /* Acquire the privileged device fd while still euid root. Credentials are
     * checked at open(2) time, so later RDMSR ioctls work after the
     * privilege drop. O_CLOEXEC keeps it out of children. */
    g_cpuctl_fd = open("/dev/cpuctl0", O_RDWR | O_CLOEXEC);
#endif

    /* Drop privileges permanently before starting the UI; fail closed. */
    if (geteuid() == 0) {
        uid_t ruid = getuid();
        gid_t rgid = getgid();
        if (setresgid(rgid, rgid, rgid) != 0 || setresuid(ruid, ruid, ruid) != 0) {
            fprintf(stderr, "monbsd: failed to drop privileges: %s\n", strerror(errno));
            exit(1);
        }
    }

#if MONBSD_X86
    if (g_cpuctl_fd < 0) {
        /* Not an error: coretemp/amdtemp and cpufreq sysctls cover the common
         * case; only MSR-derived live frequency is lost. */
        snprintf(g_privileged_note, sizeof(g_privileged_note),
            "no /dev/cpuctl0: live freq from sysctl");
        g_privileged_note_visible = 1;
    }
#endif

    if (opt_check) return run_check(stdout);

    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "monbsd: stdin and stdout must be a terminal\n");
        exit(1);
    }

    if (!opt_nolock) {
        char lockpath[64];
        pid_t holder;
        snprintf(lockpath, sizeof(lockpath), "/tmp/monbsd.%u.lock", (unsigned)getuid());
        int lr = acquire_instance_lock(lockpath, &holder);
        if (lr == -1) {
            if (holder > 0) fprintf(stderr, "monbsd: already running (pid %d); use --no-lock to start another\n", (int)holder);
            else fprintf(stderr, "monbsd: already running; use --no-lock to start another\n");
            exit(1);
        }
    }

    struct mon_data d = {0};
    strlcpy(d.home_path, resolved_home, sizeof(d.home_path));
    strlcpy(d.home_dir, resolved_home_dir, sizeof(d.home_dir));
    static char outbuf[1 << 16];
    setvbuf(stdout, outbuf, _IOFBF, sizeof(outbuf));   /* one write(2) per frame: no tearing */
    install_signal_handlers();
    get_terminal_size();
    enable_raw_mode();
    while (1) {
        if (exit_signo != 0) exit(128 + exit_signo);
        if (resize_pending) { get_terminal_size(); resize_pending = 0; clear_screen(); }
        gather_data(&d);
        __atomic_add_fetch(&tick_count, 1, __ATOMIC_RELEASE);
        printf("\033[?2026h");  // Begin synchronized update
        if (term_width < MIN_W || term_height < MIN_H) {
            draw_too_small();
        } else {
            char foot[512];
            render(&d);
            build_footer(foot, sizeof(foot), term_width);
            move_cursor(term_height, 1);
            printf("%s", foot);
        }
        printf("\033[?2026l");  // End synchronized update
        fflush(stdout);
        if (ferror(stdout)) exit(1);        /* the terminal went away */

        unsigned char kb[64];
        ssize_t nr;
        int cmd = 0, again = 0, quit = 0;
        g_key_now_ms = mono_ms();
        key_expire(g_key_now_ms);
        for (int reads = 0; reads < 16 && !quit && (nr = read(STDIN_FILENO, kb, sizeof(kb))) > 0; reads++) {
            for (ssize_t i = 0; i < nr; i++) {
                int k = key_feed(kb[i]);
                if (k == 'q' || k == 'Q' || k == 3) { quit = 1; break; }
                if (k != 0 && cmd == 0) cmd = k;        /* one command per frame; type-ahead is dropped */
                else if (k == cmd && (k == 'p' || k == 'f')) again = 1;   /* "pp": the confirming press */
            }
        }
        if (quit) exit(0);
        if (cmd != 0) handle_command(&d, cmd);
        if (again) handle_command(&d, cmd);
        usleep(100000);
    }
    return 0;
}
