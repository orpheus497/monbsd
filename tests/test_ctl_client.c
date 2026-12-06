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
    ctl_report("EPP 64", 127); CHECK(strstr(g_ctl_msg, "install-ctl"), "report 127 mentions install");
    ctl_report("EPP 64", 69); CHECK(strstr(g_ctl_msg, "not available"), "report 69");

    /* EPP cycling: 64 -> 128, 255 -> wraps to 0, unavailable (-1) -> no call */
    fake("exit 0"); unlink("./monbsd_fake_ctl.log");
    d.epp = 64;  ctl_cycle_epp(&d); CHECK(last_call_is("epp 128"), "EPP 64 -> 128");
    d.epp = 255; ctl_cycle_epp(&d); CHECK(last_call_is("epp 0"), "EPP 255 wraps to 0");
    d.epp = 0;   ctl_cycle_epp(&d); CHECK(last_call_is("epp 64"), "EPP 0 -> 64");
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
