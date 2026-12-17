# Changelog

All notable changes to `monbsd` will be documented in this file.

## [Unreleased]

### Fixed (review of f1574f8)

- `monbsd-ctl`: the replacement powerd is started in its own session
  (`setsid`), so a foreground `powerd -v` does not inherit the helper's
  controlling tty and is no longer rejected by the tty check.
- `monbsd-ctl`: the operand of an unrelated option (`-P -battery.pid`) is
  copied verbatim and is not mistaken for a `-a`/`-b` mode option.
  This now also covers grouped flags (`-vP file`), powerd++'s value options
  (`-F`, `-A`, `-B`, `-H`, `-t`) and its long options written without `=`
  (`--pid file`).
- Tests: the lock file `make check` leaves in the source tree is no longer
  committed, and the test leftovers are listed in `.gitignore`.
- Battery: a transient failure of an existing `hw.acpi.battery.state` node
  keeps the last good state (including Critical) for the hold period; the
  life-only inference applies only when that node is absent.
- Keyboard: an escape sequence split across frames stays swallowed; an
  incomplete one is abandoned after 1 s.

### Fixed (verified against the kernel source)
- cpufreq driver: `kern_cpu.c` (`cpufreq_add_freq_driver_sysctl`) registers `freq_driver` on the cpufreq device,
  i.e. `dev.cpufreq.0.freq_driver`, not on `dev.cpu.0` like `freq`/`freq_levels` (same on releng/14.3, releng/15.0
  and main). monbsd read `dev.cpu.0.freq_driver`, so the cpufreq row showed N/A, EPP was never read and the helper's
  `epp` verb always answered "unavailable". Both now read `dev.cpufreq.0.freq_driver`.
- `f` key: a failed live read of `dev.cpu.0.freq` now reports the frequency as unavailable instead of stepping from
  the cached reading; `tests/test_ctl_client.c` fakes that node, so it no longer depends on the host.
- `make check`: tests that `#include` `src/monbsd.c` or `src/monbsd-ctl.c` now rebuild when that file changes,
  instead of running a stale binary.
- EPP scale: `hwpstate_intel` takes percentages 0-100 on releng/14.0-14.3, stable/14, releng/15.0 and stable/15 and
  raw 0-255 only on main (verified in `hwpstate_intel.c`); the node description states which. monbsd and the helper
  read it (`sysctl.oiddescr`), offer 0/25/50/100 or 0/64/128/255 accordingly, and the helper refuses a value above
  the scale instead of collecting EINVAL from every CPU. `hwpstate_amd` has no `epp` node before main.
- PCIe/ASPM: `pci_ioctl()` returns `EPERM` to `PCIOCREAD` on a read-only `/dev/pci` descriptor, and `/dev/pci` is
  root:wheel 0644, so the counts were always 0. monbsd now opens `/dev/pci` read-write at startup while root and keeps
  the descriptor after the privilege drop (like `/dev/cpuctl0`); without it the row shows `N/A (needs root)`.

### Fixed (battery shown as "No battery")
- Root cause: `ACPI_BATT_STAT_NOT_PRESENT` is `0x7` (DISCHARG|CHARGING|CRITICAL, `acpiio.h`), a value and not a flag.
  monbsd tested `state & NOT_PRESENT`, true for any single bit, so a discharging (1), charging (2) or critical (4)
  battery was reported as "No battery"; only an idle battery showed. The masked state is now compared for equality.
- `acpi_battery_get_battinfo()` returns NOT_PRESENT with `life = -1` whenever `_BST`/`_BIX` fail briefly (for example
  right after the charger is plugged or unplugged). Such a sample, or a failed read, now keeps the last good values for
  about 3 s; `ENOENT` (no battery driver) or a persistent absence still reports "No battery". An unknown percentage
  keeps the last known one; if only `hw.acpi.battery.life` answers, the AC line decides charging vs discharging.
- New `tests/test_battery_logic.c` (a failed read between two good ones, hold expiry, the single-bit states). The
  development shim had `NOT_PRESENT` as `0xff`, which hid the bug; it now matches the kernel header.

### Fixed (full-PR review)
- powerd restart: a daemon kept in the foreground (never exits its launcher) is accepted once its pid is seen alive
  on three polls; a launcher that never became a daemon is terminated before the rollback, so the rollback cannot
  start a duplicate.

### Fixed (remaining review items)
- powerd restart replaces earlier `-a`/`-b` options instead of accumulating them, and succeeds only after the launcher exited 0.
- `pd_find` counts only candidates with a trusted executable path, so a stray root-owned `powerd` elsewhere no longer blocks the real one.
- Thermal state is `N/A` when no ACPI zone is readable; a core that fails to report no longer hides the others.
- Frequency table: `"0"` (no settable levels) is shown as hardware-managed, a failed read as "no cpufreq driver".
- Intel GPU: telemetry is read only from the GPU's own DRM node (never another card's), re-validated every ~5 s so a driver detach is noticed; requested frequency is shown when it differs from the actual one.
- `f` re-reads the current frequency before choosing the next level.

### Fixed (robustness and onboarding)
- Terminal: alternate screen, raw mode restored by one async-signal-safe path on normal exit,
  SIGINT/TERM/HUP, fatal signals (SEGV, BUS, FPE, ILL, ABRT, QUIT, SYS) and `exit()`; SIGTSTP/SIGCONT
  suspend and resume cleanly; a closed terminal (SIGPIPE/write error) ends the program.
- Refresh: one `write(2)` per frame inside synchronized-update escapes; the footer is cut to
  width-1 so it can never wrap and scroll the screen; below 80x24 a notice replaces the layout;
  columns are no longer forced wider than the terminal; the per-frame cursor-show and the changing
  tick counter are gone.
- Input: escape sequences (arrows, End, F1/F2) are swallowed whole instead of triggering `f`/`p`/quit;
  commands are lowercase only; `p` and `f` need a second press; type-ahead is dropped, one command per frame.
- Single instance: per-user `flock` lock (`--no-lock` to override); the helper serializes verbs with
  `/var/run/monbsd-ctl.lock` so two restarts of powerd cannot race.
- Child processes: pipes are close-on-exec, every `popen_safe` child is tracked and killed at exit.
- New `monbsd --check` lists every optional dependency with the fix command, plus `--help`/`--version`;
  README has a dependency table; man page has OPTIONS.
- New `tests/test_ui_logic.c` (keys, confirmation, footer width, lock, check).

### Changed
- `sudo make install` now installs monbsd, the control helper and the man page in one step
  (`install-ctl` / `uninstall-ctl` are gone); `sudo make uninstall` removes all of it.

### Fixed (second review)
- `sudo make install CTL_GROUP=... PREFIX=...` now takes effect: `install` always rebuilds, because
  both values are compiled into the binaries.
- `p` draws a "restarting powerd..." line before the blocking helper call and discards keys typed
  while it ran.
- `test_ctl_logic` now drives the helper's `main()`: verb dispatch, arity, validation and the
  ignored signals.

### Fixed (review of the control helper)
- `monbsd-ctl` ignores SIGINT/SIGHUP/SIGTERM/SIGQUIT so Ctrl+C or a closed terminal
  cannot kill it between stopping and restarting powerd; the restarted daemon gets default
  signals and umask 022 instead of the helper's 077.
- powerd restart: one shared deadline for each start attempt (worst case ~10 s, was up to 16 s);
  monbsd waits 14 s.
- `epp`: a missing CPU unit in the middle no longer ends the fan-out; if fewer units than
  `kern.smp.cpus` were written the helper exits 75 instead of reporting success.
- `freq`: a levels string over 1 KiB is a temporary failure, not "unavailable" (buffers enlarged).
- `p` after a restart rescans for the new daemon, and an unreadable current mode is
  reported ("was unknown") instead of guessed.
- A thermal zone with an implausible reading no longer hides later zones.
- `tests/test_ctl_powerd.c` compiles on FreeBSD (`setgroups` prototype differs from glibc).

### Added (control, phase 3)
- `monbsd-ctl freq <MHz>` and monbsd key `f`: pins all CPUs to a frequency listed in
  `dev.cpu.0.freq_levels` (the key steps down through the levels, wrapping to the highest).
  The value must equal a listed level exactly, because the kernel otherwise rounds to the
  nearest. Refused while any process is named powerd/powerd++/powerdxx (it uses the same
  `CPUFREQ_PRIO_USER` priority and would undo the pin) and fails closed if the process
  table cannot be read; unavailable on hwpstate_intel / AMD CPPC, which publish no levels.
  The value is read back and a mismatch is reported. Tests: `test_ctl_powerd`.

### Added (control, phase 2)
- `monbsd-ctl powerd <max|min|adaptive|hiadaptive>` and monbsd key `p`: restarts the
  running powerd(8)/powerd++ with that AC and battery mode. The daemon's own
  arguments are reused (so `-n`, `-p`, `-m/-M`, `-P`, ... survive) and `-a M -b M`
  is appended; both daemons let the last occurrence win. Only a process that is
  named powerd/powerd++/powerdxx, runs as root, and executes one of three fixed
  absolute paths is ever signalled or used as a template. Refused if several
  daemons run or one is attached to a terminal (exit 78). SIGTERM only, never
  SIGKILL; if the new daemon does not come up, the original arguments are
  restarted. `monbsd` reads the current AC mode from the daemon's argv and
  steps adaptive, hiadaptive, max, min. Tests: `test_ctl_powerd`.

## [0.2.0] - 2026-12-06

Compatibility release for current FreeBSD (kernel/driver sources of
`main` as of December 2026) and a deeper power/thermal view.

### Fixed
- **powerdxx never detected:** sysutils/powerdxx installs the daemon as
  `powerd++` (with a `powerdxx` symlink), and `ki_comm` carries whichever
  name it was exec'd as. Matching now accepts `powerd`, `powerd++` and
  `powerdxx` exactly; running both is flagged.
- **PCI enumeration** no longer relies on a legacy CF8/CFC port scan through
  `/dev/io` (privileged, blocked above securelevel 0, domain 0 only). It
  uses `PCIOCGETCONF` on `/dev/pci` opened read-only, so it is unprivileged,
  multi-domain and securelevel-proof; `pciconf -l` remains the fallback.
  `/dev/io` is no longer opened at all.
- **Intel integrated GPU:** frequency telemetry read `dev.drm[n].N.gt_cur_freq_mhz`,
  which drm-kmod does not publish. i915 attributes are linuxkpi sysfs files
  exposed as string sysctls: `sys.class.drm.cardN.gt_{cur,act}_freq_mhz`,
  `gt_RP0_freq_mhz` and `gt.gt0.throttle_reason_status`. The drm unit is
  matched to its PCI device via `dev.drmn.N.%parent`; a missing KMS driver
  is reported as "No KMS driver".
- **Thermal "State"** showed the *enable* flag of passive cooling (1 by
  default), not whether cooling was engaged. It is now derived from the
  hottest ACPI zone against its `_PSV`/`_HOT`/`_CRT` trip points.
- `dev.cpu.0.freq` was read every tick; under `hwpstate_intel` each read
  busy-waits ~1 ms with interrupts disabled (and takes Giant). Sampled every
  5th tick now.
- Guarded memory-usage percentage against a divide-by-zero (and resulting NaN display) when the
  `hw.physmem` sysctl fails and `mem_total` is 0.
- Filesystems reporting 0 total blocks are skipped during disk enumeration rather than being
  listed with a percentage derived from a divide-by-zero.
- Widened the active+wired page-count sum to `long long` before multiplying by the page size, to
  avoid a theoretical 32-bit unsigned integer wraparound when computing `mem_used` on systems
  with very large memory.

### Added
- CPU temperature from `dev.cpu.N.temperature` (coretemp/amdtemp; hottest
  core, unprivileged) ahead of the MSR and ACPI sources; the source is shown.
- TjMax and the sticky TCC-tripped flag (coretemp), ACPI zone with trip
  points.
- cpufreq control-plane view: `dev.cpu.0.freq_driver`, EPP for
  `hwpstate_intel`/`hwpstate_amd`, AC line state, and an explicit
  "hardware-managed" note when the driver offers no frequency levels.
- PCIe link count and how many links have ASPM enabled.
- `tests/test_pcie_logic.c` and `tests/test_telemetry_logic.c`: hardware-free
  tests against a faked kernel interface.

### Added (control)
- Optional setuid helper `monbsd-ctl` (installed by `make install`, mode 4750 root:wheel) and
  monbsd keys `e` (EPP presets 0/64/128/255 on all CPUs) and `x` (Cx limit). Closed verb set,
  strict argument parsing, cleared environment, syslog audit. Design and source citations:
  `docs/CONTROL-DESIGN.md`. Tests: `test_ctl_logic`, `test_ctl_client`.

### Changed
- `/dev/cpuctl0` is the only privileged resource left, and only affects the
  APERF/MPERF live-frequency path.
- Version 0.2.0.

### Documentation
- Added a file-level architecture/privilege-model/memory-model overview and section banners
  throughout `src/monbsd.c`, plus doc comments on every non-trivial function and on the
  `struct mon_data` / history ring-buffer data structures.
- Documented the privilege-dropping and setuid-root security model in `README.md`.

## [0.1.2] - 2026-08-12

Regression restoration release. IDs reference PLAN.md (R = regression,
F = fix, H = hygiene).

### Fixed
- **R1/F2:** PCI device count no longer reports "N/A" for non-root runs:
  when the direct `/dev/io` configuration-space scan is unavailable the
  count falls back to `pciconf -l`, which works for any user on any
  FreeBSD architecture.
- **R2/F1:** Ports count stuck at 0: current pkg rejects the bare `%r`
  query format, and the failed query silently overwrote the count. The
  repository name is now queried as `%rn` (with a legacy `%r` retry),
  results are only stored when `pkg` exits successfully, and both pkg
  counters render "N/A" until a query succeeds.
- **R3a/F3a:** powerd/powerdxx always showed "Stopped": detection read
  `/var/run/*.pid` (mode 0600, root-owned), unreadable after the privilege
  drop. Reverted to an exact-name `kern.proc` sysctl scan - no subprocess,
  unprivileged, immune to PID recycling. This works when
  `security.bsd.see_other_uids=1`; with that disabled, non-root users may not
  see root-owned `powerd` / `powerdxx`, and the UI can show "Stopped".
- **F3b:** CPU temperature renders "N/A" instead of "-1.0 °C" when neither
  MSR (`cpuctl`) nor ACPI thermal zone telemetry exists.
- **F3c:** Battery charge reads are validated (a failed
  `hw.acpi.battery.life` read no longer shows a stale/0% bar); hosts
  without an ACPI battery report "No battery" and hide the charge bar.
- **H2:** nvidia-smi, pciconf (GPU scan) and pkg probe results are only
  committed when the subprocess exits successfully.

### Changed
- pkg/ports refresh cadence is ~60 s (600 ticks) instead of ~5 min.
- The compiled `monbsd` binary is no longer tracked in git; build
  artifacts are covered by `.gitignore`.

## [0.1.1] - 2026-08-12

Code review remediation release. IDs reference the v0.1.0 review findings
(S/C/L) and newly discovered issues (N) in PLAN.md.

### Security
- **S1/N2:** Root privileges are no longer held for the process lifetime.
  `/dev/cpuctl0` and `/dev/io` are opened once at startup with `O_CLOEXEC`
  (so `fork()`+`execv()` children never inherit them), then privileges are
  permanently dropped via `setresgid()`/`setresuid()` before the UI starts;
  failure to drop is fatal (fail closed). MSR reads and PCI config-space
  access continue to work through the cached descriptors.
- **S3/N1:** All system-provided strings shown in the UI (hostname, CPU
  model, GPU model, Cx states, frequency levels, WiFi SSID) are sanitized of
  terminal control characters.

### Fixed
- **N1/L3:** Tree did not compile (missing `sanitize_str()`); completed the
  half-merged SSID feature using the native `<net80211/ieee80211_ioctl.h>`.
- **S2:** SIGINT/SIGTERM/SIGHUP now restore the terminal and exit 128+signo.
- **C1:** "Cores" actually reported logical threads; now sourced from
  `kern.smp.cpus` and honestly labeled "Threads".
- **C2:** `nvidia-smi` ran synchronously in the render loop; it now runs on
  a detached thread (same pattern as the pkg probe), eliminating UI stalls,
  and GPU fields persist between probes.
- **C3:** Frequency levels no longer show the "3600/70000 MHz" power suffix.
- **C4:** Header box is now correctly centered (26 columns, not 24).
- **C5/L5:** Duplicate disk targets are deduplicated; filesystems with zero
  blocks no longer cause a divide-by-zero.
- **C6:** `hw.acpi.battery.state` is decoded as a bitmask
  (discharging/charging/critical) instead of the inverted `== 7` test.
- **C7:** Ports count now matches the repository name "local" exactly
  instead of substring matching.
- **C8/N3:** `print_val()` no longer emits negative printf precision at
  narrow widths; truncation degrades cleanly.
- **N4:** PCI device count renders "N/A" when unavailable instead of
  "-1 devices".
- **L1:** Refuses to run when stdin/stdout are not terminals.
- **L2:** x86-only code paths (CPUID, RDMSR, inl/outl PCI scan) are guarded
  by `MONBSD_X86`; other architectures build and run with reduced telemetry.
- **L6:** GNU-specific pattern rule replaced with a portable `.c:` suffix
  rule (works with both bmake and GNU make).
- **L4:** New `make bench`, `make check` (exit-77 skip convention in the
  hardware tests), and `make install-user` targets.

### Changed
- UI label "Cores:" is now "Threads:" (value semantics are now honest).

## [0.1.0] - 2026-03-11

### Initial Release
- Initial implementation of `monbsd` system monitor.
- CPU/GPU frequency and temperature tracking.
- Network and disk usage monitoring.
- ACPI and battery status tracking.
- Terminal-based UI with resizing support.
- Project restructuring for public release.
- Makefile for easy building and installation.
