/*
 * Tests monbsd's keyboard state machine, two-press confirmation, footer
 * width guarantee, per-user instance lock and --check report.
 * Exit codes: 0 ok, 1 failure.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define MONBSD_CTL_PATH "./monbsd_fake_ctl.sh"
#define main monbsd_main
#include "../src/monbsd.c"
#undef main

static int failures;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); failures++; } } while (0)

static int feed_all(const char *s, int *cmds) {
    int n = 0;
    key_reset();
    for (; *s; s++) { int k = key_feed((unsigned char)*s); if (k) cmds[n++] = k; }
    return n;
}

int main(void) {
    int c[16], n;

    /* escape sequences must never yield commands */
    n = feed_all("\033[F", c);      CHECK(n == 0, "End key (ESC [ F) is not 'f'");
    n = feed_all("\033OP", c);      CHECK(n == 0, "F1 (ESC O P) is not 'p'");
    n = feed_all("\033OQ", c);      CHECK(n == 0, "F2 (ESC O Q) is not quit");
    n = feed_all("\033[1;5C", c);   CHECK(n == 0, "Ctrl+Right is swallowed whole");
    n = feed_all("\033[2 q", c);   CHECK(n == 0, "CSI with an intermediate byte (DECSCUSR) ends at its final q");
    n = feed_all("\033\003", c); CHECK(n == 1 && c[0] == 3, "Ctrl+C right after ESC still quits");
    n = feed_all("\033[1\003", c); CHECK(n == 1 && c[0] == 3, "Ctrl+C inside a CSI still quits");
    n = feed_all("\033x", c);       CHECK(n == 0, "Alt+x is dropped");
    n = feed_all("\033[Ae", c);     CHECK(n == 1 && c[0] == 'e', "command right after a sequence works");
    n = feed_all("exfpqQ\003", c);  CHECK(n == 7 && c[0] == 'e' && c[5] == 'Q' && c[6] == 3, "plain commands pass");
    n = feed_all("EXFPaz ", c);     CHECK(n == 0, "uppercase (except Q) and other keys ignored");

    /* a sequence split across frames (reads) stays swallowed; a stale one expires */
    key_reset(); g_key_now_ms = 1000;
    CHECK(key_feed(0x1b) == 0 && key_feed('O') == 0, "F2 first half");
    key_expire(1500);                                        /* next frame, within the limit */
    CHECK(key_feed('Q') == 0, "F2 second half in the next frame is not quit");
    key_reset(); g_key_now_ms = 1000; key_feed(0x1b);
    key_expire(1000 + KEY_SEQ_MS + 1);
    CHECK(key_feed('e') == 'e', "an abandoned lone ESC expires and does not eat later commands");

    /* two-press confirmation */
    struct mon_data d; memset(&d, 0, sizeof(d));
    g_confirm_key = 0;
    CHECK(ctl_confirm('p', "prompt") == 0, "first press only arms");
    CHECK(strstr(g_ctl_msg, "prompt") != NULL, "prompt is shown");
    CHECK(ctl_confirm('p', "prompt") == 1, "second press confirms");
    CHECK(ctl_confirm('p', "prompt") == 0, "confirmation is consumed");
    ctl_confirm('f', "p2"); g_confirm_deadline_ms = 0;      /* 3 s have passed */
    CHECK(ctl_confirm('f', "p2") == 0, "late second press does not confirm");
    ctl_confirm('p', "p3"); handle_command(&d, 'e');
    CHECK(g_confirm_key == 0, "another command cancels the pending confirmation");

    /* footer never exceeds width-1 and is exactly width-1 wide */
    char f[512];
    for (int w = 0; w <= 300; w++) {
        build_footer(f, sizeof(f), w);
        size_t want = w > 1 ? (size_t)(w - 1) : 0;
        if (want >= sizeof(f)) want = sizeof(f) - 1;
        if (strlen(f) != want) { fprintf(stderr, "FAIL: footer width %d -> %zu\n", w, strlen(f)); failures++; break; }
    }

    /* instance lock */
    const char *lp = "./monbsd_test.lock";
    pid_t h;
    unlink(lp);
    CHECK(acquire_instance_lock(lp, &h) == 0, "first lock acquired");
    int saved = g_lock_fd; g_lock_fd = -1;
    CHECK(acquire_instance_lock(lp, &h) == -1 && h == getpid(), "second lock refused, holder pid reported");
    g_lock_fd = saved;
    close(g_lock_fd); g_lock_fd = -1;
    CHECK(acquire_instance_lock(lp, &h) == 0, "lock free again once the holder is gone");
    close(g_lock_fd); g_lock_fd = -1;
    unlink(lp);
    CHECK(symlink("/etc/passwd", lp) == 0, "symlink set up");
    CHECK(acquire_instance_lock(lp, &h) == -2, "symlinked lock file refused (O_NOFOLLOW)");
    unlink(lp);
    CHECK(acquire_instance_lock("/nonexistent-dir/x.lock", &h) == -2, "unusable path -> carry on");

    /* --check runs to completion and reports */
    FILE *o = tmpfile();
    char buf[8192] = "";
    run_check(o);
    rewind(o);
    size_t got = fread(buf, 1, sizeof(buf) - 1, o); buf[got] = '\0';
    CHECK(strstr(buf, "configuration check") && strstr(buf, "warning(s)"), "check prints header and summary");
    fclose(o);

    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    puts("test_ui_logic: all checks passed");
    return 0;
}
