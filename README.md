# monbsd - FreeBSD System Monitor

`monbsd` is a lightweight, terminal-based system monitor for FreeBSD laptops. It focuses on thermal performance, power management, and core hardware status in a compact terminal layout.

## Features

- **Thermal Monitoring:** Real-time CPU temperature (hottest core via `coretemp(4)`/`amdtemp(4)`), TjMax and TCC-trip state, ACPI thermal zone against its `_PSV`/`_HOT`/`_CRT` trip points, plus GPU telemetry where supported.
- **Power Management:** Displays ACPI Cx state information, battery and AC-line status, fan status, `powerd` / `powerd++` (`powerdxx`) detection, the active `cpufreq(4)` driver and, under Intel Speed Shift / AMD CPPC, the energy/performance preference (EPP).
- **CPU & GPU Insights:** Live CPU frequency tracking, logical core count, PCI / PCIe link and ASPM counts, GPU model detection, Intel i915 frequency/throttle telemetry (drm-kmod), and NVIDIA telemetry via `nvidia-smi`.
- **Network & Storage:** Monitors active network interfaces with RX/TX rates and shows disk usage for selected FreeBSD mount points.
- **Software Inventory:** Counts installed `pkg` packages, ports-tree packages, Linux compatibility binaries, and user-local executables.
- **Laptop Centric:** Automatically resizes to the terminal and keeps the layout readable on smaller screens.

## Prerequisites

- **FreeBSD:** Developed and tested on FreeBSD.
- **FreeBSD release:** FreeBSD 14.0 or later is required because startup uses `clearenv(3)`.
- **Architecture:** MSR live frequency (APERF/MPERF) requires **amd64 or i386**. Every other probe is architecture-neutral; other architectures build and run with reduced telemetry.
- **Permissions:** Everything except MSR live frequency works as an ordinary user, including PCI device counting. PCIe/ASPM link detail needs a read-write `/dev/pci` (root:wheel 0644; the kernel answers `EPERM` to config reads on a read-only descriptor) and shows `N/A (needs root)` without it. For the MSR and PCIe paths, `monbsd` opens `/dev/cpuctl0` at startup; install it setuid root (`make install`) or run it with `sudo`. Privileges are permanently dropped before the UI starts; only the pre-opened, close-on-exec descriptor is retained.
- **Kernel modules (all optional):** `coretemp` (Intel) or `amdtemp` (AMD) provide `dev.cpu.N.temperature`; `cpuctl` enables the MSR path; `i915kms` / `amdgpu` from drm-kmod provide GPU state. Add e.g. `coretemp_load="YES"` to `/boot/loader.conf`.

Without `/dev/cpuctl0` access, `monbsd` still runs:

| Probe | Without `/dev/cpuctl0` |
|-------|------------------------|
| CPU temperature | `dev.cpu.N.temperature` (unaffected), else ACPI thermal zone, else `N/A` |
| Live frequency | `dev.cpu.0.freq` |
| PCI devices | unaffected (`/dev/pci`, read-only) |
| PCIe links / ASPM | `N/A (needs root)` unless run through the setuid install |
| Everything else | unchanged |

### Dependency checklist

Run `monbsd --check` at any time. It probes this machine, prints `[ OK ]`, `[WARN]`, `[FAIL]` or `[INFO]` for each item and, for every gap, the exact command that fixes it. Nothing here is mandatory except FreeBSD itself; each gap only disables the feature named.

| Feature | Needs | How to get it |
|---------|-------|---------------|
| Build | `cc` (base system `clang`), `make` (BSD make) | in the FreeBSD base system |
| Live frequency | `cpuctl(4)` and root at startup (setuid install) | `sysrc -f /boot/loader.conf cpuctl_load=YES` |
| CPU temperature | `coretemp(4)` (Intel) or `amdtemp(4)` (AMD) | `sysrc -f /boot/loader.conf coretemp_load=YES` (or `amdtemp_load=YES`) |
| Frequency following load | `powerd(8)` or `powerd++` (not needed with HWP/CPPC) | `sysrc powerd_enable=YES && service powerd start` or `pkg install powerdxx` |
| GPU frequency / throttle | drm-kmod KMS driver | `pkg install drm-kmod && sysrc kld_list+=i915kms` (`amdgpu` for AMD) |
| NVIDIA GPU stats | `nvidia-smi` from the NVIDIA driver | `pkg install nvidia-driver` |
| Package counts | `pkg(8)` bootstrapped | `pkg bootstrap` |
| Control keys `e x p f` | the installed helper and membership of its group | `sudo make install`, then `pw groupmod wheel -m <login>` and log in again |

## Installation

To build and install `monbsd` as a system command:

```bash
make
sudo make install
```

This one command installs everything: `/usr/local/bin/monbsd`, the control helper `/usr/local/libexec/monbsd-ctl` and the man page. Then just run `monbsd`; the `e` / `x` / `p` / `f` keys (EPP, Cx limit, powerd mode, pinned frequency) work out of the box for members of group `wheel` (use `sudo make install CTL_GROUP=operator` for another group). monbsd is setuid root only to open `/dev/cpuctl0` at startup and drops privileges before the UI starts; the helper is a separate setuid binary that accepts only a fixed set of validated requests. Remove everything with `sudo make uninstall`.

For a per-user install without root (read-only monitoring, no control keys, reduced telemetry):

```bash
make install-user
```

This installs to `~/.local/bin/monbsd`. Remove it with `make uninstall-user`.

## Usage

Simply run:

```bash
monbsd
```

Press `q` (or `Q`, Ctrl+C) to exit. The terminal must be at least 80x24; smaller shows a notice instead of a broken layout. Only one monbsd runs per user (`/tmp/monbsd.<uid>.lock`, released by the kernel if it dies); `--no-lock` allows another. Options: `-c`/`--check`, `-V`/`--version`, `-h`/`--help`. `p` and `f` ask for a second press of the same key within about 3 seconds before acting. With the control helper installed: `e` cycles EPP, `x` cycles the Cx limit, `p` cycles the powerd/powerd++ mode (adaptive, hiadaptive, max, min; restarts the daemon with its other options kept), `f` pins the CPU frequency to the next lower level (only for drivers with frequency levels and no running powerd).

## Configuration

`monbsd` is currently zero-config. It automatically detects hardware and active network interfaces.

## Notes

- **"Ports" count:** packages whose `pkg` repository name is exactly `local` are counted as ports-tree installs. Packages built by poudriere/synth carry the builder's repository name and are not counted. `pkg` data refreshes about every 60 seconds; a failed query keeps the last known value, showing `N/A` until a query succeeds.
- **Power daemons:** `powerd`, `powerd++` and `powerdxx` are detected by an exact-name process scan via the `kern.proc` sysctl. (The `sysutils/powerdxx` port installs the binary as `powerd++` and symlinks `powerdxx` to it; started from its rc script the process appears as `powerd++`; only a manual `powerdxx` invocation shows that name.) Non-root runs need the default `security.bsd.see_other_uids=1` setting to see root-owned daemons. Under `hwpstate_intel` (Intel Speed Shift) and AMD CPPC the hardware picks the frequency and no `freq_levels` exist; monbsd shows the driver and EPP instead. (AMD in Cool'n'Quiet P-state mode has levels and works with powerd as usual.)
- **Thermals:** "State" compares the hottest ACPI thermal zone with its own trip points; "TCC tripped" is the sticky `dev.cpu.0.coretemp.throttle_log` flag.
- **PCI / PCIe:** counts come from `PCIOCGETCONF` on `/dev/pci` (all PCI domains); "PCIe Links" shows functions with a PCI Express capability and how many have ASPM enabled. `PCIOCREAD` (needed for the PCIe link state) is refused on a read-only descriptor, so monbsd opens `/dev/pci` read-write at startup while root and keeps that descriptor after dropping privileges (the same model as `/dev/cpuctl0`); without it the PCIe row shows `N/A (needs root)`. If `/dev/pci` cannot be queried at all, `pciconf -l` supplies the count.
- **GPU telemetry:** The program enumerates GPUs from `pciconf -lv`. NVIDIA devices get temperature, utilization, and VRAM data through `nvidia-smi` when available. Intel GPUs report requested/actual/maximum frequency and the throttle flag from drm-kmod's linuxkpi sysfs sysctls (`sys.class.drm.cardN.*`), matched to the PCI device through `dev.drmn.N.%parent`; with no KMS driver loaded the row says so. AMD GPUs currently show model and driver state only.
- **Control (optional):** monbsd itself never writes sysctls. With the helper that `sudo make install` installs (mode 4750 root:wheel), `e` steps the energy/performance preference through four presets (0, 1/4, 1/2, full) on all CPUs, in the scale the running kernel states for the node: 0-100 on FreeBSD 14.x and 15.0 (Intel HWP; no AMD EPP node there), 0-255 on `main` (Intel HWP and AMD CPPC) and `x` steps the deepest allowed C-state. The helper accepts only four verbs (`epp`, `cx`, `freq`, `powerd`), runs one at a time (`/var/run/monbsd-ctl.lock`), validates every argument and logs each request to syslog. Changes are runtime-only; persist them in `sysctl.conf`/`loader.conf`. See `docs/CONTROL-DESIGN.md`.

## Development

```bash
make tests   # build the test programs
make check   # run tests; hardware tests SKIP (exit 77) without /dev access
make bench   # build the benchmarks
```

`make check` includes x86-specific tests (`test_compile`, `test_cpuid`, `test_cpuctl`, `test_aperf`) that exercise the privileged telemetry paths, `test_pci` (live `/dev/pci` scan cross-checked against `pciconf -l`), and two hardware-free logic tests (`test_pcie_logic`, `test_telemetry_logic`) that run the real `src/monbsd.c` against a faked PCI ioctl and sysctl table.

## Architecture & Security Model

`monbsd` is a single-source-file (`src/monbsd.c`) program, organized top to bottom into clearly
commented sections: terminal control, direct hardware access, subprocess helpers, the background
package-count thread, data gathering, and rendering. See the file header comment in
`src/monbsd.c` for a full breakdown.

Because `monbsd` can read CPU MSRs directly, it may be installed setuid root. It needs that
privilege only at startup: `main()` opens `/dev/cpuctl0` while the effective UID is still root
and marks it close-on-exec, then permanently
drops the effective, real and saved UID and GID back to the invoking user via
`setresgid()`/`setresuid()` before the UI starts. A failed drop is fatal, so the render loop
never runs with an elevated effective UID. Because credentials are checked at `open(2)` time,
MSR reads keep working through the retained descriptor.

Since the drop targets the *real* UID, running `monbsd` as root (via `sudo`) legitimately leaves
it as root. Two narrower mechanisms limit exposure regardless of how it was started:

- Any operation that touches the invoking user's files (e.g. counting executables in
  `~/.local/bin`) lowers the effective UID to the real UID for the duration of that scan only,
  so the access checks carry the invoking user's authority, then restores it (or exits, rather
  than continuing at the wrong privilege level, if the restore fails).
- All subprocesses (`pkg`, `pciconf`, `swapinfo`, `nvidia-smi`) are launched with `fork`/`execv`
  directly (never a shell), and the *forked child* permanently drops both UID and GID to the
  real, unprivileged user before `exec` — this affects only the child, not the parent.

All string handling uses fixed-size buffers filled via `strlcpy()`/`snprintf()` (never
`sprintf`/`strcpy`), and the only heap allocations on the data path are short-lived and freed on
every code path (see the "Memory model" note in `src/monbsd.c`).

## License

This project is licensed under the 2-Clause BSD License. See the [LICENSE](LICENSE) file for details.

## Version

v0.2.0
