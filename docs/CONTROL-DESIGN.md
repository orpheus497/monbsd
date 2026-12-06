# monbsd control plane — investigation and draft design

Status: **DRAFT, nothing implemented.** Not built or run on FreeBSD; every claim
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
| Intel EPP | `dev.hwpstate_intel.N.epp` (0..255) | `hwpstate_intel.c` `sysctl_epp_select`: `if (val > 255 \|\| val < 0) { ret = EINVAL;` ; writes via `WRMSR_ON_CPU(sc, ...)` | One node **per CPU**; with package control it writes `MSR_IA32_HWP_REQUEST_PKG`. Must write every N (< ncpu). `ENODEV` if the CPU has neither EPP nor EPB. |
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
  | `epp` | `0..255` (UI offers presets 0, 64, 128, 255) | write `dev.hwpstate_{intel,amd}.N.epp` for N in `[0, hw.ncpu)`; driver chosen by reading `dev.cpu.0.freq_driver` (no caller-supplied names) |
  | `cx` | `C1`..`C8`/`Cmax` (regex `^C([1-8]|max)$`) | write `hw.acpi.cpu.cx_lowest` |
  | `freq` | MHz, must equal an entry of `dev.cpu.0.freq_levels` | refused (exit 75) if a `powerd`/`powerd++`/`powerdxx` process exists or driver is INFO_ONLY |
  | `powerd` | `max\|min\|adaptive\|hiadaptive` | SIGTERM existing powerd (exact `ki_comm` match, same scan as monbsd), `execv("/usr/sbin/powerd", {"powerd","-a",m,"-b",m,NULL})`; powerd++ if that is what was running |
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
| Stale helper after upgrade | helper prints its version; monbsd refuses on mismatch |
| Setuid unwanted | feature absent unless `make install-ctl` is run; monbsd works unchanged |

## 6. Test plan

- Reuse the 0.2.0 fake-sysctl harness: link the helper's validation functions
  into a test (`tests/test_ctl_logic.c`) and check range/regex/overflow cases,
  the powerd-running refusal, per-CPU fan-out, and that unknown verbs never
  reach `sysctlbyname`.
- FreeBSD smoke (needs root): `monbsd-ctl epp 128` then `sysctl dev.hwpstate_intel.0.epp`.
- Negative: run as a non-wheel user → exit 126/denied; run with hostile
  environment (`PATH`, `LD_PRELOAD`, `IFS`) → ignored.

## 7. Unverified / open questions

1. Whether the user wants this at all given a setuid binary (option B/E remain valid).
2. `powerd.c` exit path: I did not verify whether powerd restores a frequency
   on SIGTERM; the helper must not assume it does.
3. How rc `service powerd` tracks the pidfile after the helper restarts powerd
   directly (pidfile is `0600 root`, `powerd.8` `-P`); restarting via `service`
   is cleaner but passes flags only through `rc.conf` — to be decided.
4. AMD: whether `maximum_performance` should be offered as a "cap" control and
   how it interacts with `machdep.hwpstate_amd_cppc_enable=0`.
5. powerd++ flags beyond the powerd-compatible set (`-m/-M` with units) were not
   verified against its manual (`man/powerd++.8` returned 404 from the repo path I tried).
6. Per-CPU vs package EPP on Intel (`machdep.hwpstate_pkg_ctrl`): writing all N
   is safe per the handler, but redundant cost was not measured.

## 8. Phasing

1. `monbsd-ctl` with `epp` and `cx` only (lowest risk, most value under HWP) + tests.
2. `powerd` mode switching.
3. `freq` (non-HWP, no powerd) last — least useful on modern hardware.
