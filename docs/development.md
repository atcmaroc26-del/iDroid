# Development & Debugging

Workflows for testing `ikernel`, iterating on a device without rebuilding the APK, using
`ikernel` diagnostic options, driving the panel/audio links, and avoiding common pitfalls.

For GPU development boot, GPU tests, frame-rate measurement, and `gpu-host` debugging, see
[gpu/README.md](../gpu/README.md).

## Common commands

```sh
scripts/build-guest.sh      # tests/guest -> build/guest (needs the iOS SDK)
scripts/run.sh --log missing /usr/local/bin/foundation   # run one guest program under ikernel
scripts/test-guest.sh       # run all self-checking guest and host tests
scripts/test-abi.sh         # compare ikernel's answers with XNU's (tests/abi/README.md)
scripts/test-audio.sh       # boot iOS, play a tone inside iOS, verify it on the audio link
scripts/boot.sh [options]   # boot iOS as adb's shell user, outside the app (boot.sh stop to end)
scripts/sym.sh 0x18053efd8  # resolve a guest address in the firmware's shared cache
```

## Device targets (`IDROID_TARGET`)

Two locations on a device can hold the firmware, selected via `IDROID_TARGET`
(`scripts/device.sh`); a third, `local`, takes no device at all:

- **`shell` (default):** `/data/local/tmp/idroid`, run as `adb`'s shell user. Logs go to
  `/data/local/tmp/idroid/boot.log` and any `ikernel` option can be passed directly to
  `scripts/boot.sh`.
- **`app`:** the Android app's own data directory (`/data/user/0/dev.idroid.panel/files`),
  accessed as the app's user via `run-as dev.idroid.panel`.

- **`local`:** this machine, which must be arm64 Linux (5.13 or later; 5.10 where the
  processor has no PAuth), with no device and no `adb`. `ikernel` is a static binary that
  needs only the Linux kernel, so the Android build (`build/android/ikernel`) runs there as
  it is. The firmware lives in `work/local/root` (or `$IDROID_LOCAL_DIR/root`). See
  [Running without a device](#running-without-a-device-idroid_targetlocal).

Both physical arm64 phones and the arm64 Android emulator work (the emulator renders on the
CPU).

Because an unpacked firmware is ~28 GB, one copy is enough. On a device that already has the
app's firmware installed, run tests directly against it — beside the running app system and
without killing it:

```sh
IDROID_TARGET=app scripts/run.sh /usr/local/bin/foundation
IDROID_TARGET=app scripts/test-guest.sh
```

Under `IDROID_TARGET=app`, your newly built `ikernel` is pushed to the app's `files/dev/`
and executed from there with its own `--scratch` directory (`run-as` is permitted to execute
files in the app's data directory even though the app process itself cannot), so testing a
kernel change requires no APK rebuild.

### Running without a device (`IDROID_TARGET=local`)

On an arm64 Linux machine (a server, a CI runner) the guest tests run directly:

```sh
scripts/build-fwprep.sh host
build/host/fwprep install -firmware DIR -root work/local/root -ikernel build/android/ikernel
IDROID_TARGET=local scripts/run.sh /usr/local/bin/foundation
IDROID_TARGET=local scripts/test-guest.sh
```

- `run.sh`, `test-guest.sh`, `test-host.sh` and `prepare-data.sh` support it. Booting the full
  system, the app and the GPU scripts still take a device.
- The NDK has no arm64 Linux host build and the guest tests need the iOS SDK, so
  `build/android/ikernel`, `build/guest/` and `build/host/locktest` are usually built on
  another machine and copied over; the scripts run them as they are. `fwprep` is built on
  the machine itself (Go and a C compiler).
- `run.sh` first ends the processes still running `work/local/ikernel` from an earlier run;
  nothing else of the user's is touched.

### Configuring and inspecting the app's boot

- **View iOS log in the app:**
  ```sh
  adb shell run-as dev.idroid.panel cat files/ikernel.log
  ```
- **Pass `ikernel` flags to the app's next boot:** write one argument per line in
  `files/ikernel.args`.
- **Run a different guest binary instead of `launchd` in the app:** put the guest executable
  path in `files/ikernel.run`.

## `ikernel` CLI options

Options accepted by `ikernel` (via `scripts/boot.sh [options]`, `scripts/run.sh`, or
`files/ikernel.args` one per line):

| Option | Effect |
| --- | --- |
| `--log trap,missing,load,vm,path,enter,caller,frames,net` | What to trace: every trap, unimplemented calls, loaded images, memory operations, path translation, trap entries, callers' stacks; `frames` logs once per second the display swaps shown and how long each waited; `net` logs IP socket setup/endpoints/options/errors, NECP, `resolve4`, and guest stdout/stderr, with separate per-process 4,096-record caps for network and guest-output records and without packet payloads or local Unix IPC |
| `--only PROG,…` | Trace and probe only the named programs (applies to `net` as well as `trap`, `enter`, `vm`, `path`, and `caller`); also limits every `--guest-env` to those programs |
| `--guest-env K=V` | Add an environment variable to every program, or only those named by `--only` (`OS_ACTIVITY_DT_MODE=1` routes `os_log` to `stderr`) |
| `--probe ADDR[:HITS[:REG:OFF[:OFF2]]]` | Log registers (and optional memory dereference) when execution hits a guest address |
| `--probe-after N` | Delay `--probe` activation until `N` traps have elapsed |
| `--poke ADDR=INSN` | Patch a 32-bit instruction at a guest address |
| `--panel-port N` | TCP port for the panel link (`0` disables it) |
| `--scratch DIR` | Separate directory for this run's shared arena, allowing a guest run beside a booted system on the same root |
| `--gpu SOCKET`, `--gpu-not PROG`, `--gpu-record FILE` | Hardware rendering ([gpu/README.md](../gpu/README.md)): GPU host socket; programs excluded from GPU; replay device answers from a record with no host |
| `--refresh HZ` | Panel refresh rate (default `60`): sets Core Animation's display beat for the boot, read from the argument once at startup. The Android app also requests that rate for its window and panel layer, and it moves those requests with battery saver while the guest runs (60 Hz with saver on, back to the guest's own rate with saver off). The guest's own beat stays at the boot value until reboot, which is the capped peak whether saver was on at boot or not. While saver is on the guest may pace above the 60 Hz panel until saver turns off |

For a targeted network failure, use `net` without `trap`; tracing every Mach and kqueue call
can keep a full system from reaching its Home Screen. On a full GPU boot, **do not add
`--only`**: it also withholds `boot-gpu.sh`'s `--guest-env` workarounds from every unnamed
program. In particular, `backboardd` then loses `CA_DISABLE_PRECOMPILED_PIPELINES=1`, builds
Core Animation's unsupported in-place framebuffer pipeline, and crash-loops before the Home
Screen. Keep the normal environment and filter the `[net tid … /path/program]` records after
the capture instead:

```sh
scripts/boot-gpu.sh --log net
```

Every process has separate 4,096-record network and guest-output limits. `OS_ACTIVITY_DT_MODE=1`
is useful for a targeted standalone daemon run, but omit it for a full-system A/B capture so
the diagnostic boot differs from the working boot only in `--log net`.

#### Capturing the app's prepared system from Windows

On a debuggable build (`run-as dev.idroid.panel` works), a developer kernel can take over the
app's already prepared root without replacing the APK or erasing guest data. Download and
extract this change's Test run artifact **`app-net-diagnostic`** (not the APK artifact), open
the installed app normally to its Home Screen once, and connect USB debugging. In the extracted
folder, in PowerShell (`Set-ExecutionPolicy -Scope Process Bypass` permits scripts for that
window only):

```powershell
.\diagnose-app-net.ps1 start .\ikernel
.\diagnose-app-net.ps1 mark Today
# Open App Store > Today and wait for its result.
.\diagnose-app-net.ps1 mark Search
# Search for "Apple Store" and wait for its result.
.\diagnose-app-net.ps1 collect .\store-net
.\diagnose-app-net.ps1 restore
```

A locally built `build/android/ikernel` and `scripts/diagnose-app-net.ps1` work the same way;
in the larger `android-arm64` artifact the binary is `android/ikernel`.

The script saves the ordinary boot's exact panel, GPU, and guest-environment arguments, stops
that boot, and starts `files/dev/ikernel-net` with only `--log net` added. It waits for the
panel's `IDPW` greeting, verifies that the app attached to that one system rather than booting
another, and rejects the known `backboardd` Metal crash-loop instead of leaving the screen stuck.
Wait for a visible Home Screen before marking **Today** and **Search**.

`collect` writes `store-net.zip` without stopping the capture. It contains the complete
`net-diag.log`, a filtered `store-net.log` (all `[net]` records plus Store/network-daemon output),
the normal and effective diagnostic argv, GPU log, network configuration, and all app-user
processes. `-Only PROG,…` changes which programs' stdout/stderr enter `store-net.log`; it never
changes the boot environment. `restore` ends the developer processes and opens the packaged
kernel again. The script does not write `ikernel.args`, change launchd jobs, uninstall the APK,
or clear firmware/data. `-Serial SERIAL` selects a device when more than one is connected. Do
not use an Apple ID sign-in as a network test.

### Panel settings and the input path (phone)

- **Refresh cap** (`panel`/`refresh-cap`: Automatic `0`, Stable `60`, or `120`, chosen by
  `RefreshRatePolicy`). The app requests the highest same-resolution mode that is within both
  the display's peak and the cap; an advertised fractional rate (119.88 Hz) is kept rather than
  rounded. Dynamic battery saver still caps the live window/layer request to 60 Hz, but the
  guest's Core Animation beat is fixed at boot (`--refresh`), so changing the cap for the guest's
  own pacing needs a reboot. Stable 60 is an A/B diagnostic for frame-pacing problems, not a
  default: it cannot fix a GPU completion-wait or render-pass bottleneck by itself.
- **Touch batching and reconnects** (`PanelPacketBatch`, `PanelLink`). One `ACTION_MOVE`
  replays every historical sample in order, each with its own `TIME`, as a single queued write;
  the writer coalesces only packets already queued (never waiting to fill a batch). Every queued
  packet carries the connection generation it was created on: after a reconnect, a stale packet
  is dropped rather than sent to the new server, and the new connection's head packet is left
  queued. `PanelPerformanceTest` (host JVM) covers the wire format, coalescing bound, reconnect
  generations, and refresh caps; `tests/host/panelinputtest.cpp` covers the kernel's decoder
  against fragmented and coalesced streams.
- **Guest navigation bar** (`panel`/`guest-navigation`, off by default; `GuestNavigationBar`).
  Reserves stable space above Android's bottom gesture zone (using ignoring-visibility insets so
  a transient system-bar peek does not resize the `SurfaceView`), and hides in picture-in-picture.
  Back synthesizes a left-edge swipe, Home sends HID consumer `0x40` down/up, and App Switcher a
  bottom-edge swipe with a hold; each holds a finger slot invalidated by a serial on any real
  touch, disconnect, Home, or backgrounding. The fourth button cancels guest touches and calls
  `moveTaskToBack`. None of these change Android's own navigation mode, and their gesture
  acceptance on a given guest/host needs on-device confirmation.

## Panel link & audio link (`tools/panel.py`)

**Panel link (port `27042`):** served by `backboardd` once it starts (roughly 20 seconds
into a boot; connecting earlier hangs waiting for the listener). Serves multiple clients at
once, including the Android app and `tools/panel.py`. In the app, when another program has
ports `27042`/`27043` at boot (or `ikernel.args` sets `--panel-port`), the app records the
active port in `files/panel.port` for the phone or `files/watch/panel.port` for the watch
(absent for the usual port `27042`).

```sh
adb forward tcp:27042 tcp:27042
tools/panel.py swipe 0.5 0.995 0.5 0.3 shot home.png

# When relocated in the app (keep local port 27042, forward to the recorded device port):
PORT=$(adb shell run-as dev.idroid.panel cat files/panel.port)  # or files/watch/panel.port
adb forward tcp:27042 tcp:$PORT
tools/panel.py swipe 0.5 0.995 0.5 0.3 shot home.png
```

Use `scripts/panel.sh` when targeting a second device via `ANDROID_SERIAL` on a separate
local port (`PANEL_PORT`, default `27142`).

**Audio link (port `27043`):** streams 16-bit stereo 48 kHz PCM from `/dev/idroid-audio`
whenever iOS plays sound (when the app relocates the panel link to `PORT`, the audio link
uses `PORT + 1`):

```sh
adb forward tcp:27043 tcp:27043
tools/panel.py listen out.wav 10

# When relocated in the app (keep local port 27043, forward to PORT + 1):
adb forward tcp:27043 tcp:$((PORT + 1))
tools/panel.py listen out.wav 10
```

## Data volume & shared cache updates

### Data volume (`scripts/prepare-data.sh`)

Run automatically by `run.sh`, `boot.sh`, and `demo.sh`, `scripts/prepare-data.sh` invokes
`fwprep data` on the device to create or update the Data volume's restore leftovers
(directories, persona manifest, finished Setup Assistant, disabled missing-hardware daemons,
and the sparse APFS image at `/dev/disk0s1` formatted by the firmware's `newfs_apfs`).

By default `fwprep data` disables the lock screen via SpringBoard's `SBDontLockEver` managed
preference. Set `IDROID_LOCKSCREEN=1` in the environment to keep the lock screen enabled.

### Shared cache patches (`tools/fwprep/cache.go`)

`tools/fwprep` is the single source of truth for firmware preparation on both the app and
host scripts. To add a new patch to the shared cache:

1. Add the patch entry to `codePatches` in `tools/fwprep/cache.go`.
2. Apply it incrementally to an already-prepared cache without re-unpacking the firmware:
   ```sh
   scripts/build-fwprep.sh host
   build/host/fwprep cache -patch-only work/cache/24B156
   ```
   On a device, point `-patch-only` at
   `root/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld`.

## Profiling helpers

- `scripts/guest-ps.sh` — runs on device; lists live guest processes with host PID, name,
  CPU ticks, and thread count.
- `scripts/sample-guest.sh NAME [TICKS] [WAIT_SECONDS]` — runs on device (requires root /
  `su 0`); waits until guest process `NAME` exceeds `TICKS`, then captures a 3-second
  `simpleperf` CPU call-graph profile.

## Things that cost time (debugging pitfalls)

- **Toybox `grep` on Android:** `a\|b` silently matches nothing without error. Use
  `grep -E 'a|b'` (and `-a` on binary/mixed logs), or pull the log and search on macOS.
- **Guest backtraces via `kill -30`:** `adb shell kill -30 PID` (using the *host* PID of a
  guest process) dumps every guest thread's PC and stack frames to the log; resolve them
  with `scripts/sym.sh`. Note that it freezes the process for several seconds.
- **Guest `stderr` and `os_log`:** reach the log with `--log trap` or the lighter `--log net`
  (add `--guest-env OS_ACTIVITY_DT_MODE=1` for `os_log`).
- **`--only` also scopes `--guest-env`:** it is not only a log filter. On a full GPU boot it
  removes Core Animation/RenderBox's required environment from `backboardd` and SpringBoard
  unless they are named, causing Metal crash-loops or black rendering. For a full-system
  network capture, use `--log net` without `--only` and filter process-tagged lines offline.
- **`run.sh` vs booted system:** under `IDROID_TARGET=shell`, `scripts/run.sh` kills any
  booted `shell` system because both share the same arena directory. Running beside a booted
  system requires `--scratch` (handled automatically by `IDROID_TARGET=app scripts/run.sh`
  and `scripts/test-gpu.sh`).
- **Slow `/proc` walks as the app user:** scanning all of `/proc` takes ~8 seconds on a
  phone because every other user's directory is refused individually. Always filter first
  with `ps -o pid= -u $(id -u)`.
- **Slow boots:** a slow boot is usually waiting on a daemon that hangs or crash-loops, not
  doing useful work. Check which processes keep restarting and look for watchdogs firing at
  10, 60, 240, and 300 seconds.
- **First boot of a new Data volume:** runs iOS migration for 49 system apps and takes
  several minutes. On the Android emulator it takes ~3× longer if the app window stays in
  front, because every frame of the progress bar crosses the panel link.
- **`launchd` job cache:** this firmware's `launchd` loads jobs **only** from
  `/System/Library/xpc/launchd.plist`. A plist dropped into `LaunchDaemons` is ignored. To
  add a permanent iDroid daemon, use `fwprep job`; to inject a temporary job for one test
  boot, see `scripts/test-audio.sh`.
- **Unsigned guest binaries:** `dyld` refuses unsigned code in the root; an ad hoc signature
  (`codesign -s -`) is enough.
