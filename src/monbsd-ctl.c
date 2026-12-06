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
 *
 * Phase 1 deliberately offers nothing else: no raw "name=value", no thermal
 * trip points, no passive-cooling switch, no AMD desired_performance.
 *
 * Install: mode 4750, owner root, group wheel (see the Makefile's
 * install-ctl). Authorization is the file mode plus a membership check on
 * MONBSD_CTL_GROUP below, as defence in depth.
 *
 * Hygiene for a setuid program: the environment is cleared, descriptors
 * above 2 are closed, descriptors 0-2 are guaranteed open, umask is 077,
 * every argument is validated in full before it is used, sysctl names are
 * built only from validated integers or from a fixed driver list, and each
 * request is logged to syslog(3) with the caller's real uid.
 *
 * Exit status (sysexits.h): 0 ok; 64 usage / invalid argument; 69 the
 * knob does not exist on this system; 75 transient failure (a later CPU
 * rejected a write); 77 not permitted.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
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
 * Energy/performance preference on every CPU. The node is per CPU
 * (dev.hwpstate_intel.N.epp / dev.hwpstate_amd.N.epp, N = CPU unit): both
 * drivers keep a request register per CPU, so each must be written. The
 * owning driver is taken from dev.cpu.0.freq_driver, never from the caller.
 * hwpstate_amd publishes "epp" only when CPPC is in use (hwpstate_amd.c,
 * HWPFL_USE_CPPC); without it the first lookup fails with ENOENT and the
 * result is EX_UNAVAILABLE. Stops at the first missing unit.
 */
static int do_epp(long value, int *nwritten) {
    char drv[32], name[64];
    const char *base;
    size_t sz = sizeof(drv);
    int v = (int)value;

    *nwritten = 0;
    memset(drv, 0, sizeof(drv));
    if (sysctlbyname("dev.cpu.0.freq_driver", drv, &sz, NULL, 0) != 0)
        return EX_UNAVAILABLE;
    drv[sizeof(drv) - 1] = '\0';
    if (strncmp(drv, "hwpstate_intel", 14) == 0) base = "dev.hwpstate_intel";
    else if (strncmp(drv, "hwpstate_amd", 12) == 0) base = "dev.hwpstate_amd";
    else return EX_UNAVAILABLE;

    for (int n = 0; n < MAX_CPU_UNITS; n++) {
        if (snprintf(name, sizeof(name), "%s.%d.epp", base, n) >= (int)sizeof(name))
            return EX_SOFTWARE;
        if (sysctlbyname(name, NULL, NULL, &v, sizeof(v)) != 0) {
            if (errno == ENOENT && n > 0) break;      /* past the last CPU */
            return errno_to_exit(errno);
        }
        (*nwritten)++;
    }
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

static int usage(void) {
    fprintf(stderr, "usage: monbsd-ctl version | epp <0-255> | cx <C1-C8|Cmax>\n");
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
    syslog(LOG_NOTICE, "uid=%u rejected: unknown verb or arity", (unsigned)getuid());
    return usage();
}
