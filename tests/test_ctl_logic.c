/*
 * Logic test for src/monbsd-ctl.c against a fake sysctl table: argument
 * validation (including hostile strings), per-CPU EPP fan-out, driver
 * selection from dev.cpufreq.0.freq_driver, AMD-without-CPPC and error mapping,
 * Cx string handling. No privilege or hardware needed.
 * Exit codes: 0 ok, 1 failure.
 */
#include <sys/types.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define MONBSD_CTL_LOCK "./monbsd_test_ctl.lock"
#define main ctl_main
#include "../src/monbsd-ctl.c"
#undef main

struct node { const char *name; const char *sval; int writable; int werr; int isint; int ival; };
static struct node table[64];
static int ntable;
static char wlog[64][64];     /* "name=value" of every write, in order */
static int nwlog;

static void reset(void) { ntable = 0; nwlog = 0; memset(table, 0, sizeof(table)); }
static void add_s(const char *n, const char *v) { table[ntable].name = n; table[ntable++].sval = v; }
static void add_i(const char *n, int v) { table[ntable].name = n; table[ntable].isint = 1; table[ntable++].ival = v; }
static void add_w(const char *n, int werr) { table[ntable].name = n; table[ntable].writable = 1; table[ntable++].werr = werr; }

int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, const void *newp, size_t newlen) {
    for (int i = 0; i < ntable; i++) {
        if (strcmp(table[i].name, name) != 0) continue;
        if (newp != NULL) {
            if (!table[i].writable) { errno = EPERM; return -1; }
            if (table[i].werr) { errno = table[i].werr; return -1; }
            if (nwlog < 64) {
                if (newlen == sizeof(int)) { int v; memcpy(&v, newp, sizeof(v)); snprintf(wlog[nwlog], 64, "%s=%d", name, v); }
                else snprintf(wlog[nwlog], 64, "%s=%.*s", name, (int)newlen, (const char *)newp);
                nwlog++;
            }
            return 0;
        }
        if (table[i].isint && oldp) {
            if (*oldlenp < sizeof(int)) { errno = ENOMEM; return -1; }
            memcpy(oldp, &table[i].ival, sizeof(int)); *oldlenp = sizeof(int);
            return 0;
        }
        if (table[i].sval && oldp) {
            size_t need = strlen(table[i].sval) + 1;
            if (*oldlenp < need) { errno = ENOMEM; return -1; }
            memcpy(oldp, table[i].sval, need); *oldlenp = need;
        }
        return 0;
    }
    errno = ENOENT;
    return -1;
}

/* Fakes for driving ctl_main() itself: the group lookup answers with the
 * caller's own group, and the process table is empty (no power daemon). */
#include <grp.h>
#include <signal.h>
static int deny_group;
struct group *getgrnam(const char *name) {
    static struct group g;
    (void)name;
    g.gr_name = (char *)"fake";
    g.gr_gid = deny_group ? (gid_t)4000000000u : getgid();
    return &g;
}
static const char *g_descr = "";        /* description the fake kernel gives for any epp node */
int sysctlnametomib(const char *name, int *mib, size_t *len) {
    (void)name; mib[0] = 1; mib[1] = 2; mib[2] = 3; *len = 3; return 0;
}
int sysctl(const int *mib, unsigned len, void *oldp, size_t *oldlenp, const void *newp, size_t newlen) {
    (void)len; (void)newp; (void)newlen;
    if (mib[0] == CTL_SYSCTL && mib[1] == CTL_SYSCTL_OIDDESCR && oldp != NULL) {
        size_t n = strlen(g_descr) + 1;
        if (*oldlenp < n) { errno = ENOMEM; return -1; }
        memcpy(oldp, g_descr, n); *oldlenp = n; return 0;
    }
    *oldlenp = 0;
    return 0;
}

static int run_main(const char *a1, const char *a2, const char *a3) {
    char *argv[5] = {(char *)"monbsd-ctl", (char *)a1, (char *)a2, (char *)a3, NULL};
    int argc = a1 == NULL ? 1 : a2 == NULL ? 2 : a3 == NULL ? 3 : 4;
    return ctl_main(argc, argv);
}

static int failures;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); failures++; } } while (0)

int main(void) {
    long v; char cx[8]; int n;

    /* ---- parse_uint: only plain decimal in range ---- */
    CHECK(parse_uint("0", 0, 255, &v) == 0 && v == 0, "0");
    CHECK(parse_uint("255", 0, 255, &v) == 0 && v == 255, "255");
    CHECK(parse_uint("256", 0, 255, &v) != 0, "256 out of range");
    const char *bad[] = {"", " 5", "5 ", "-1", "+5", "0x10", "1e2", "5;reboot", "5\n", "99999999999999999999",
                         "1234567890", "٣", "1 2", "5\x7f"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(parse_uint(bad[i], 0, 255, &v) != 0, bad[i][0] ? "hostile/malformed number rejected" : "empty rejected");
    CHECK(parse_uint(NULL, 0, 255, &v) != 0, "NULL rejected");

    /* ---- parse_cx ---- */
    CHECK(parse_cx("C1", cx) == 0 && strcmp(cx, "C1") == 0, "C1");
    CHECK(parse_cx("C8", cx) == 0 && strcmp(cx, "C8") == 0, "C8");
    CHECK(parse_cx("Cmax", cx) == 0 && strcmp(cx, "Cmax") == 0, "Cmax");
    const char *badcx[] = {"C0", "C9", "C10", "c3", "cmax", "CMAX", "C", "", "C3x", "C 3", "3", "C-1", "C3;x", "Cmax "};
    for (size_t i = 0; i < sizeof(badcx) / sizeof(badcx[0]); i++)
        CHECK(parse_cx(badcx[i], cx) != 0, "invalid Cx rejected");

    /* ---- EPP: Intel, 4 CPUs -> exactly four writes, nothing past the last unit ---- */
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    for (int i = 0; i < 4; i++) {
        static char nm[4][40];
        snprintf(nm[i], sizeof(nm[i]), "dev.hwpstate_intel.%d.epp", i);
        add_w(nm[i], 0);
    }
    CHECK(do_epp(128, &n) == EX_OK && n == 4 && nwlog == 4, "Intel EPP written on all 4 CPUs");
    CHECK(strcmp(wlog[0], "dev.hwpstate_intel.0.epp=128") == 0 && strcmp(wlog[3], "dev.hwpstate_intel.3.epp=128") == 0, "EPP names and values");

    /* ---- EPP: the driver name lives on the cpufreq device (kern_cpu.c);
     * a dev.cpu.0.freq_driver node is never consulted ---- */
    reset();
    add_s("dev.cpu.0.freq_driver", "hwpstate_intel0");
    add_w("dev.hwpstate_intel.0.epp", 0);
    CHECK(do_epp(50, &n) == EX_UNAVAILABLE && nwlog == 0, "driver read from dev.cpufreq.0, not dev.cpu.0");

    /* ---- EPP: AMD with CPPC ---- */
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_amd0");
    add_w("dev.hwpstate_amd.0.epp", 0);
    CHECK(do_epp(0, &n) == EX_OK && n == 1 && strcmp(wlog[0], "dev.hwpstate_amd.0.epp=0") == 0, "AMD CPPC EPP");

    /* ---- EPP scale: the kernel's own description decides the upper bound ---- */
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    add_w("dev.hwpstate_intel.0.epp", 0);
    g_descr = "Efficiency/Performance Preference (range from 0, most performant, through 100, most efficient)";
    CHECK(do_epp(128, &n) == EX_USAGE && nwlog == 0, "14.x/15.0 scale (0-100): 128 refused, nothing written");
    CHECK(do_epp(100, &n) == EX_OK && nwlog == 1, "14.x/15.0 scale: 100 accepted");
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    add_w("dev.hwpstate_intel.0.epp", 0);
    g_descr = "Efficiency/Performance Preference (range from 0, most performant, through 255, most efficient)";
    CHECK(do_epp(128, &n) == EX_OK && nwlog == 1, "main scale (0-255): 128 accepted");
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_amd0");
    add_w("dev.hwpstate_amd.0.epp", 0);
    g_descr = "Efficiency/Performance Preference (from 0, most performant, to 255, most efficient)";
    CHECK(do_epp(255, &n) == EX_OK && nwlog == 1, "AMD CPPC description (\"to 255\") understood");
    g_descr = "";

    /* ---- EPP: AMD Cool'n'Quiet (no epp node) -> unavailable, no write ---- */
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_amd0");
    CHECK(do_epp(64, &n) == EX_UNAVAILABLE && nwlog == 0, "AMD without CPPC: unavailable");

    /* ---- EPP: other drivers are never touched ---- */
    reset();
    add_s("dev.cpufreq.0.freq_driver", "est0");
    CHECK(do_epp(64, &n) == EX_UNAVAILABLE && nwlog == 0, "est(4): unavailable");
    /* even if a writable AMD/Intel node exists, the owning driver decides */
    reset();
    add_s("dev.cpufreq.0.freq_driver", "est0");
    add_w("dev.hwpstate_amd.0.epp", 0);
    add_w("dev.hwpstate_intel.0.epp", 0);
    CHECK(do_epp(64, &n) == EX_UNAVAILABLE && nwlog == 0, "driver mismatch: existing nodes untouched");
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_amd0");
    add_w("dev.hwpstate_intel.0.epp", 0);
    CHECK(do_epp(64, &n) == EX_UNAVAILABLE && nwlog == 0, "AMD driver never writes Intel nodes");
    reset();
    CHECK(do_epp(64, &n) == EX_UNAVAILABLE, "no cpufreq driver: unavailable");
    /* a driver string that merely starts like ours but is longer is still ours by prefix: unit digits only follow */
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    add_w("dev.hwpstate_intel.0.epp", ENODEV);
    CHECK(do_epp(64, &n) == EX_UNAVAILABLE, "ENODEV (no EPP/EPB support) -> unavailable");
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    add_w("dev.hwpstate_intel.0.epp", EPERM);
    CHECK(do_epp(64, &n) == EX_NOPERM, "EPERM -> no permission");
    /* second CPU fails: partial write reported, not hidden */
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    add_w("dev.hwpstate_intel.0.epp", 0);
    add_w("dev.hwpstate_intel.1.epp", EIO);
    CHECK(do_epp(64, &n) == EX_TEMPFAIL && n == 1, "mid-way failure is reported with count");

    /* ---- EPP: a missing unit in the middle is skipped, and a shortfall is reported ---- */
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    add_i("kern.smp.maxid", 3); add_i("kern.smp.cpus", 4);
    add_w("dev.hwpstate_intel.0.epp", 0); add_w("dev.hwpstate_intel.1.epp", 0);
    add_w("dev.hwpstate_intel.3.epp", 0);                       /* unit 2 missing */
    CHECK(do_epp(64, &n) == EX_TEMPFAIL && n == 3 && strcmp(wlog[2], "dev.hwpstate_intel.3.epp=64") == 0,
          "gap skipped, units after it still written, shortfall reported");
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    add_i("kern.smp.maxid", 1); add_i("kern.smp.cpus", 2);
    add_w("dev.hwpstate_intel.0.epp", 0); add_w("dev.hwpstate_intel.1.epp", 0);
    CHECK(do_epp(64, &n) == EX_OK && n == 2, "every running CPU written -> ok");
    reset();
    add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    add_w("dev.hwpstate_intel.0.epp", 0); add_w("dev.hwpstate_intel.1.epp", 0);
    add_w("dev.hwpstate_intel.3.epp", 0);
    CHECK(do_epp(64, &n) == EX_OK && n == 2, "kernel gives no CPU count: old behaviour, stop at first gap");

    /* ---- Cx: string written exactly, never with trailing junk ---- */
    reset();
    add_w("hw.acpi.cpu.cx_lowest", 0);
    CHECK(do_cx("C3") == EX_OK && strcmp(wlog[0], "hw.acpi.cpu.cx_lowest=C3") == 0, "Cx write");
    reset();
    CHECK(do_cx("C2") == EX_UNAVAILABLE, "no ACPI cpu node: unavailable");

    /* ---- ctl_main(): verb dispatch, arity, validation, signal setup ---- */
    {
        deny_group = 0;
        reset();
        add_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
        add_w("dev.hwpstate_intel.0.epp", 0);
        add_w("hw.acpi.cpu.cx_lowest", 0);
        CHECK(run_main(NULL, NULL, NULL) == EX_USAGE, "no verb -> usage");
        CHECK(run_main("version", NULL, NULL) == EX_OK, "version");
        CHECK(run_main("version", "x", NULL) == EX_USAGE, "version takes no argument");
        CHECK(run_main("bogus", "1", NULL) == EX_USAGE, "unknown verb");
        CHECK(run_main("epp", "64", NULL) == EX_OK && nwlog == 1, "epp dispatched");
        CHECK(run_main("epp", NULL, NULL) == EX_USAGE, "epp needs an argument");
        CHECK(run_main("epp", "64", "extra") == EX_USAGE, "epp rejects extra arguments");
        CHECK(run_main("epp", "256", NULL) == EX_USAGE && nwlog == 1, "epp out of range writes nothing");
        CHECK(run_main("cx", "C2", NULL) == EX_OK && nwlog == 2, "cx dispatched");
        CHECK(run_main("cx", "c2", NULL) == EX_USAGE && nwlog == 2, "cx validated");
        CHECK(run_main("freq", NULL, NULL) == EX_USAGE, "freq needs an argument");
        CHECK(run_main("freq", "0", NULL) == EX_USAGE, "freq 0 rejected");
        CHECK(run_main("freq", "28x0", NULL) == EX_USAGE, "freq junk rejected");
        CHECK(run_main("freq", "2800", NULL) == EX_UNAVAILABLE, "freq dispatched (no levels node here)");
        CHECK(run_main("powerd", NULL, NULL) == EX_USAGE, "powerd needs an argument");
        CHECK(run_main("powerd", "Max", NULL) == EX_USAGE, "powerd mode validated");
        CHECK(run_main("powerd", "max", NULL) == EX_UNAVAILABLE, "powerd dispatched (no daemon in the fake table)");
        /* main() must leave these ignored: the helper shares monbsd's terminal */
        int sigs[] = {SIGINT, SIGHUP, SIGTERM, SIGQUIT, SIGPIPE};
        for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
            struct sigaction sa;
            CHECK(sigaction(sigs[i], NULL, &sa) == 0 && sa.sa_handler == SIG_IGN, "signal ignored by main()");
        }
        if (getuid() != 0) {      /* root is always allowed, so the denial path needs a non-root runner */
            deny_group = 1; int before = nwlog;
            CHECK(run_main("epp", "64", NULL) == EX_NOPERM && nwlog == before, "caller outside the group is refused");
            deny_group = 0;
        }
    }

    /* ---- group check ---- */
    CHECK(caller_in_group(getgid()), "own primary group accepted");
    CHECK(!caller_in_group((gid_t)4000000000u) || getuid() == 0, "foreign group rejected (unless root)");

    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    puts("ok");
    return 0;
}
