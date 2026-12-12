/*
 * monbsd-ctl - minimal setuid-root helper for monbsd.
 *
 * Applies a small, closed set of CPU power-policy changes on behalf of an
 * unprivileged monbsd. It exists so that monbsd itself never needs privilege
 * after startup; see docs/CONTROL-DESIGN.md for the design and the FreeBSD
 * source citations behind every sysctl used here.
 *
 *   monbsd-ctl version
 *   monbsd-ctl epp <0..255>        energy/performance preference, all CPUs
 *   monbsd-ctl cx  <C1..C8|Cmax>   deepest allowed ACPI C-state
 *   monbsd-ctl freq <MHz>          pin all CPUs to a listed frequency level
 *   monbsd-ctl powerd <max|min|adaptive|hiadaptive>
 *                                  restart the running powerd(8)/powerd++
 *                                  with that AC and battery mode
 *
 * Deliberately nothing else: no raw "name=value", no thermal trip points,
 * no passive-cooling switch, no AMD desired_performance.
 *
 * Install: mode 4750, owner root, group wheel (see the Makefile's
 * install target). Authorization is the file mode plus a membership check on
 * MONBSD_CTL_GROUP below, as defence in depth.
 *
 * Hygiene for a setuid program: the environment is cleared, descriptors
 * above 2 are closed, descriptors 0-2 are guaranteed open, umask is 077,
 * every argument is validated in full before it is used, sysctl names are
 * built only from validated integers or from a fixed driver list, and each
 * request is logged to syslog(3) with the caller's real uid.
 *
 * Exit status (sysexits.h): 0 ok; 64 usage / invalid argument; 69 the
 * knob (or a running power daemon) does not exist; 75 transient failure (a
 * later CPU rejected a write or an expected CPU unit is missing; a daemon did
 * not stop or start in time); 77
 * not permitted; 71 powerd restart and rollback both failed (no daemon is
 * running); 78 the daemon cannot be restarted safely (several found,
 * or attached to a terminal; for freq: a power daemon is running).
 */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define CTL_VERSION "0.2.0"
#ifndef MONBSD_CTL_GROUP
#define MONBSD_CTL_GROUP "wheel"
#endif
#define MAX_CPU_UNITS 1024   /* upper bound on dev.<driver>.N probing */
#define MAX_CX 8             /* MAX_CX_STATES in sys/dev/acpica/acpi_cpu.c */

/* ----------------------------- validation ----------------------------- */

/*
 * Strict decimal parse of the whole string: digits only, 1-9 characters
 * (so no overflow, sign, space or radix prefix), then range check.
 * Returns 0 and stores the value, or -1.
 */
static int parse_uint(const char *s, long lo, long hi, long *out) {
    long v = 0;
    size_t n = 0;
    if (s == NULL) return -1;
    for (; s[n] != '\0'; n++) {
        if (s[n] < '0' || s[n] > '9' || n >= 9) return -1;
        v = v * 10 + (s[n] - '0');
    }
    if (n == 0 || v < lo || v > hi) return -1;
    *out = v;
    return 0;
}

/*
 * Accepts exactly "C1".."C8" or "Cmax" and stores the canonical text.
 * (The kernel also accepts lower case and trailing junk after the digits;
 * this helper does not.)
 */
static int parse_cx(const char *s, char out[8]) {
    long v;
    if (s == NULL) return -1;
    if (strcmp(s, "Cmax") == 0) { strlcpy(out, "Cmax", 8); return 0; }
    if (s[0] != 'C') return -1;
    if (parse_uint(s + 1, 1, MAX_CX, &v) != 0) return -1;
    snprintf(out, 8, "C%ld", v);
    return 0;
}

/* Is the caller (real uid/gids) root or a member of `gid`? */
static int caller_in_group(gid_t gid) {
    gid_t groups[NGROUPS_MAX + 1];
    int n;
    if (getuid() == 0 || getgid() == gid) return 1;
    n = getgroups(NGROUPS_MAX, groups);
    for (int i = 0; i < n; i++)
        if (groups[i] == gid) return 1;
    return 0;
}

/* ------------------------------- actions ------------------------------- */

static int errno_to_exit(int e) {
    switch (e) {
    case EPERM: case EACCES: return EX_NOPERM;
    case ENOENT: case ENODEV: case ENOTSUP: case ENXIO: return EX_UNAVAILABLE;
    case EINVAL: return EX_USAGE;
    default: return EX_TEMPFAIL;
    }
}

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

/*
 * Energy/performance preference on every CPU. The node is per CPU
 * (dev.hwpstate_intel.N.epp / dev.hwpstate_amd.N.epp, N = CPU unit): both
 * drivers keep a request register per CPU, so each must be written. The
 * owning driver is taken from dev.cpufreq.0.freq_driver, never from the caller.
 * kern_cpu.c (cpufreq_add_freq_driver_sysctl) hangs freq_driver off the
 * cpufreq device itself, not off its cpu parent as it does freq/freq_levels,
 * so dev.cpu.0.freq_driver does not exist on any release.
 * hwpstate_amd publishes "epp" only when CPPC is in use (hwpstate_amd.c,
 * HWPFL_USE_CPPC); without it the first lookup fails with ENOENT and the
 * result is EX_UNAVAILABLE.
 */
static int do_epp(long value, int *nwritten) {
    char drv[32], name[64];
    const char *base;
    size_t sz = sizeof(drv);
    int v = (int)value;

    *nwritten = 0;
    memset(drv, 0, sizeof(drv));
    if (sysctlbyname("dev.cpufreq.0.freq_driver", drv, &sz, NULL, 0) != 0)
        return EX_UNAVAILABLE;
    drv[sizeof(drv) - 1] = '\0';
    if (strncmp(drv, "hwpstate_intel", 14) == 0) base = "dev.hwpstate_intel";
    else if (strncmp(drv, "hwpstate_amd", 12) == 0) base = "dev.hwpstate_amd";
    else return EX_UNAVAILABLE;

    /* Refuse a value outside the scale this kernel states (100 on releases,
     * 255 on main) instead of letting an EINVAL come back from every CPU. If
     * the kernel does not say, let it judge. */
    {
        char first[64];
        snprintf(first, sizeof(first), "%s.0.epp", base);
        int mx = epp_range_max(first);
        if (mx > 0 && value > mx) return EX_USAGE;
    }

    /* kern.smp.maxid bounds the unit range, so a gap (a CPU whose hwpstate
     * unit is missing) is skipped instead of silently ending the fan-out;
     * kern.smp.cpus then tells whether every running CPU was written. If the
     * kernel does not say, fall back to stopping at the first missing unit. */
    int maxid = -1, cpus = -1;
    size_t isz = sizeof(maxid);
    if (sysctlbyname("kern.smp.maxid", &maxid, &isz, NULL, 0) != 0 || isz != sizeof(maxid)) maxid = -1;
    isz = sizeof(cpus);
    if (sysctlbyname("kern.smp.cpus", &cpus, &isz, NULL, 0) != 0 || isz != sizeof(cpus)) cpus = -1;
    int limit = (maxid >= 0 && maxid < MAX_CPU_UNITS) ? maxid + 1 : MAX_CPU_UNITS;

    for (int n = 0; n < limit; n++) {
        if (snprintf(name, sizeof(name), "%s.%d.epp", base, n) >= (int)sizeof(name))
            return EX_SOFTWARE;
        if (sysctlbyname(name, NULL, NULL, &v, sizeof(v)) != 0) {
            if (errno == ENOENT && n > 0) {
                if (maxid < 0) break;                     /* past the last CPU */
                continue;                                 /* gap: keep going */
            }
            return errno_to_exit(errno);
        }
        (*nwritten)++;
    }
    if (cpus > 0 && *nwritten < cpus) return EX_TEMPFAIL;  /* partial: say so */
    return EX_OK;
}

/*
 * hw.acpi.cpu.cx_lowest is a string node whose handler (acpi_cpu.c
 * acpi_cpu_global_cx_lowest_sysctl) applies to all CPUs. The kernel
 * requires the new value to be shorter than its 8-byte buffer; the
 * validated text is at most 4 characters.
 */
static int do_cx(const char *state) {
    if (sysctlbyname("hw.acpi.cpu.cx_lowest", NULL, NULL, state, strlen(state)) != 0)
        return errno_to_exit(errno);
    return EX_OK;
}


/*
 * powerd mode switching.
 *
 * powerd(8) and powerd++ read their mode only from the command line and
 * handle nothing but SIGINT/SIGTERM, so a mode change is "stop, start with
 * new -a/-b". The running daemon's own argv is reused so the administrator's
 * other options (-n, -p, -m/-M, -P, ...) survive: both daemons evaluate
 * options in order and assign, so appending "-a M -b M" makes the last
 * occurrence win (powerd.c: getopt loop assigns mode_ac/mode_battery;
 * powerd++.cpp read_args: set_mode() overwrites the state).
 *
 * Trust: the target process is accepted only if its ki_comm is exactly
 * powerd/powerd++/powerdxx AND both its uids are 0 AND its executable path
 * (kern.proc.pathname) is one of three fixed absolute paths. A user cannot
 * make a process that satisfies all three, so a process merely *named*
 * powerd is never killed and never gives us arguments to exec.
 */
#define PD_ARGBUF 4096
#define PD_MAXARGS 24
#ifndef PD_STOP_SECS
#define PD_STOP_SECS 4
#endif
#ifndef PD_START_SECS
#define PD_START_SECS 3
#endif

static const char *const pd_paths[] = {
    "/usr/sbin/powerd", "/usr/local/sbin/powerd++", "/usr/local/sbin/powerdxx", NULL
};

enum { PD_OK = 0, PD_NONE, PD_MANY, PD_FOREGROUND, PD_ERR };

struct pd_found {
    pid_t pid;
    char path[PATH_MAX];
    char args[PD_ARGBUF];
    size_t argslen;
};

static int pd_comm_ok(const char *c) {
    return strcmp(c, "powerd") == 0 || strcmp(c, "powerd++") == 0 || strcmp(c, "powerdxx") == 0;
}

static int pd_path_ok(const char *p) {
    for (int i = 0; pd_paths[i] != NULL; i++)
        if (strcmp(p, pd_paths[i]) == 0) return 1;
    return 0;
}

static int pd_mode_ok(const char *m) {
    return strcmp(m, "max") == 0 || strcmp(m, "min") == 0 ||
           strcmp(m, "adaptive") == 0 || strcmp(m, "hiadaptive") == 0;
}

/* Fetches the process table; caller frees *kpp. Returns the byte length or -1. */
static ssize_t pd_procs(struct kinfo_proc **kpp) {
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
    struct kinfo_proc *kp = NULL;
    size_t len = 0;

    for (int tries = 0; tries < 4; tries++) {
        free(kp);
        kp = NULL;
        if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0) return -1;
        len += len / 4 + sizeof(*kp) * 8;           /* processes may appear meanwhile */
        if ((kp = malloc(len)) == NULL) return -1;
        if (sysctl(mib, 3, kp, &len, NULL, 0) == 0) { *kpp = kp; return (ssize_t)len; }
        if (errno != ENOMEM) break;
    }
    free(kp);
    return -1;
}

/* Finds the single genuine power daemon. Fills f only for PD_OK. */
static int pd_find(struct pd_found *f) {
    struct kinfo_proc *kp = NULL;
    ssize_t len = pd_procs(&kp);
    int found = 0, tty = 0, rc = PD_ERR;
    pid_t pid = 0;

    if (len < 0) return PD_ERR;
    for (size_t i = 0; i < (size_t)len / sizeof(*kp); i++) {
        char cpath[PATH_MAX];
        int cm[4];
        size_t cl = sizeof(cpath);
        if (!pd_comm_ok(kp[i].ki_comm)) continue;
        if (kp[i].ki_uid != 0 || kp[i].ki_ruid != 0) continue;     /* impostor or not ours */
        /* Count only candidates whose executable is a trusted path: a root-owned
         * /tmp/powerd beside the real daemon must not make the real one "several". */
        cm[0] = CTL_KERN; cm[1] = KERN_PROC; cm[2] = KERN_PROC_PATHNAME; cm[3] = (int)kp[i].ki_pid;
        if (sysctl(cm, 4, cpath, &cl, NULL, 0) != 0) { free(kp); return PD_ERR; }   /* fail closed */
        cpath[sizeof(cpath) - 1] = '\0';
        if (!pd_path_ok(cpath)) continue;
        if (kp[i].ki_tdev != (uint64_t)NODEV) { tty++; continue; } /* foreground run */
        found++;
        pid = kp[i].ki_pid;
    }
    free(kp);
    if (tty > 0) return PD_FOREGROUND;
    if (found == 0) return PD_NONE;
    if (found > 1) return PD_MANY;

    {
        int pm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, (int)pid};
        int am[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ARGS, (int)pid};
        size_t pl = sizeof(f->path), al = sizeof(f->args) - 1;
        memset(f, 0, sizeof(*f));
        if (sysctl(pm, 4, f->path, &pl, NULL, 0) != 0) return PD_ERR;
        f->path[sizeof(f->path) - 1] = '\0';
        if (!pd_path_ok(f->path)) return PD_NONE;      /* raced: no longer the real thing */
        if (sysctl(am, 4, f->args, &al, NULL, 0) != 0) return PD_ERR;
        f->args[al] = '\0';
        f->argslen = al;
        f->pid = pid;
        rc = PD_OK;
    }
    return rc;
}

/*
 * Splits the NUL-separated argv text in place. Every token must be printable
 * ASCII. Returns the token count (>=1) or -1. argv[0] is replaced by the
 * basename of the verified executable path by the caller.
 */
static int pd_split(struct pd_found *f, char *tok[], int max) {
    int n = 0;
    char *p = f->args, *end = f->args + f->argslen;
    while (p < end) {
        if (n >= max) return -1;
        tok[n++] = p;
        for (; p < end && *p != '\0'; p++)
            if (*p < 0x20 || *p > 0x7e) return -1;
        p++;                                           /* skip the NUL */
    }
    return n >= 1 ? n : -1;
}

/* Waits (bounded) until pid no longer exists. */
static int pd_wait_gone(pid_t pid, int secs) {
    struct timespec ts = {0, 100000000};
    for (int i = 0; i < secs * 10; i++) {
        if (kill(pid, 0) == -1 && errno == ESRCH) return 0;
        nanosleep(&ts, NULL);
    }
    return -1;
}

/* Seconds on the monotonic clock. */
static double mono_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/*
 * Starts the daemon as rc would: root credentials, "/" as cwd, stdio on
 * /dev/null, default signals, umask 022. Both daemons fork into the
 * background themselves (daemon(3)), so the child we fork is the intermediate
 * process and exits at once with 0 on success; one that stays alive (a
 * foreground option) is tolerated. The WHOLE start - waiting for the
 * intermediate process and then for a genuine daemon other than `old` to show
 * up in the process table - shares one PD_START_SECS deadline, so the worst
 * case of do_powerd() is PD_STOP_SECS + 2 * PD_START_SECS plus a little
 * sysctl time. Returns 1 if the daemon is up.
 */
static int pd_start(const char *path, char *const argv[], pid_t old) {
    struct timespec ts = {0, 100000000};
    double deadline = mono_now() + PD_START_SECS;
    struct pd_found f;
    int status, reaped = 0, stable = 0;
    pid_t pid = fork();

    if (pid == -1) return 0;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (nul == -1) _exit(126);
        if (dup2(nul, 0) == -1 || dup2(nul, 1) == -1 || dup2(nul, 2) == -1) _exit(126);
        if (nul > 2) close(nul);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        umask(022);                      /* rc's umask, not the helper's 077 */
        if (setgroups(0, NULL) != 0 || setgid(0) != 0 || setuid(0) != 0) _exit(126);
        if (chdir("/") != 0) _exit(126);
        /* A foreground daemon (powerd -v) must not inherit the helper's
         * controlling tty: pd_find() rejects any candidate that has one. */
        if (setsid() == -1) _exit(126);
        execv(path, argv);
        _exit(127);
    }
    while (mono_now() < deadline) {
        if (!reaped) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                reaped = 1;
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return 0;
            } else if (w == -1 && errno != EINTR) {
                return 0;
            }
        }
        /* A daemonizing launcher (the default) exits 0 once the daemon has
         * detached: only then is the process found known to have finished
         * starting. A daemon kept in the foreground (-f under daemon(8), say)
         * never exits: accept the launched pid itself once it has been seen
         * alive on three consecutive polls (~300 ms). */
        if (pd_find(&f) == PD_OK && f.pid != old) {
            if (reaped) return 1;
            if (f.pid == pid && ++stable >= 3) return 1;
        } else {
            stable = 0;
        }
        nanosleep(&ts, NULL);
    }
    if (!reaped) {                       /* never leave a half-started duplicate for the rollback to collide with */
        kill(pid, SIGTERM);
        for (int i = 0; i < 20; i++) {   /* bounded: never hang the helper */
            struct timespec w = {0, 50000000};
            if (waitpid(pid, &status, WNOHANG) != 0) break;
            nanosleep(&w, NULL);
        }
    }
    return 0;
}

/*
 * Whether option token t takes the NEXT token as its value, so that value is
 * copied as is and never mistaken for an option of its own (powerd -P
 * -battery.pid is a pidfile, not -b). Short options that take a value, from
 * powerd.c's getopt string "a:b:i:m:M:Nn:p:P:r:s:v" and powerd++'s
 * PARAMETERS table (src/powerd++.cpp: also F A B H t); flags may be grouped
 * before them (-vP file). powerd++ long options with a value, written
 * without '=', also take the next token.
 */
static int pd_takes_operand(const char *t) {
    static const char *const longs[] = {
        "ac", "batt", "unknown", "min", "max", "min-ac", "max-ac", "min-batt", "max-batt",
        "freq-range", "freq-range-ac", "freq-range-batt", "hitemp-range", "temperature",
        "poll", "samples", "pid", NULL
    };
    if (t[0] != '-' || t[1] == '\0') return 0;
    if (t[1] == '-') {
        if (t[2] == '\0' || strchr(t, '=') != NULL) return 0;    /* "--" or --name=value */
        for (int i = 0; longs[i] != NULL; i++)
            if (strcmp(t + 2, longs[i]) == 0) return 1;
        return 0;
    }
    for (const char *c = t + 1; *c != '\0'; c++)
        if (strchr("abimMnpPrsFABHt", *c) != NULL) return c[1] == '\0';   /* value attached or next */
    return 0;                                         /* flags only (-v, -N, -f) */
}

static int do_powerd(const char *mode) {
    static struct pd_found f;
    char *tok[PD_MAXARGS + 4], *nargv[PD_MAXARGS + 6], *oargv[PD_MAXARGS + 2];
    char path[PATH_MAX], base[64];
    int n, rc, no = 0, nn = 0;
    pid_t old;

    switch (pd_find(&f)) {
    case PD_OK: break;
    case PD_NONE: return EX_UNAVAILABLE;
    case PD_MANY:
    case PD_FOREGROUND: return EX_CONFIG;
    default: return EX_TEMPFAIL;
    }
    n = pd_split(&f, tok, PD_MAXARGS);
    if (n < 1) return EX_CONFIG;
    old = f.pid;
    strlcpy(path, f.path, sizeof(path));
    strlcpy(base, strrchr(path, '/') + 1, sizeof(base));

    oargv[no++] = base;                              /* rollback: the original arguments */
    nargv[nn++] = base;                              /* new: the original, then the mode */
    for (int i = 1; i < n; i++) {
        /* The value of any option that takes one (pd_takes_operand) is copied
         * with it, whatever it looks like (-P -battery.pid, -vP -a.pid,
         * --pid -b.pid), and never mistaken for a mode option. */
        int mode_opt = tok[i][0] == '-' && (tok[i][1] == 'a' || tok[i][1] == 'b');
        int operand = pd_takes_operand(tok[i]) && i + 1 < n;
        oargv[no++] = tok[i];                        /* rollback keeps everything */
        if (operand) oargv[no++] = tok[i + 1];
        /* The new list drops any earlier -a/-b (value separate or attached) so
         * repeated mode changes do not grow it past the token limit. */
        if (mode_opt) { if (operand) i++; continue; }
        nargv[nn++] = tok[i];
        if (operand) nargv[nn++] = tok[++i];
    }
    oargv[no] = NULL;
    nargv[nn++] = (char *)"-a"; nargv[nn++] = (char *)mode;
    nargv[nn++] = (char *)"-b"; nargv[nn++] = (char *)mode;
    nargv[nn] = NULL;

    syslog(LOG_NOTICE, "uid=%u powerd restart pid=%d exe=%s mode=%s",
        (unsigned)getuid(), (int)old, path, mode);

    if (kill(old, SIGTERM) != 0)
        return errno == ESRCH ? EX_TEMPFAIL : errno_to_exit(errno);
    if (pd_wait_gone(old, PD_STOP_SECS) != 0) {
        syslog(LOG_WARNING, "powerd pid=%d did not exit after SIGTERM", (int)old);
        return EX_TEMPFAIL;                          /* never escalate to SIGKILL */
    }
    if (pd_start(path, nargv, old)) return EX_OK;

    syslog(LOG_WARNING, "powerd did not start with mode %s; restoring original arguments", mode);
    rc = pd_start(path, oargv, old) ? EX_TEMPFAIL : EX_OSERR;
    syslog(LOG_WARNING, "powerd rollback %s", rc == EX_TEMPFAIL ? "succeeded" : "FAILED: no power daemon is running");
    return rc;
}

/*
 * Frequency pinning (non-HWP drivers only).
 *
 * dev.cpu.0.freq (kern_cpu.c cpufreq_curr_sysctl) takes a MHz value, picks the
 * *nearest* level on every cpufreq device and calls CPUFREQ_SET with
 * CPUFREQ_PRIO_USER, the same priority powerd uses, so a running powerd would
 * undo it within one poll. Therefore: refuse while any process is named
 * powerd/powerd++/powerdxx (fail closed if the table cannot be read), and
 * accept only a value that is exactly one of dev.cpu.0.freq_levels, so the
 * kernel's "nearest" matching can never pick a level the caller did not name.
 * Drivers that offer no settings (hwpstate_intel, AMD CPPC: CPUFREQ_FLAG_INFO_ONLY)
 * publish freq_levels "0", which is rejected as unavailable.
 */
static int any_power_daemon(void) {
    struct kinfo_proc *kp = NULL;
    ssize_t len = pd_procs(&kp);
    int n = 0;
    if (len < 0) return -1;
    for (size_t i = 0; i < (size_t)len / sizeof(*kp); i++)
        if (pd_comm_ok(kp[i].ki_comm)) n++;
    free(kp);
    return n;
}

/* Is `mhz` exactly the frequency of one "freq/power" entry of `levels`? */
static int level_listed(const char *levels, long mhz) {
    const char *p = levels;
    while (*p != '\0') {
        long f = 0; int nd = 0;
        while (*p == ' ') p++;
        for (; *p >= '0' && *p <= '9' && nd < 9; p++, nd++) f = f * 10 + (*p - '0');
        if (nd == 0 || *p != '/') return 0;              /* malformed: trust nothing */
        p++;
        if (*p == '-') p++;                              /* power may be -1 (unknown) */
        for (nd = 0; *p >= '0' && *p <= '9'; p++) nd++;
        if (nd == 0 || (*p != ' ' && *p != '\0')) return 0;
        if (f == mhz && f > 0) return 1;
    }
    return 0;
}

static int do_freq(long mhz) {
    static char levels[4096];
    size_t sz = sizeof(levels);
    int v = (int)mhz, now = 0, r;
    size_t nsz = sizeof(now);

    r = any_power_daemon();
    if (r < 0) return EX_TEMPFAIL;
    if (r > 0) return EX_CONFIG;                          /* it would undo the pin */
    memset(levels, 0, sizeof(levels));
    if (sysctlbyname("dev.cpu.0.freq_levels", levels, &sz, NULL, 0) != 0)
        return errno == ENOMEM ? EX_TEMPFAIL : EX_UNAVAILABLE;   /* too long is not "absent" */
    levels[sizeof(levels) - 1] = '\0';
    if (strcmp(levels, "0") == 0 || levels[0] == '\0') return EX_UNAVAILABLE;
    if (!level_listed(levels, mhz)) return EX_USAGE;
    if (sysctlbyname("dev.cpu.0.freq", NULL, NULL, &v, sizeof(v)) != 0) return errno_to_exit(errno);
    if (sysctlbyname("dev.cpu.0.freq", &now, &nsz, NULL, 0) != 0 || now != v) return EX_TEMPFAIL;
    return EX_OK;
}

/* ------------------------------ plumbing ------------------------------ */

/* Descriptors 0-2 must exist, or a later open()/syslog socket could land on
 * them and be written to by mistake. */
static void secure_stdio(void) {
    for (int fd = 0; fd <= 2; fd++) {
        if (fcntl(fd, F_GETFD) == -1) {
            int nfd = open("/dev/null", O_RDWR);
            if (nfd == -1) _exit(EX_OSERR);
            if (nfd != fd) { close(nfd); _exit(EX_OSERR); }
        }
    }
}

#ifndef MONBSD_CTL_LOCK
#define MONBSD_CTL_LOCK "/var/run/monbsd-ctl.lock"
#endif

/* Returns 0 with the lock held for the life of the process; -1 if another
 * helper holds it or the lock file is not a plain root-owned file. */
static int g_ctl_lock_fd = -1;

static int take_ctl_lock(void) {
    struct stat st;
    int fd;
    if (g_ctl_lock_fd >= 0) return 0;          /* already ours (tests call main() repeatedly) */
    fd = open(MONBSD_CTL_LOCK, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) { close(fd); return -1; }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) { close(fd); return -1; }
    g_ctl_lock_fd = fd;                        /* kept open until exit */
    return 0;
}

static int usage(void) {
    fprintf(stderr, "usage: monbsd-ctl version | epp <0-255> | cx <C1-C8|Cmax> |\n       freq <MHz> | powerd <max|min|adaptive|hiadaptive>\n");
    return EX_USAGE;
}

int main(int argc, char **argv) {
    int rc, n = 0;
    long v;
    char cx[8];
    struct group *gr;

    secure_stdio();
    closefrom(3);
    umask(077);
    signal(SIGPIPE, SIG_IGN);
    /* The helper shares monbsd's terminal and process group. A Ctrl+C, a
     * closed terminal or a group kill must not stop it halfway through
     * restarting powerd; only SIGKILL (monbsd's timeout) can. pd_spawn()
     * restores the default dispositions for the daemon it starts. */
    signal(SIGINT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    if (clearenv() != 0) return EX_OSERR;
    openlog("monbsd-ctl", LOG_PID, LOG_AUTH);

    if (argc < 2) return usage();

    gr = getgrnam(MONBSD_CTL_GROUP);
    if (gr == NULL || !caller_in_group(gr->gr_gid)) {
        syslog(LOG_WARNING, "uid=%u denied: not in group %s", (unsigned)getuid(), MONBSD_CTL_GROUP);
        fprintf(stderr, "monbsd-ctl: not permitted\n");
        return EX_NOPERM;
    }

    if (strcmp(argv[1], "version") == 0 && argc == 2) {
        puts("monbsd-ctl " CTL_VERSION);
        return EX_OK;
    }
    /* One verb at a time system-wide: two powerd restarts or EPP fan-outs
     * running together would race. flock(2) is released by the kernel when
     * we exit, so a crash cannot leave it stuck. */
    if (take_ctl_lock() != 0) {
        syslog(LOG_NOTICE, "uid=%u busy: another monbsd-ctl is running", (unsigned)getuid());
        fprintf(stderr, "monbsd-ctl: busy\n");
        return EX_TEMPFAIL;
    }
    if (strcmp(argv[1], "epp") == 0 && argc == 3) {
        if (parse_uint(argv[2], 0, 255, &v) != 0) {
            syslog(LOG_NOTICE, "uid=%u epp rejected: invalid argument", (unsigned)getuid());
            return usage();
        }
        rc = do_epp(v, &n);
        syslog(LOG_NOTICE, "uid=%u epp=%ld cpus=%d result=%d", (unsigned)getuid(), v, n, rc);
        return rc;
    }
    if (strcmp(argv[1], "cx") == 0 && argc == 3) {
        if (parse_cx(argv[2], cx) != 0) {
            syslog(LOG_NOTICE, "uid=%u cx rejected: invalid argument", (unsigned)getuid());
            return usage();
        }
        rc = do_cx(cx);
        syslog(LOG_NOTICE, "uid=%u cx=%s result=%d", (unsigned)getuid(), cx, rc);
        return rc;
    }
    if (strcmp(argv[1], "freq") == 0 && argc == 3) {
        if (parse_uint(argv[2], 1, 100000, &v) != 0) {
            syslog(LOG_NOTICE, "uid=%u freq rejected: invalid argument", (unsigned)getuid());
            return usage();
        }
        rc = do_freq(v);
        syslog(LOG_NOTICE, "uid=%u freq=%ld result=%d", (unsigned)getuid(), v, rc);
        return rc;
    }
    if (strcmp(argv[1], "powerd") == 0 && argc == 3) {
        if (!pd_mode_ok(argv[2])) {
            syslog(LOG_NOTICE, "uid=%u powerd rejected: invalid argument", (unsigned)getuid());
            return usage();
        }
        rc = do_powerd(argv[2]);
        syslog(LOG_NOTICE, "uid=%u powerd=%s result=%d", (unsigned)getuid(), argv[2], rc);
        return rc;
    }
    syslog(LOG_NOTICE, "uid=%u rejected: unknown verb or arity", (unsigned)getuid());
    return usage();
}
