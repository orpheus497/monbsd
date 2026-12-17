/*
 * Battery detection in src/monbsd.c against a fake sysctl table that follows
 * sys/dev/acpica/acpi_battery.c: hw.acpi.battery.state/life are int nodes;
 * ACPI_BATT_STAT_NOT_PRESENT is 0x7 (all of DISCHARG|CHARGING|CRITICAL), and
 * a failed _BST/_BIX makes the kernel report exactly that with life = -1.
 * Exit codes: 0 ok, 1 failure.
 */
#include <sys/types.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define main monbsd_main
#include "../src/monbsd.c"
#undef main

static int have_state, have_life, state_val, life_val, state_errno;

int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, const void *newp, size_t newlen) {
    (void)newp; (void)newlen;
    if (strcmp(name, "hw.acpi.battery.state") == 0) {
        if (!have_state) { errno = state_errno ? state_errno : ENOENT; return -1; }
        memcpy(oldp, &state_val, sizeof(int)); *oldlenp = sizeof(int); return 0;
    }
    if (strcmp(name, "hw.acpi.battery.life") == 0) {
        if (!have_life) { errno = ENOENT; return -1; }
        memcpy(oldp, &life_val, sizeof(int)); *oldlenp = sizeof(int); return 0;
    }
    errno = ENOENT;
    return -1;
}

static int failures;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); failures++; } } while (0)

static void feed(struct mon_data *d, int st, int life) {
    have_state = have_life = 1; state_val = st; life_val = life; state_errno = 0;
    battery_update(d);
}

int main(void) {
    struct mon_data d; memset(&d, 0, sizeof(d)); d.acline = 1;

    /* the original bug: a single state bit must not mean "no battery" */
    feed(&d, ACPI_BATT_STAT_DISCHARG, 80);
    CHECK(d.has_battery && strcmp(d.bat_state, "Discharging") == 0 && strcmp(d.bat_source, "Battery") == 0 && d.bat_life == 80, "discharging (0x1) is a battery");
    feed(&d, ACPI_BATT_STAT_CHARGING, 81);
    CHECK(d.has_battery && strcmp(d.bat_state, "Charging") == 0 && strcmp(d.bat_source, "AC Power") == 0, "charging (0x2) is a battery");
    feed(&d, ACPI_BATT_STAT_CRITICAL, 3);
    CHECK(d.has_battery && strcmp(d.bat_state, "Critical") == 0, "critical (0x4) is a battery");
    feed(&d, 0, 100);
    CHECK(d.has_battery && strcmp(d.bat_state, "Full") == 0, "idle at 100% is Full");
    feed(&d, 0, 60);
    CHECK(strcmp(d.bat_state, "Idle") == 0, "idle below 100% is Idle");
    feed(&d, ACPI_BATT_STAT_INVALID, 50);
    CHECK(d.has_battery && strcmp(d.bat_state, "Invalid") == 0, "charging+discharging is reported Invalid, still a battery");

    /* a failed read between two good ones keeps the last good value */
    feed(&d, ACPI_BATT_STAT_DISCHARG, 70);
    have_state = 1; state_val = ACPI_BATT_STAT_NOT_PRESENT; have_life = 1; life_val = -1;     /* kernel's reset sample */
    battery_update(&d);
    CHECK(d.has_battery && d.bat_life == 70 && strcmp(d.bat_state, "Discharging") == 0, "NOT_PRESENT sample after a good one is held");
    have_state = 0; state_errno = EIO; have_life = 0;                                         /* read error */
    battery_update(&d);
    CHECK(d.has_battery && d.bat_life == 70 && strcmp(d.bat_source, "Battery") == 0, "failed read after a good one is held");
    feed(&d, ACPI_BATT_STAT_DISCHARG, 69);
    CHECK(d.bat_life == 69 && d.has_battery, "next good read replaces the held value and resets the count");

    /* unknown percentage with a valid state keeps the last known percentage */
    feed(&d, ACPI_BATT_STAT_CHARGING, 55);
    feed(&d, ACPI_BATT_STAT_CHARGING, -1);
    CHECK(d.bat_life == 55 && strcmp(d.bat_state, "Charging") == 0, "life -1 with a valid state keeps the last percentage");

    /* held only briefly: a persistent NOT_PRESENT becomes "No battery" */
    feed(&d, ACPI_BATT_STAT_DISCHARG, 40);
    int shown = 0;
    for (int i = 0; i < BAT_HOLD_CALLS + 5; i++) {
        have_state = 1; state_val = ACPI_BATT_STAT_NOT_PRESENT; have_life = 1; life_val = -1;
        battery_update(&d);
        if (d.has_battery) shown++;
    }
    CHECK(shown == BAT_HOLD_CALLS, "held for exactly BAT_HOLD_CALLS invalid samples");
    CHECK(!d.has_battery && strcmp(d.bat_state, "No battery") == 0, "then reported absent");

    /* never seen a battery: NOT_PRESENT is reported at once */
    memset(&g_bat, 0, sizeof(g_bat));
    have_state = 1; state_val = ACPI_BATT_STAT_NOT_PRESENT; have_life = 1; life_val = -1;
    battery_update(&d);
    CHECK(!d.has_battery && strcmp(d.bat_state, "No battery") == 0, "desktop: no battery from the first sample");

    /* nodes truly absent (ENOENT) drop at once even after a good sample */
    feed(&d, ACPI_BATT_STAT_DISCHARG, 90);
    have_state = have_life = 0; state_errno = ENOENT;
    battery_update(&d);
    CHECK(!d.has_battery && strcmp(d.bat_state, "No battery") == 0, "ENOENT = no battery driver: no hold");

    /* only the life node answers: use the AC line for the state */
    memset(&g_bat, 0, sizeof(g_bat));
    have_state = 0; state_errno = ENOENT; have_life = 1; life_val = 64; d.acline = 0;
    battery_update(&d);
    CHECK(d.has_battery && d.bat_life == 64 && strcmp(d.bat_source, "Battery") == 0 && strcmp(d.bat_state, "Discharging") == 0, "state node missing: life + acline=0 -> Discharging");
    d.acline = 1;
    battery_update(&d);
    CHECK(strcmp(d.bat_source, "AC Power") == 0 && strcmp(d.bat_state, "Charging") == 0, "state node missing: life + acline=1 -> Charging");

    /* a transient failure of an EXISTING state node keeps the last good state (even Critical) */
    memset(&g_bat, 0, sizeof(g_bat)); d.acline = 1;
    feed(&d, ACPI_BATT_STAT_CRITICAL, 4);
    have_state = 0; state_errno = EIO; have_life = 1; life_val = 3;
    battery_update(&d);
    CHECK(strcmp(d.bat_state, "Critical") == 0 && strcmp(d.bat_source, "Battery") == 0, "state EIO + life ok: Critical is held, not inferred");
    CHECK(d.bat_life == 3 && g_bat.misses == 1, "held state takes the fresh percentage and does not reset the hold counter");

    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    puts("test_battery_logic: all checks passed");
    return 0;
}
