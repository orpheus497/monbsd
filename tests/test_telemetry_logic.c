/*
 * Logic test for sysctl-driven telemetry in src/monbsd.c, against a fake
 * sysctl table that follows the node names/types verified in the FreeBSD
 * sources: IK (deci-Kelvin) ints for temperatures, linuxkpi sysfs
 * attributes as decimal *strings* under sys.class.drm.cardN, and
 * dev.drmn.N.%parent naming the owning vgapciN device. No hardware needed.
 * Exit codes: 0 ok, 1 failure.
 */
#include <sys/types.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define main monbsd_main
#include "../src/monbsd.c"
#undef main

struct node { const char *name; int ival; const char *sval; };
static struct node table[64];
static int ntable;
static void reset(void) { ntable = 0; memset(table, 0, sizeof(table)); }
static void set_i(const char *n, int v) { table[ntable].name = n; table[ntable++].ival = v; }
static void set_s(const char *n, const char *v) { table[ntable].name = n; table[ntable].sval = v; ntable++; }
static int K(double c) { return (int)(c * 10 + 2732); }   /* Celsius -> IK */

int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, const void *newp, size_t newlen) {
    (void)newp; (void)newlen;
    for (int i = 0; i < ntable; i++) {
        if (strcmp(table[i].name, name) != 0) continue;
        if (table[i].sval) {
            size_t need = strlen(table[i].sval) + 1;
            if (oldp == NULL) { *oldlenp = need; return 0; }
            if (*oldlenp < need) { errno = ENOMEM; return -1; }
            memcpy(oldp, table[i].sval, need); *oldlenp = need; return 0;
        }
        if (oldp) { if (*oldlenp < sizeof(int)) { errno = ENOMEM; return -1; } memcpy(oldp, &table[i].ival, sizeof(int)); }
        *oldlenp = sizeof(int);
        return 0;
    }
    errno = ENOENT;
    return -1;
}

static int failures;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); failures++; } } while (0)
#define NEAR(a, b) (((a) - (b)) < 0.05 && ((b) - (a)) < 0.05)

int main(void) {
    char src[8];
    struct mon_data d;

    /* --- CPU temperature: coretemp/amdtemp wins, hottest core reported --- */
    reset();
    set_i("dev.cpu.0.temperature", K(50.0)); set_i("dev.cpu.1.temperature", K(63.5));
    set_i("hw.acpi.thermal.tz0.temperature", K(40.0));
    double t = direct_cpu_temp(2, 40.0, src, sizeof(src));
    CHECK(NEAR(t, 63.5) && strcmp(src, "core") == 0, "hottest core from dev.cpu.N.temperature");

    /* no coretemp/amdtemp, no cpuctl: falls back to the ACPI zone */
    reset();
    t = direct_cpu_temp(4, 41.0, src, sizeof(src));
    CHECK(NEAR(t, 41.0) && strcmp(src, "acpi") == 0, "ACPI zone fallback");

    /* nothing at all: -1.0 and empty source (rendered as N/A, never -1.0 C) */
    t = direct_cpu_temp(4, -1.0, src, sizeof(src));
    CHECK(t < 0 && src[0] == '\0', "no sensor -> N/A");

    /* implausible readings are rejected (e.g. 0 K = 0 -> -273 C) */
    reset(); set_i("dev.cpu.0.temperature", 0);
    t = direct_cpu_temp(1, -1.0, src, sizeof(src));
    CHECK(t < 0, "0 K rejected");

    /* --- ACPI zones: hottest zone and its trip points --- */
    reset();
    set_i("hw.acpi.thermal.tz0.temperature", K(45.0));
    set_i("hw.acpi.thermal.tz1.temperature", K(71.0));
    set_i("hw.acpi.thermal.tz1._PSV", K(75.0));
    set_i("hw.acpi.thermal.tz1._HOT", K(90.0));
    set_i("hw.acpi.thermal.tz1._CRT", K(105.0));
    memset(&d, 0, sizeof(d));
    read_thermal_zone(&d);
    CHECK(NEAR(d.tz_temp, 71.0) && NEAR(d.tz_psv, 75.0) && NEAR(d.tz_hot, 90.0) && NEAR(d.tz_crt, 105.0), "hottest zone + trips");
    d.cpu_temp = 71.0; derive_thermal_state(&d);
    CHECK(strcmp(d.thermal_state, "Normal") == 0, "below _PSV is Normal");
    d.tz_temp = 76.0; derive_thermal_state(&d);
    CHECK(strcmp(d.thermal_state, "Passive cooling") == 0, "at/above _PSV");
    d.tz_temp = 91.0; derive_thermal_state(&d);
    CHECK(strcmp(d.thermal_state, "Hot") == 0, "at/above _HOT");
    d.tz_temp = 106.0; derive_thermal_state(&d);
    CHECK(strcmp(d.thermal_state, "Critical") == 0, "at/above _CRT");

    /* an implausible zone (below 0 C) is skipped, later zones are still read */
    reset();
    set_i("hw.acpi.thermal.tz0.temperature", K(-5.0));
    set_i("hw.acpi.thermal.tz1.temperature", K(66.0));
    memset(&d, 0, sizeof(d)); read_thermal_zone(&d);
    CHECK(NEAR(d.tz_temp, 66.0), "bogus tz0 does not hide tz1");

    reset(); memset(&d, 0, sizeof(d)); d.cpu_temp = -1.0;
    read_thermal_zone(&d); derive_thermal_state(&d);
    CHECK(d.tz_temp < 0 && strcmp(d.thermal_state, "N/A") == 0, "no zone, no cpu temp -> N/A");

    /* --- coretemp info --- */
    reset(); set_i("dev.cpu.0.coretemp.tjmax", K(100.0)); set_i("dev.cpu.0.coretemp.throttle_log", 1);
    memset(&d, 0, sizeof(d)); read_coretemp_info(&d);
    CHECK(NEAR(d.cpu_tjmax, 100.0) && d.cpu_tcc_tripped == 1, "coretemp tjmax/throttle_log");
    reset(); read_coretemp_info(&d);
    CHECK(d.cpu_tjmax < 0 && d.cpu_tcc_tripped == -1, "no coretemp (AMD): unknown, not zero");

    /* --- drm-kmod: parent mapping and Intel sysfs telemetry via string sysctls --- */
    reset();
    set_s("dev.drmn.0.%parent", "vgapci0");
    set_s("dev.drmn.1.%parent", "vgapci2");
    CHECK(find_drm_unit(0) == 0 && find_drm_unit(2) == 1, "vgapciN -> drmnM");
    CHECK(find_drm_unit(1) == -1, "no KMS driver attached -> -1");
    CHECK(find_drm_unit(-1) == -1, "no vgapci unit -> -1");

    reset();
    set_s("sys.class.drm.card0.gt_cur_freq_mhz", "350");
    set_s("sys.class.drm.card0.gt_act_freq_mhz", "300");
    set_s("sys.class.drm.card0.gt_RP0_freq_mhz", "1150");
    set_s("sys.class.drm.card0.gt.gt0.throttle_reason_status", "1");
    struct gpu_data g; memset(&g, 0, sizeof(g)); g.throttled = -1;
    read_intel_gpu(&g, 0);
    CHECK(g.freq_mhz == 350 && g.freq_act_mhz == 300 && g.freq_max_mhz == 1150 && g.throttled == 1, "i915 freq + throttle");

    /* unit 1 requested but only card0 answers: never show card0's numbers on unit 1 */
    memset(&g, 0, sizeof(g)); g.throttled = -1;
    read_intel_gpu(&g, 1);
    CHECK(g.freq_mhz == 0 && g.freq_act_mhz == 0 && g.throttled == -1, "no fallback to another card");

    /* drm-kmod absent: nothing invented */
    reset(); memset(&g, 0, sizeof(g)); g.throttled = -1;
    read_intel_gpu(&g, 0);
    CHECK(g.freq_mhz == 0 && g.freq_act_mhz == 0 && g.throttled == -1, "no drm-kmod -> untouched");

    /* garbage string attribute is rejected */
    reset(); set_s("x.y", "12abc"); set_s("x.z", "abc"); set_s("x.n", "-5");
    CHECK(read_lkpi_long("x.y") == 12, "strtol prefix accepted");
    CHECK(read_lkpi_long("x.z") == -1 && read_lkpi_long("x.n") == -1 && read_lkpi_long("x.none") == -1, "garbage/negative/missing -> -1");

    /* --- cpufreq driver and EPP: freq_driver is on the cpufreq device --- */
    reset();
    set_s("dev.cpufreq.0.freq_driver", "hwpstate_intel0");
    set_i("dev.hwpstate_intel.0.epp", 50);
    memset(&d, 0, sizeof(d));
    read_cpufreq_policy(&d);
    CHECK(strcmp(d.cpufreq_driver, "hwpstate_intel0") == 0 && d.epp == 50, "driver and EPP from dev.cpufreq.0.freq_driver");
    reset();
    set_s("dev.cpu.0.freq_driver", "hwpstate_intel0");
    set_i("dev.hwpstate_intel.0.epp", 50);
    memset(&d, 0, sizeof(d));
    read_cpufreq_policy(&d);
    CHECK(strcmp(d.cpufreq_driver, "N/A") == 0 && d.epp == -1, "dev.cpu.0.freq_driver is not a source");

    /* --- power daemon names: powerdxx ships as powerd++ (+ a powerdxx symlink) --- */
    CHECK(power_daemon_kind("powerd") == 1, "powerd");
    CHECK(power_daemon_kind("powerd++") == 2, "powerd++ (real binary name)");
    CHECK(power_daemon_kind("powerdxx") == 2, "powerdxx (symlink name)");
    CHECK(power_daemon_kind("upowerd") == 0 && power_daemon_kind("powerdns") == 0 &&
          power_daemon_kind("power") == 0 && power_daemon_kind("") == 0, "no substring matches");

    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    puts("ok");
    return 0;
}
