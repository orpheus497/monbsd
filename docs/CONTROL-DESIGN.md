# monbsd control plane — investigation and draft design

Status: **Phase 1 implemented (`epp`, `cx`); phases 2-3 remain design only.** Not built or run on FreeBSD; every claim
below was read from FreeBSD `main` sources (fetched 2026-12-06) and is cited as
`file:function` with a verbatim quote. Items I could not verify are in §7.

## 1. Goal and non-goals

Goal: let the operator change CPU performance/thermal policy from inside
monbsd, safely, without giving the UI process any privilege.

Non-goals: fan control (not investigated; a wrong fan level can overheat
hardware), raising thermal trip points, overclocking, persistence across
reboot (use `sysctl.conf` / `loader.conf` / `rc.conf`).

## 2. What is writable, what it needs, how it interacts with powerd

| Knob | Node | Evidence | Notes |
|---|---|---|---|
| Intel EPP | `dev.hwpstate_intel.N.epp` (0..100 percent on releng/14.0-14.3, stable/14, releng/15.0, stable/15; 0..255 raw on main) | `hwpstate_intel.c` `sysctl_epp_select`: releases `if (val > 100) { ret = EINVAL;` + `percent_to_raw()`, main `if (val > 255 \|\| val < 0) { ret = EINVAL;`; the node description says "through 100" / "through 255" ; writes via `WRMSR_ON_CPU(sc, ...)` | One node **per CPU**; with package control it writes `MSR_IA32_HWP_REQUEST_PKG`. Must write every N (< ncpu). `ENODEV` if the CPU has neither EPP nor EPB. |
| AMD EPP / limits | `dev.hwpstate_amd.N.{epp,minimum_performance,maximum_performance,desired_performance}` (0..255) | `hwpstate_amd.c`: `"desired_performance" … "0 enables autonomous mode, otherwise value should be between 'minimum_performance' and 'maximum_performance' inclusive)"` | Same per-CPU rule. `desired_performance != 0` disables autonomy: **dangerous default-of-last-resort**, exclude from v1. |
| Cx depth | `hw.acpi.cpu.cx_lowest` ("C1".."Cmax") | `acpi_cpu.c` `acpi_cpu_global_cx_lowest_sysctl`: `if (val < 1 \|\| val > MAX_CX_STATES) return (EINVAL);` | Applies to all CPUs. |
| Frequency pin | `dev.cpu.0.freq` (MHz) | `kern_cpu.c` `cpufreq_curr_sysctl`: `CPUFREQ_SET(devs[n], &levels[best], CPUFREQ_PRIO_USER);` for every cpufreq device | Snaps to nearest level. **Same priority powerd uses** (it writes this same sysctl: `powerd.c` `set_freq`). |
| Passive cooling enable | `hw.acpi.thermal.tzN.passive_cooling` | `acpi_thermal.c`: `CTLTYPE_INT \| CTLFLAG_RW … "enable passive (speed reduction) cooling"` | Disabling removes a thermal protection: exclude. |
| Trip points `_PSV/_HOT/_CRT` | `hw.acpi.thermal.tzN._PSV` … | `acpi_thermal.c` `acpi_tz_temp_sysctl`: `/* Only allow changing settings if override is set. */ if (!acpi_tz_override) return (EPERM);` | Needs `hw.acpi.thermal.user_override=1`. Exclude (non-goal). |
| powerd mode | none at runtime | `powerd.c`: only `signal(SIGINT, handle_sigs); signal(SIGTERM, handle_sigs);` | No reload/IPC: a mode change = stop + start with new `-a/-b` flags. powerd++ is "Command line compatibility with powerd(8)" (its README). |

Privilege: `kern_sysctl.c` `sysctl_root_handler_locked`:
`if (req->newptr && !(oid->oid_kind & CTLFLAG_ANYBODY)) {` … `priv = PRIV_SYSCTL_WRITE;`
`priv.h`: `#define PRIV_SYSCTL_WRITE 241 /* Can write sysctls. */`.
None of the nodes above is `CTLFLAG_ANYBODY`, so every write needs root (or an
equivalent privilege grant). `CTLFLAG_SECURE` (securelevel gating) is not set on
the EPP node (`CTLFLAG_RWTUN`), so securelevel does not block it.

Consequences that shape the design:

1. **Frequency pinning while powerd/powerd++ runs is futile.** Both write at
   `CPUFREQ_PRIO_USER`; last writer wins and powerd polls every 250 ms
   (`powerd.8`: "The default is 250 ms"). monbsd must refuse and say why, or
   offer "stop powerd first".
2. **Under HWP the frequency is not settable at all.** `hwpstate_intel` reports
   `*type = CPUFREQ_TYPE_ABSOLUTE | CPUFREQ_FLAG_INFO_ONLY | CPUFREQ_FLAG_UNCACHED;`
   and `kern_cpu.c` skips INFO_ONLY drivers when building levels. Only EPP (and
   on AMD min/max) apply: the UI must offer EPP, not MHz, on such systems.
3. **EPP and powerd are complementary, not conflicting** under HWP: powerd has
   no levels to steer, so EPP is the only operator lever.

## 3. Privilege options (first-principles comparison)

| Option | Privilege held by UI | Policy owner | Base system only | Surface added |
|---|---|---|---|---|
| A. monbsd stays root | all | none | yes | whole UI. **Rejected** — breaks the fail-closed drop. |
| B. `doas`/`sudo -n sysctl …` | none | admin (`doas.conf`) | **no** (ports) | none in monbsd; rules match exact args, so only presets, not ranges |
| C. tiny setuid helper `monbsd-ctl` | none | file mode/group + whitelist in helper | yes | ~150 lines, audited, argv-only |
| D. `mac_do(4)`/`mdo(1)` | none | admin (`security.mac.do.rules`) | yes, FreeBSD 15+ only | mdo is a generic credential switch: grants more than needed |
| E. stay monitor-only | none | — | yes | none |

`mac_do(4)` (May 21, 2026 page): "allows unprivileged users to change process
credentials according to rules configured by the administrator." — a credential
switch to arbitrary root commands is wider than a fixed whitelist.

**Recommendation: C**, with B documented as an alternative for sites that
already run doas/sudo. C is the only option that is base-system, enforces
validation in code we control, and keeps the UI unprivileged.

## 4. Architecture (option C)

```
monbsd (unprivileged, UI)  --fork/execv-->  /usr/local/libexec/monbsd-ctl (setuid root, 4750 root:wheel)
        |                                         |
  key press -> verb,arg                      validate -> sysctlbyname / kill+execv powerd -> syslog -> exit code
```

`monbsd-ctl` (separate source, `src/monbsd-ctl.c`, C, no libraries beyond libc):

- Invocation: `monbsd-ctl <verb> [arg]`. No options, no stdin, no environment:
  first statements `clearenv()`, `umask(077)`, close fds ≥ 3. Absolute paths only.
- Authorization: filesystem mode `4750 root:wheel` (only wheel can exec). The
  helper additionally checks `getuid()` membership via `getgroups()` — defence
  in depth, not the primary control.
- Verbs (closed set; unknown verb → exit 64):
  | verb | arg | action |
  |---|---|---|
  | `epp` | `0..255` syntactically, refused if above the scale in the node's description (UI offers 0, 1/4, 1/2, full of that scale) | write `dev.hwpstate_{intel,amd}.N.epp` for N in `[0, hw.ncpu)`; driver chosen by reading `dev.cpufreq.0.freq_driver` (no caller-supplied names) |
  | `cx` | `C1`..`C8`/`Cmax` (regex `^C([1-8]|max)$`) | write `hw.acpi.cpu.cx_lowest` |
  | `freq` | MHz, must equal an entry of `dev.cpu.0.freq_levels` | **Built (phase 3).** Refused (78) if any `powerd`/`powerd++`/`powerdxx` process exists or the process table is unreadable (75); 69 when levels are `0`/absent (INFO_ONLY drivers); value read back |
  | `powerd` | `max\|min\|adaptive\|hiadaptive` | **Built (phase 2).** Find the daemon (exact `ki_comm`, both uids 0, `kern.proc.pathname` in a fixed 3-path list, no controlling tty, exactly one), SIGTERM, wait ≤4 s, `execv` the same path with its own argv (`kern.proc.args`) + `-a M -b M`; on failure restart the original argv. See §7.8–7.10 |
- Every numeric argument parsed with `strtol`, full-string, range-checked.
  Sysctl names are built from validated integers into fixed buffers with
  `snprintf` and truncation checked.
- Logging: `syslog(LOG_AUTH|LOG_NOTICE, "uid=%u verb=%s arg=%s result=%d")` for every call.
- Exit codes: 0 ok, 64 usage, 69 unavailable (node missing), 75 refused-by-policy, 77 not permitted.
- Explicitly **not** offered: `_PSV/_HOT/_CRT`, `passive_cooling`, AMD
  `desired_performance`, fan nodes, any raw `name=value`.

monbsd side:

- Keys (only active if helper is installed and executable; otherwise hidden):
  `e` cycle EPP preset, `x` cycle Cx limit, `p` cycle powerd mode, `f` step
  frequency (greyed with reason when powerd runs or HWP). A one-line prompt
  confirms; result and exit code shown on the status line.
- Spawn reuses `popen_safe()` semantics but **must not** drop privilege in the
  child (the helper's setuid is the point) — a separate `spawn_helper()` with
  `execv` of an absolute path and a cleared environment.
- Original values are read first and kept in memory; key `r` restores them.
  Restore-on-quit is **opt-in** (surprising otherwise).
- The monbsd process itself keeps the permanent privilege drop; nothing in the
  UI gains a descriptor or capability.

## 5. Failure modes and safety

| Risk | Mitigation |
|---|---|
| Helper abused by another local user | mode 4750 root:wheel; closed verb set; syslog audit |
| Argument injection / overflow | no shell; fixed buffers; strict numeric parse; no caller-supplied sysctl names |
| powerd fights a manual frequency | helper refuses (75) and monbsd explains |
| Powerd killed, restart fails → no power management | helper restarts via the same flags it was started with where discoverable; on failure exits non-zero and monbsd shows "powerd NOT running" prominently |
| Performance EPP left on battery | UI shows EPP + AC line permanently (already implemented in 0.2.0) |
| Two helpers at once (two monbsd, or a stray script) racing a powerd restart or EPP fan-out | helper takes `flock(LOCK_EX\|LOCK_NB)` on `/var/run/monbsd-ctl.lock` (O_NOFOLLOW, regular file, one link) after the group check; a second caller exits 75 "busy"; the kernel drops the lock on exit, so a crash leaves nothing stale |
| Stale helper after upgrade | helper prints its version; monbsd refuses on mismatch |
| Setuid unwanted | the helper is installed by `make install`; it is only usable by group wheel (`CTL_GROUP`), and monbsd works unchanged without it (`make install-user`) |

## 6. Test plan

- Reuse the 0.2.0 fake-sysctl harness: link the helper's validation functions
  into a test (`tests/test_ctl_logic.c`) and check range/regex/overflow cases,
  the powerd-running refusal, per-CPU fan-out, and that unknown verbs never
  reach `sysctlbyname`.
- FreeBSD smoke (needs root): `monbsd-ctl epp 128` then `sysctl dev.hwpstate_intel.0.epp`.
- Negative: run as a non-wheel user → exit 126/denied; run with hostile
  environment (`PATH`, `LD_PRELOAD`, `IFS`) → ignored.

## 7. Research results (formerly "unverified")

Resolved by reading the sources:

1. **powerd restores frequency on exit.** `powerd.c` main loop end:
   `if (set_freq(initfreq)) warn("error setting CPU frequency %d", initfreq);`
   then `pidfile_remove(pfh); exit(0);` after `handle_sigs` sets
   `exit_requested = 1` (SIGINT/SIGTERM). A stop/start therefore returns the
   CPU to the frequency it had when powerd started — safe for phase 2.
2. **rc integration (phase 2 mechanism).** Base `rc.d/powerd` is
   `command="/usr/sbin/${name}"` with flags from `powerd_flags`.
   `rc.subr`: `if [ -n "$flags" ]; then # allow override from environment` /
   `rc_flags=$flags`, and `service(8)`: `-E n=val  Set variable n to val before
   executing the rc.d script`. So a one-shot mode change is
   `service -E flags="-a max -b min" powerd onerestart`, without touching
   `rc.conf`. powerd++ (`powerd++.rc` in its repo): `command="%%PREFIX%%/sbin/powerd++"`,
   `pidfile="/var/run/powerd.pid"` (**the same pidfile as powerd**, hence its
   ECONFLICT guard), flags from `powerdxx_flags`.
3. **The `ki_comm` consequence.** Started from rc, the powerd++ process is
   exec'd as `powerd++`; only a manual `powerdxx` invocation shows that name
   (`SYMLINK:powerd++:%%PREFIX%%/sbin/powerdxx`). monbsd 0.2.0 matches both.
4. **AMD EPP exists only with CPPC.** `hwpstate_amd.c` `hwpstate_probe`:
   `if (hwpstate_amd_cppc_enable && (amd_extended_feature_extensions & AMDFEID_CPPC)) { sc->flags |= HWPFL_USE_CPPC;` else
   `device_set_desc(dev, "Cool`n'Quiet 2.0")`; the `epp` / `*_performance`
   nodes are added only `if ((sc->flags & HWPFL_USE_CPPC) != 0)`.
   `machdep.hwpstate_amd_cppc_enable` is `CTLFLAG_RDTUN`, default true. In
   Cool'n'Quiet mode `freq_levels` exist and powerd works normally, so the
   "hardware-managed" wording applies to **hwpstate_intel and AMD CPPC only**.
   The helper returns 69 when the node is absent.
5. **Intel package control.** `hwpstate_intel.c` `intel_hwpstate_identify`:
   `On hybrid-core systems, package-level control cannot be used.` (sets
   `hwpstate_pkg_ctrl_enable = false` if any `pc_small_core`). The EPP handler
   writes `MSR_IA32_HWP_REQUEST_PKG` when package control is enabled, else
   `MSR_IA32_HWP_REQUEST`, via `WRMSR_ON_CPU` — per device. Writing every unit
   is correct in both modes (redundant but harmless under package control).
   Device unit equals the CPU unit (`BUS_ADD_CHILD(parent, 10, "hwpstate_intel", device_get_unit(parent))`).
6. **powerd++ flags.** Its manual: modes `maximum|max`, `minimum|min`,
   `adaptive|adp`, `hiadaptive|hadp` (same as powerd); `-a`, `-b`, `-n`, `-m`,
   `-M`, `-p`, `-P` compatible; units accepted (`freq` default MHz). It
   throttles on temperature: "causing throttling to start 10 deg. Celsius below
   the critical temperature", with `dev.cpu.%d.coretemp.tjmax` "the only
   supported critical temperature source". Polling default 0.5 s (powerd 250 ms).
   Its docs state "`dev.cpu.0.freq` is the controlling handle for all cores".
7. **String sysctl writes.** `kern_sysctl.c` `sysctl_handle_string`:
   `if (req->newlen - req->newidx >= arg2 …) error = EINVAL;` — the new value
   must be *shorter* than the kernel buffer (8 bytes for `cx_lowest`); the
   kernel NUL-terminates itself. The helper writes the validated ≤4-char text.

8. **Why not `service -E flags=… onerestart` (revision of §7.2).** `flags`
   *replaces* every option from `rc.conf`, so `-n`, `-p`, `-m/-M`, `-P` would
   be lost; the powerd++ rc script has a different service name and could not
   be told apart from a manually started daemon. Reusing the running daemon's
   argv preserves everything. This is sound because both daemons assign on
   each option, so the last `-a`/`-b` wins: `powerd.c` `getopt(argc, argv,
   "a:b:i:m:M:Nn:p:P:r:s:v")` with `case 'a': parse_mode(optarg, &mode_ac, ch)`;
   `powerd++.cpp` `read_args`: `case OE::MODE_AC: set_mode(AcLineState::ONLINE, getopt[1])`
   with `set_mode` overwriting `target_freq`/`target_load`. Both accept the
   spellings `max`, `min`, `adaptive`, `hiadaptive`; powerd++ also accepts
   long options (`--ac=min`), which a later `-a` still overrides.
9. **Which process may be trusted.** Anyone can name a process `powerd`.
   `kern_proc.c` fills `ki_uid`/`ki_ruid`, and `ki_tdev = NODEV` when there is
   no controlling tty (`kp->ki_tdev = NODEV` in `fill_kinfo_proc`). Both
   daemons call `daemon(3)` (powerd: `daemon(0, 0)` unless `-v`; powerd++:
   `daemon(0, 1)` unless `-f`), which does `setsid()`, so a genuine
   background daemon has no tty; one with a tty was started in the
   foreground and is refused (exit 78). `kern.proc.args` returns the argv strings
   NUL-separated and `kern.proc.pathname` a NUL-terminated path
   (`sysctl_kern_proc_args` / `sysctl_kern_proc_pathname`).
10. **Credentials of the new daemon.** The helper's real uid is the caller's;
    before `execv` the child does `setgroups(0)`, `setgid(0)`, `setuid(0)`
    (permitted because euid is 0), `chdir("/")`, stdio to `/dev/null`, default
    SIGPIPE, so the daemon is indistinguishable from one started by rc. The
    environment stays empty (neither daemon reads it).
    Time budget: stop <= 4 s, then the new start and (if needed) the rollback
    each share ONE 3 s deadline covering both the intermediate process and the
    wait for a daemon to appear, so the worst case is ~10 s plus sysctl time;
    monbsd waits 14 s. The helper ignores SIGINT/SIGHUP/SIGTERM/SIGQUIT (it shares
    monbsd's terminal), so only monbsd's own SIGKILL timeout can interrupt it;
    the started daemon gets default signals and umask 022 back.

11. **Frequency pinning (phase 3).** `kern_cpu.c` `cpufreq_curr_sysctl`: reads
    `CPUFREQ_GET`, `sysctl_handle_int`, then for every cpufreq device
    `CPUFREQ_LEVELS` and picks `best` by smallest `abs(levels[i].total_set.freq - freq)`
    ("nearest"), then `CPUFREQ_SET(devs[n], &levels[best], CPUFREQ_PRIO_USER)` — the
    priority powerd uses, so a running daemon re-sets the frequency on its next poll.
    Hence the helper demands an exact listed value (no rounding surprises) and no daemon.
    `cpufreq_levels_sysctl` prints `"%d/%d "` per level and `"0"` when there are none;
    the power field may be `-1`. Drivers flagged `CPUFREQ_FLAG_INFO_ONLY` are skipped
    when levels are collected (`kern_cpu.c`, "skipping info-only driver"), which is why
    hwpstate_intel offers nothing here. The pin lasts until reboot or until a daemon
    sets another frequency; `powerd` restores its start-up frequency when it exits.

Remaining risk, stated plainly: a pid could in theory be recycled between the
scan and `kill()` (a window of milliseconds; the target is re-validated by
the scan immediately before), and if both the new start and the rollback fail
no power daemon is left running (reported as exit 71, logged `FAILED`).

Still open (cannot be settled from sources alone; need a FreeBSD host):

- Behaviour of `monbsd-ctl` on real hardware (not built or run here).
- Whether to also offer AMD `maximum_performance` as a cap control (phase 2+).
- Measured cost of the per-CPU EPP fan-out on large core counts.

## 8. Phasing

1. **DONE** — `monbsd-ctl` with `epp` and `cx` only + tests (`test_ctl_logic`, `test_ctl_client`); keys `e` / `x` in monbsd.
2. **DONE** — `powerd` mode switching (verb `powerd`, key `p`, `tests/test_ctl_powerd.c`).
3. **DONE** — `freq` (non-HWP, no powerd): verb `freq`, key `f`, tests in `tests/test_ctl_powerd.c`.
