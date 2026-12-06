/*
 * Logic test for the "powerd" and "freq" verbs of src/monbsd-ctl.c against a
 * fake process table, fake kill/exec and a fake cpufreq sysctl pair: which processes are trusted, how the running
 * daemon's own arguments are reused, stop/start/rollback behaviour, and
 * argument validation. Uses a real fork() (so the child-side setup runs) with
 * execv, setuid & co. interposed; no privilege or hardware needed.
 * Exit codes: 0 ok, 1 failure.
 */
#include <sys/types.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define PD_STOP_SECS 1
#define PD_START_SECS 1
#define main ctl_main
#include "../src/monbsd-ctl.c"
#undef main

struct fproc {
    pid_t pid; const char *comm; unsigned uid, ruid; uint64_t tdev;
    const char *path; const char *args; size_t argslen;
    int alive, dies_on_term;
};
static struct fproc procs[8];
static int nprocs;
static int term_sent[8], kill9;
static int ok_from;             /* the Nth exec (1-based) and later come up as a daemon */
static pid_t next_pid;
static char exlog[600];     /* absolute: the child chdir()s to / before exec */
#define EXLOG exlog

static const char *fl_levels;      /* dev.cpu.0.freq_levels, NULL = node missing */
static int scan_fail;
static int fl_freq, fl_writable, fl_ignore_write, nfreq_writes;
static void reset(void) {
    memset(procs, 0, sizeof(procs)); nprocs = 0; memset(term_sent, 0, sizeof(term_sent));
    kill9 = 0; ok_from = 1;
    scan_fail = 0; fl_levels = NULL; fl_freq = 0; fl_writable = 1; fl_ignore_write = 0; nfreq_writes = 0; next_pid = 900; unlink(EXLOG);
}
static struct fproc *add(pid_t pid, const char *comm, unsigned uid, uint64_t tdev,
                         const char *path, const char *args, size_t alen) {
    struct fproc *p = &procs[nprocs++];
    p->pid = pid; p->comm = comm; p->uid = p->ruid = uid; p->tdev = tdev;
    p->path = path; p->args = args; p->argslen = alen; p->alive = 1; p->dies_on_term = 1;
    return p;
}
#define ARGS(s) s, sizeof(s) - 1          /* keeps the embedded NULs */
#define GOOD add(321, "powerd", 0, (uint64_t)NODEV, "/usr/sbin/powerd", ARGS("powerd\0-n\0adaptive\0-p\0" "100"))

/* A daemon "starts" once the (forked) fake execv has logged an exec. */
static int exec_lines(void) {
    FILE *f = fopen(EXLOG, "r"); int n = 0; char l[512];
    if (!f) return 0;
    while (fgets(l, sizeof(l), f)) n++;
    fclose(f); return n;
}
static int seen_execs;
static void sync_execs(void) {
    int n = exec_lines();
    while (seen_execs < n) {
        seen_execs++;
        if (seen_execs >= ok_from) add(next_pid++, "powerd", 0, (uint64_t)NODEV, "/usr/sbin/powerd", ARGS("powerd"));
    }
}

int sysctlbyname(const char *n, void *o, size_t *ol, const void *nw, size_t nl) {
    if (strcmp(n, "dev.cpu.0.freq_levels") == 0 && fl_levels != NULL && nw == NULL) {
        size_t need = strlen(fl_levels) + 1;
        if (*ol < need) { errno = ENOMEM; return -1; }
        memcpy(o, fl_levels, need); *ol = need; return 0;
    }
    if (strcmp(n, "dev.cpu.0.freq") == 0 && fl_levels != NULL) {
        if (nw != NULL) {
            if (!fl_writable) { errno = EPERM; return -1; }
            nfreq_writes++;
            if (!fl_ignore_write) { int v; memcpy(&v, nw, sizeof(v)); fl_freq = v; }
            return 0;
        }
        memcpy(o, &fl_freq, sizeof(fl_freq)); *ol = sizeof(fl_freq); return 0;
    }
    (void)nl; errno = ENOENT; return -1;
}
int sysctl(const int *mib, unsigned len, void *oldp, size_t *oldlenp, const void *newp, size_t newlen) {
    (void)newp; (void)newlen;
    sync_execs();
    if (len == 3 && mib[1] == KERN_PROC && mib[2] == KERN_PROC_ALL) {
        if (scan_fail) { errno = EPERM; return -1; }
        struct kinfo_proc *kp = oldp; size_t n = 0;
        if (oldp == NULL) { *oldlenp = sizeof(struct kinfo_proc) * 8; return 0; }
        for (int i = 0; i < nprocs; i++) {
            if (!procs[i].alive) continue;
            memset(&kp[n], 0, sizeof(kp[n]));
            kp[n].ki_pid = procs[i].pid; strlcpy(kp[n].ki_comm, procs[i].comm, sizeof(kp[n].ki_comm));
            kp[n].ki_uid = procs[i].uid; kp[n].ki_ruid = procs[i].ruid; kp[n].ki_tdev = procs[i].tdev;
            n++;
        }
        *oldlenp = n * sizeof(struct kinfo_proc); return 0;
    }
    if (len == 4 && mib[1] == KERN_PROC && (mib[2] == KERN_PROC_PATHNAME || mib[2] == KERN_PROC_ARGS)) {
        for (int i = 0; i < nprocs; i++) {
            if (!procs[i].alive || procs[i].pid != mib[3]) continue;
            const char *src = mib[2] == KERN_PROC_PATHNAME ? procs[i].path : procs[i].args;
            size_t need = mib[2] == KERN_PROC_PATHNAME ? strlen(src) + 1 : procs[i].argslen;
            if (*oldlenp < need) { errno = ENOMEM; return -1; }
            memcpy(oldp, src, need); *oldlenp = need; return 0;
        }
        errno = ESRCH; return -1;
    }
    errno = ENOENT; return -1;
}
int kill(pid_t pid, int sig) {
    sync_execs();
    for (int i = 0; i < nprocs; i++) {
        if (procs[i].pid != pid || !procs[i].alive) continue;
        if (sig == SIGTERM) { term_sent[i]++; if (procs[i].dies_on_term) procs[i].alive = 0; }
        if (sig == SIGKILL) kill9++;
        return 0;
    }
    errno = ESRCH; return -1;
}
int nanosleep(const struct timespec *a, struct timespec *b) { (void)a; (void)b; usleep(5000); return 0; }

/* Child-side interposition: record instead of exec / changing credentials. */
int setgroups(size_t n, const gid_t *g) { (void)n; (void)g; return 0; }
int setgid(gid_t g) { return g == 0 ? 0 : -1; }
int setuid(uid_t u) { return u == 0 ? 0 : -1; }
int execv(const char *path, char *const argv[]) {
    FILE *f = fopen(EXLOG, "a");
    if (f) {
        char cwd[8] = ""; if (getcwd(cwd, sizeof(cwd)) == NULL) cwd[0] = 0;
        fprintf(f, "%s|", path);
        for (int i = 0; argv[i]; i++) fprintf(f, "%s%s", i ? " " : "", argv[i]);
        fprintf(f, "|cwd=%s\n", cwd);
        fclose(f);
    }
    _exit(0);
}

static int failures;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); failures++; } } while (0)

static int has_line(int n, const char *want) {
    FILE *f = fopen(EXLOG, "r"); char l[512]; int i = 0, ok = 0;
    if (!f) return 0;
    while (fgets(l, sizeof(l), f)) { if (i++ == n) { l[strcspn(l, "\n")] = 0; ok = strcmp(l, want) == 0; if (!ok) fprintf(stderr, "  got: %s\n", l); } }
    fclose(f); return ok;
}

int main(void) {
    if (getcwd(exlog, sizeof(exlog) - 24) == NULL) return 1;
    strcat(exlog, "/monbsd_exec.log");
    /* ---- mode validation ---- */
    CHECK(pd_mode_ok("max") && pd_mode_ok("min") && pd_mode_ok("adaptive") && pd_mode_ok("hiadaptive"), "valid modes");
    const char *bad[] = {"", "Max", "maximum", "adp", "max ", "max;ls", "-a", "adaptive\n", " min", "hi", NULL};
    for (int i = 0; bad[i]; i++) CHECK(!pd_mode_ok(bad[i]), bad[i]);

    /* ---- nothing running ---- */
    reset(); seen_execs = 0;
    CHECK(do_powerd("max") == EX_UNAVAILABLE, "no daemon -> unavailable");
    CHECK(exec_lines() == 0, "nothing started when nothing ran");

    /* ---- impostors are never touched ---- */
    reset(); seen_execs = 0;
    add(500, "powerd", 1001, (uint64_t)NODEV, "/usr/sbin/powerd", ARGS("powerd\0-a\0min"));
    CHECK(do_powerd("max") == EX_UNAVAILABLE, "user-owned process named powerd ignored");
    CHECK(term_sent[0] == 0 && exec_lines() == 0, "impostor not signalled, nothing exec'd");
    reset(); seen_execs = 0;
    add(500, "powerd", 0, (uint64_t)NODEV, "/tmp/powerd", ARGS("powerd"));
    CHECK(do_powerd("max") == EX_UNAVAILABLE, "root process at an untrusted path ignored");
    CHECK(term_sent[0] == 0 && exec_lines() == 0, "wrong path: not signalled, nothing exec'd");
    reset(); seen_execs = 0;
    add(500, "powerdns", 0, (uint64_t)NODEV, "/usr/sbin/powerd", ARGS("powerd"));
    CHECK(do_powerd("max") == EX_UNAVAILABLE, "similar comm ignored");

    /* ---- not safely restartable ---- */
    reset(); seen_execs = 0;
    add(500, "powerd", 0, 1234, "/usr/sbin/powerd", ARGS("powerd\0-v"));
    CHECK(do_powerd("max") == EX_CONFIG && term_sent[0] == 0, "terminal-attached daemon refused");
    reset(); seen_execs = 0;
    GOOD; add(322, "powerd++", 0, (uint64_t)NODEV, "/usr/local/sbin/powerd++", ARGS("powerd++"));
    CHECK(do_powerd("max") == EX_CONFIG && term_sent[0] == 0 && term_sent[1] == 0, "two daemons refused");

    /* ---- hostile argv from the (root) process ---- */
    reset(); seen_execs = 0;
    add(321, "powerd", 0, (uint64_t)NODEV, "/usr/sbin/powerd", ARGS("powerd\0-P\0/x\x07y"));
    CHECK(do_powerd("max") == EX_CONFIG && term_sent[0] == 0, "control character in argv refused before any kill");
    reset(); seen_execs = 0;
    {
        static char many[512]; size_t o = 0;
        for (int i = 0; i < PD_MAXARGS + 3; i++) { many[o++] = 'x'; many[o++] = '\0'; }
        add(321, "powerd", 0, (uint64_t)NODEV, "/usr/sbin/powerd", many, o);
        CHECK(do_powerd("max") == EX_CONFIG && term_sent[0] == 0, "too many arguments refused");
    }

    /* ---- happy path: stop, restart with original args + mode ---- */
    reset(); seen_execs = 0; GOOD;
    CHECK(do_powerd("max") == EX_OK, "restart succeeds");
    CHECK(term_sent[0] == 1 && kill9 == 0, "exactly one SIGTERM, never SIGKILL");
    CHECK(exec_lines() == 1, "one exec");
    CHECK(has_line(0, "/usr/sbin/powerd|powerd -n adaptive -p 100 -a max -b max|cwd=/"),
          "original options kept, mode appended last, cwd /");

    /* ---- powerd++ keeps its own long options and its own path ---- */
    reset(); seen_execs = 0;
    add(321, "powerd++", 0, (uint64_t)NODEV, "/usr/local/sbin/powerd++", ARGS("powerd++\0--ac=min\0-P\0/var/run/x.pid"));
    CHECK(do_powerd("hiadaptive") == EX_OK, "powerd++ restart succeeds");
    CHECK(has_line(0, "/usr/local/sbin/powerd++|powerd++ --ac=min -P /var/run/x.pid -a hiadaptive -b hiadaptive|cwd=/"),
          "powerd++ basename and options reused");

    /* ---- daemon that ignores SIGTERM: no escalation, nothing started ---- */
    reset(); seen_execs = 0; GOOD; procs[0].dies_on_term = 0;
    CHECK(do_powerd("min") == EX_TEMPFAIL, "stuck daemon -> temporary failure");
    CHECK(kill9 == 0 && exec_lines() == 0, "no SIGKILL and no second daemon");

    /* ---- new daemon fails to come up: rollback with the ORIGINAL args ---- */
    reset(); seen_execs = 0; GOOD; ok_from = 99;
    CHECK(do_powerd("max") == EX_OSERR, "start and rollback both fail -> EX_OSERR");
    CHECK(exec_lines() == 2, "two exec attempts (new, then rollback)");
    CHECK(has_line(0, "/usr/sbin/powerd|powerd -n adaptive -p 100 -a max -b max|cwd=/"), "first attempt has the new mode");
    CHECK(has_line(1, "/usr/sbin/powerd|powerd -n adaptive -p 100|cwd=/"), "rollback uses the original arguments unchanged");

    /* ---- first start fails, rollback works: temporary failure, daemon is back ---- */
    reset(); seen_execs = 0; GOOD; ok_from = 2;
    CHECK(do_powerd("max") == EX_TEMPFAIL, "failed start, successful rollback -> temporary failure");
    CHECK(exec_lines() == 2 && has_line(1, "/usr/sbin/powerd|powerd -n adaptive -p 100|cwd=/"),
          "rollback restarted the original configuration");

    /* ---- freq: pin only to a listed level, only without a power daemon ---- */
    CHECK(level_listed("3600/45000 2800/30000 1200/-1", 2800), "listed level found");
    CHECK(level_listed("3600/45000 2800/30000 1200/-1", 1200), "level with unknown power (-1) found");
    CHECK(level_listed("3600/45000 2800/30000 1200/-1", 3600), "first level found");
    CHECK(!level_listed("3600/45000 2800/30000", 2900), "unlisted value (kernel would round) refused");
    CHECK(!level_listed("3600/45000 2800/30000", 280), "prefix of a level is not a level");
    CHECK(!level_listed("3600/45000 2800/30000", 800), "suffix of a level is not a level");
    CHECK(!level_listed("3600/45000 junk/3 2800/1", 2800), "nothing after a malformed entry is trusted");
    CHECK(!level_listed("3600/1 2800/30000x", 2800), "junk after the power field rejects the entry");
    CHECK(!level_listed("3600 2800/30000", 3600), "entry without power field rejected");
    CHECK(!level_listed("0", 0) && !level_listed("", 1000), "empty/zero list has no level");

    reset(); seen_execs = 0; fl_levels = "3600/45000 2800/30000 1200/-1";
    CHECK(do_freq(2800) == EX_OK && fl_freq == 2800 && nfreq_writes == 1, "pin to a listed level");
    reset(); seen_execs = 0; fl_levels = "3600/45000 2800/30000";
    CHECK(do_freq(2900) == EX_USAGE && nfreq_writes == 0, "unlisted level: nothing written");
    reset(); seen_execs = 0; fl_levels = "0";
    CHECK(do_freq(2800) == EX_UNAVAILABLE && nfreq_writes == 0, "levels \"0\" (INFO_ONLY driver): unavailable");
    reset(); seen_execs = 0;
    CHECK(do_freq(2800) == EX_UNAVAILABLE, "no cpufreq node: unavailable");
    reset(); seen_execs = 0; fl_levels = "3600/45000 2800/30000"; GOOD;
    CHECK(do_freq(2800) == EX_CONFIG && nfreq_writes == 0, "powerd running: refused, nothing written");
    reset(); seen_execs = 0; fl_levels = "3600/45000 2800/30000";
    add(500, "powerd++", 1001, (uint64_t)NODEV, "/tmp/x", ARGS("x"));
    CHECK(do_freq(2800) == EX_CONFIG, "even a look-alike counts (fail closed)");
    reset(); seen_execs = 0; fl_levels = "3600/45000 2800/30000"; scan_fail = 1;
    CHECK(do_freq(2800) == EX_TEMPFAIL && nfreq_writes == 0, "process table unreadable: fail closed, nothing written");
    reset(); seen_execs = 0; fl_levels = "3600/45000 2800/30000"; fl_writable = 0;
    CHECK(do_freq(2800) == EX_NOPERM, "EPERM mapped");
    reset(); seen_execs = 0; fl_levels = "3600/45000 2800/30000"; fl_ignore_write = 1; fl_freq = 3600;
    CHECK(do_freq(2800) == EX_TEMPFAIL, "kernel did not take the value: reported, not hidden");

    unlink(EXLOG);
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    puts("test_ctl_powerd: all checks passed");
    return 0;
}
