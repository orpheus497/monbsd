/*
 * Tests monbsd's side of the control path (run_ctl, ctl_cycle_epp,
 * ctl_cycle_cx, ctl_report) against a fake helper script in the current
 * directory: argument passing, exit-status mapping, "not installed",
 * and the timeout kill of a hung helper. No privilege needed.
 * Exit codes: 0 ok, 1 failure.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define MONBSD_CTL_PATH "./monbsd_fake_ctl.sh"
#define main monbsd_main
#include "../src/monbsd.c"
#undef main

static int failures;

/* The f key reads dev.cpu.0.freq live before choosing the next level; this
 * fake answers it (in MHz) when g_live_mhz > 0 and reports every other node,
 * and an unset frequency, as absent, so the test never reads the host. */
static int g_live_mhz;
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, const void *newp, size_t newlen) {
    (void)newp; (void)newlen;
    if (strcmp(name, "dev.cpu.0.freq") == 0 && g_live_mhz > 0 && oldp != NULL && *oldlenp >= sizeof(int)) {
        memcpy(oldp, &g_live_mhz, sizeof(int)); *oldlenp = sizeof(int); return 0;
    }
    errno = ENOENT;
    return -1;
}
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); failures++; } } while (0)

static void write_file(const char *path, const char *text, int mode) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fputs(text, f); fclose(f); chmod(path, mode);
}
static void fake(const char *body) {
    char script[512];
    snprintf(script, sizeof(script), "#!/bin/sh\necho \"$1 $2\" >> ./monbsd_fake_ctl.log\n%s\n", body);
    write_file("./monbsd_fake_ctl.sh", script, 0700);
}
static int last_call_is(const char *want) {
    FILE *f = fopen("./monbsd_fake_ctl.log", "r");
    char line[128] = "", all[128] = "";
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) strlcpy(all, line, sizeof(all));
    fclose(f);
    all[strcspn(all, "\n")] = '\0';
    return strcmp(all, want) == 0;
}
static int ncalls(void) {
    FILE *f = fopen("./monbsd_fake_ctl.log", "r"); int n = 0; char l[128];
    if (!f) return 0;
    while (fgets(l, sizeof(l), f)) n++;
    fclose(f); return n;
}

int main(void) {
    struct mon_data d; memset(&d, 0, sizeof(d));
    unlink("./monbsd_fake_ctl.log");

    fake("exit 0");
    CHECK(run_ctl("epp", "128") == 0 && last_call_is("epp 128"), "args reach the helper, exit 0");
    fake("exit 77");
    CHECK(run_ctl("cx", "C2") == 77, "exit status passed through");
    unlink("./monbsd_fake_ctl.sh");
    CHECK(run_ctl("epp", "0") == 127, "missing helper -> 127 (not installed)");

    ctl_report("EPP 64", 0);  CHECK(strstr(g_ctl_msg, "applied"), "report 0");
    ctl_report("EPP 64", 77); CHECK(strstr(g_ctl_msg, "wheel"), "report 77 mentions group");
    ctl_report("EPP 64", 127); CHECK(strstr(g_ctl_msg, "make install"), "report 127 mentions install");
    ctl_report("EPP 64", 69); CHECK(strstr(g_ctl_msg, "not available"), "report 69");

    /* EPP cycling: 64 -> 128, 255 -> wraps to 0, unavailable (-1) -> no call */
    fake("exit 0"); unlink("./monbsd_fake_ctl.log");
    d.epp = 64;  ctl_cycle_epp(&d); CHECK(last_call_is("epp 128"), "EPP 64 -> 128");
    d.epp = 255; ctl_cycle_epp(&d); CHECK(last_call_is("epp 0"), "EPP 255 wraps to 0");
    d.epp = 0;   ctl_cycle_epp(&d); CHECK(last_call_is("epp 64"), "EPP 0 -> 64");
    /* percent scale (FreeBSD 14.x / 15.0): presets 0, 25, 50, 100 */
    d.epp_max = 100;
    d.epp = 0;   ctl_cycle_epp(&d); CHECK(last_call_is("epp 25"), "percent scale: 0 -> 25");
    d.epp = 25;  ctl_cycle_epp(&d); CHECK(last_call_is("epp 50"), "percent scale: 25 -> 50");
    d.epp = 50;  ctl_cycle_epp(&d); CHECK(last_call_is("epp 100"), "percent scale: 50 -> 100");
    d.epp = 100; ctl_cycle_epp(&d); CHECK(last_call_is("epp 0"), "percent scale: 100 wraps to 0");
    d.epp_max = 255;
    d.epp = 128; ctl_cycle_epp(&d); CHECK(last_call_is("epp 255"), "raw scale: 128 -> 255");
    d.epp_max = 0;                          /* unknown: the raw presets, as before */
    int before = ncalls();
    d.epp = -1;  ctl_cycle_epp(&d);
    CHECK(ncalls() == before && strstr(g_ctl_msg, "not available"), "no EPP: helper not called");

    /* Cx cycling */
    d.cx_count = 3; strlcpy(d.cx_lowest, "C1", sizeof(d.cx_lowest));
    ctl_cycle_cx(&d); CHECK(last_call_is("cx C2"), "C1 -> C2");
    strlcpy(d.cx_lowest, "C3", sizeof(d.cx_lowest));
    ctl_cycle_cx(&d); CHECK(last_call_is("cx C1"), "C3 (deepest) wraps to C1");
    strlcpy(d.cx_lowest, "Cmax", sizeof(d.cx_lowest));
    ctl_cycle_cx(&d); CHECK(last_call_is("cx C1"), "Cmax counts as deepest -> C1");
    before = ncalls(); d.cx_count = 0; ctl_cycle_cx(&d);
    CHECK(ncalls() == before, "no C-state info: helper not called");

    /* powerd mode: current AC mode is read from the daemon's own argv */
    {
        static const char a1[] = "powerd\0-n\0adaptive\0-p\0" "100";
        static const char a2[] = "powerd\0-a\0max\0-b\0min";
        static const char a3[] = "powerd++\0--ac=minimum";
        static const char a4[] = "powerd\0-amin\0-a\0adp";
        static const char a5[] = "powerd\0-a\0bogus";
        static const char a6[] = "powerd++\0--ac\0hadp";
        static const char a7[] = "powerd\0-b\0max";
        CHECK(pd_ac_mode_from_args(a1, sizeof(a1) - 1) == 1, "no -a: default hiadaptive");
        CHECK(pd_ac_mode_from_args(a2, sizeof(a2) - 1) == 2, "-a max (battery -b ignored)");
        CHECK(pd_ac_mode_from_args(a3, sizeof(a3) - 1) == 3, "--ac=minimum");
        CHECK(pd_ac_mode_from_args(a4, sizeof(a4) - 1) == 0, "last -a wins; adp alias");
        CHECK(pd_ac_mode_from_args(a5, sizeof(a5) - 1) == 1, "unknown mode ignored");
        CHECK(pd_ac_mode_from_args(a6, sizeof(a6) - 1) == 1, "--ac hadp");
        CHECK(pd_ac_mode_from_args(a7, sizeof(a7) - 1) == 1, "-b alone does not change AC mode");
    }
    ctl_report("powerd mode max", 78); CHECK(strstr(g_ctl_msg, "refused"), "report 78");
    ctl_report("powerd mode max", 71); CHECK(strstr(g_ctl_msg, "no power daemon running"), "report 71 is loud");
    fake("exit 0"); unlink("./monbsd_fake_ctl.log");
    d.powerd_pid = 0; d.powerd_running = 0; before = ncalls(); ctl_cycle_powerd(&d);
    CHECK(ncalls() == before && strstr(g_ctl_msg, "no power daemon"), "no daemon: helper not called");
    d.powerd_running = d.powerdxx_running = 1; ctl_cycle_powerd(&d);
    CHECK(ncalls() == before && strstr(g_ctl_msg, "both"), "both daemons: helper not called");
    d.powerd_running = 1; d.powerdxx_running = 0; d.powerd_pid = 2147483000;   /* argv unreadable in this test */
    ctl_cycle_powerd(&d);
    CHECK(last_call_is("powerd adaptive"), "unreadable mode: cycle starts at its first entry");
    CHECK(strstr(g_ctl_msg, "was unknown"), "unreadable mode is stated, not guessed");
    CHECK(d.powerd_pid == 0 && g_pd_rescan == 1, "pid invalidated and rescan forced after a restart");
    CHECK(g_ctl_flashes == 1, "busy line drawn once before the blocking helper call");

    /* freq stepping */
    {
        int lv[8];
        CHECK(parse_freq_levels("3600/45000 2800/30000 1200/-1", lv, 8) == 3 && lv[0] == 3600 && lv[2] == 1200, "parse 3 levels");
        CHECK(parse_freq_levels("0", lv, 8) == 0 && parse_freq_levels("", lv, 8) == 0, "no levels");
        CHECK(parse_freq_levels("3600/1 junk", lv, 8) == 1, "stops at the first malformed entry");
        fake("exit 0"); unlink("./monbsd_fake_ctl.log");
        memset(&d, 0, sizeof(d));
        strlcpy(d.freq_levels, "3600/45000 2800/30000 1200/-1", sizeof(d.freq_levels));
        g_live_mhz = 3600; ctl_cycle_freq(&d); CHECK(last_call_is("freq 2800"), "3600 -> 2800");
        g_live_mhz = 2800; ctl_cycle_freq(&d); CHECK(last_call_is("freq 1200"), "2800 -> 1200");
        g_live_mhz = 1200; ctl_cycle_freq(&d); CHECK(last_call_is("freq 3600"), "lowest wraps to highest");
        g_live_mhz = 2700; ctl_cycle_freq(&d); CHECK(last_call_is("freq 1200"), "off-level current snaps to nearest");
        /* a quick second press: the cached reading still says 3600 but the
         * kernel already runs at 2800, so the next level is 1200 */
        d.cpu_freq_ghz = 3.6; g_live_mhz = 2800; ctl_cycle_freq(&d);
        CHECK(last_call_is("freq 1200") && d.cpu_freq_ghz > 2.79 && d.cpu_freq_ghz < 2.81, "live reading wins over the cached one");
        /* an unreadable frequency: no step from the stale cached value */
        int nbefore = ncalls(); d.cpu_freq_ghz = 3.6; g_live_mhz = 0; ctl_cycle_freq(&d);
        CHECK(ncalls() == nbefore && strstr(g_ctl_msg, "unavailable"), "unreadable frequency: helper not called");
        before = ncalls(); d.powerd_running = 1; ctl_cycle_freq(&d);
        CHECK(ncalls() == before && strstr(g_ctl_msg, "stop powerd"), "powerd running: helper not called");
        d.powerd_running = 0; d.freq_levels[0] = '\0'; ctl_cycle_freq(&d);
        CHECK(ncalls() == before && strstr(g_ctl_msg, "hardware-managed"), "no levels: helper not called");
    }

    /* hung helper is killed in ~3 s, not left running */
    fake("sleep 30");
    time_t t0 = time(NULL);
    int rc = run_ctl("epp", "64");
    time_t dt = time(NULL) - t0;
    CHECK(rc == -1 && dt >= 2 && dt <= 6, "hung helper times out and is killed");

    unlink("./monbsd_fake_ctl.sh"); unlink("./monbsd_fake_ctl.log");
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    puts("ok");
    return 0;
}
