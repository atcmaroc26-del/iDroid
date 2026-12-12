# SPDX-License-Identifier: GPL-3.0-or-later

"""Exercise the POSIX shell embedded in diagnose-app-net.ps1 without a phone."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time


REPO = Path(__file__).resolve().parents[2]
SCRIPT = (REPO / "scripts/diagnose-app-net.ps1").read_text(encoding="utf-8")
BLOCKS = re.findall(r"@'\n(.*?)\n'@", SCRIPT, re.S)
assert len(BLOCKS) == 7, len(BLOCKS)
PRELUDE, _, ASSERT_BLOCK, INSTALL_BLOCK, PREPARE_BLOCK, START_BLOCK, STATE_BLOCK = BLOCKS


def setup_proc(root, pid, exe, argv):
    proc = root / "proc" / str(pid)
    task = proc / "task" / str(pid)
    task.mkdir(parents=True, exist_ok=True)
    link = task / "exe"
    if link.exists() or link.is_symlink():
        link.unlink()
    link.symlink_to(exe)
    (proc / "cmdline").write_bytes(
        b"\0".join(os.fsencode(arg) for arg in argv) + b"\0"
    )


def main():
    # A full GPU boot must not use --only: proc.cpp also scopes every --guest-env by it,
    # removing backboardd's required CA_DISABLE_PRECOMPILED_PIPELINES=1 workaround.
    assert "--log net" in START_BLOCK
    commands = "\n".join(
        line for line in START_BLOCK.splitlines() if not line.lstrip().startswith("#")
    )
    assert "--only" not in commands
    assert "OS_ACTIVITY_DT_MODE" not in commands
    assert 'printf \'%s\\n\' "$DEV/ikernel-net" "$@" > "$D/net-diag-args.txt"' in START_BLOCK

    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        data = root / "files"
        dev = data / "dev"
        bindir = root / "bin"
        calls = root / "calls"
        for directory in (dev, bindir, calls, root / "proc"):
            directory.mkdir(parents=True, exist_ok=True)
        native = root / "native"
        native.mkdir()
        packaged = native / "libikernel.so"
        packaged.write_text("")
        packaged.chmod(0o755)
        gpu = native / "libgpuhost.so"
        gpu.write_text("")
        gpu.chmod(0o755)
        stage = root / "stage-ikernel"
        stage.write_text(
            '#!/bin/sh\necho "usage: ikernel --root DIR [--log trap,missing,load,vm,path,net]"\n'
            "exit 2\n"
        )
        stage.chmod(0o755)
        (bindir / "ps").write_text(
            """#!/bin/sh
case " $* " in
  *" PID,CMD "*)
    echo "PID CMD"
    for p in "$FAKE_PROC"/[0-9]*; do
      [ -d "$p" ] && echo "$(basename "$p") guest-$(basename "$p")"
    done
    ;;
  *)
    for p in "$FAKE_PROC"/[0-9]*; do [ -d "$p" ] && basename "$p"; done
    ;;
esac
"""
        )
        (bindir / "getprop").write_text("#!/bin/sh\necho fake-$1\n")
        (bindir / "setsid").write_text(
            """#!/bin/sh
name=$(basename "$1")
printf '%s\n' "$@" > "$FAKE_CALLS/$name.args"
case "$1" in
  */libgpuhost.so) echo 'gpu-host: listening on @dev.idroid.panel.gpu' >> "$D/net-diag-gpu.log" ;;
  */ikernel-net) echo 'diagnostic booted' >> "$D/net-diag.log" ;;
esac
# The real host stays up after listening; exiting here races start's kill -0 liveness check.
sleep 2
"""
        )
        for tool in bindir.iterdir():
            tool.chmod(0o755)

        guest = [
            str(packaged),
            "--root", str(data / "root"),
            "--battery-socket", str(data / "battery.sock"),
            "--gpu", "@dev.idroid.panel.gpu",
            "--gpu-not", "cameracaptured",
            "--guest-env", "CA_DISABLE_PRECOMPILED_PIPELINES=1",
            "--guest-env", "CA_DISABLE_COMPRESSED_CG_IMAGES=1",
            "--guest-env", "RB_DISABLE_GPU=1",
            "--guest-env", "CA_DISABLE_COMPUTE_BLUR=1",
            "--guest-env", "CA_DISABLE_BACKDROP_COMPUTE=1",
            "--refresh", "120",
            "--panel-port", "27044",
            "/sbin/launchd",
        ]
        gpu_args = [
            str(gpu),
            "--env", "TU_DEBUG=noubwc",
            "--env", "TEST=two words",
            "--mode", "1264x2780",
            "--display", str(native / "libidroidrelay.so"),
            "@dev.idroid.panel.gpu",
        ]
        setup_proc(root, 100, packaged, guest)
        setup_proc(root, 101, gpu, gpu_args)
        setup_proc(root, 999, Path("/system/bin/sh"), ["sh"])
        env = os.environ.copy()
        env.update(
            PATH=str(bindir) + ":" + env["PATH"],
            FAKE_PROC=str(root / "proc"),
            FAKE_CALLS=str(calls),
            D=str(data),
        )

        def run(text, check=True):
            adapted = (PRELUDE + "\n" + text).replace(
                "D=/data/user/0/dev.idroid.panel/files", 'D="$D"'
            ).replace("/proc/", "$FAKE_PROC/")
            result = subprocess.run(
                ["sh"], input=adapted, text=True,
                capture_output=True, env=env, timeout=10,
            )
            if check and result.returncode:
                raise AssertionError((result.returncode, result.stdout, result.stderr))
            return result

        run(INSTALL_BLOCK.replace("__STAGE__", str(stage)))
        assert (dev / "ikernel-net").exists()
        prepared = run(PREPARE_BLOCK)
        assert "port=27044 gpu=yes" in prepared.stdout, prepared.stdout
        assert (dev / "guest.args").read_text().splitlines() == guest[1:]
        assert (dev / "gpu.args").read_text().splitlines() == gpu_args[1:]

        started = run(START_BLOCK)
        assert started.stdout.strip().splitlines()[-1] == "27044", started.stdout
        kernel_args_file = calls / "ikernel-net.args"
        gpu_args_file = calls / "libgpuhost.so.args"
        for _ in range(50):
            if kernel_args_file.exists() and gpu_args_file.exists():
                break
            time.sleep(0.02)
        expected = [str(dev / "ikernel-net")] + guest[1:-1] + [
            "--log", "net", "/sbin/launchd"
        ]
        actual = kernel_args_file.read_text().splitlines()
        assert actual == expected, (actual, expected)
        assert (data / "net-diag-args.txt").read_text().splitlines() == actual
        assert gpu_args_file.read_text().splitlines() == gpu_args
        assert "TEST=two words" in gpu_args_file.read_text().splitlines()

        # Default port when the app did not need an override.
        without_port = [
            arg for index, arg in enumerate(guest)
            if index not in (len(guest) - 3, len(guest) - 2)
        ]
        setup_proc(root, 100, packaged, without_port)
        run(PREPARE_BLOCK)
        assert (dev / "diag.port").read_text().strip() == "27042"

        # Reject an inherited broad trace before stopping the working boot.
        setup_proc(root, 100, packaged, guest[:-1] + ["--log", "trap", "/sbin/launchd"])
        rejected = run(PREPARE_BLOCK, check=False)
        assert rejected.returncode == 4, (rejected.stdout, rejected.stderr)

        # All guest forks inherit launchd's host argv. The saved PID, not argv counting,
        # identifies the one launchd; all 63 guests are legitimate diagnostic processes.
        shutil.rmtree(root / "proc" / "100")
        shutil.rmtree(root / "proc" / "101")
        setup_proc(root, 200, dev / "ikernel-net", expected)
        (dev / "diag-kernel.pid").write_text("200\n")
        for child in range(201, 263):
            setup_proc(root, child, dev / "ikernel-net", expected)
        kill_fn = """kill() {
  sig="$1"; shift
  for p in "$@"; do
    if [ "$sig" = -0 ]; then [ -d "$FAKE_PROC/$p" ] || return 1
    else rm -rf "$FAKE_PROC/$p"; fi
  done
}
"""
        attached = run(kill_fn + ASSERT_BLOCK)
        assert "diagnostic launchd pid 200 (63 guest processes)" in attached.stdout, attached.stdout

        # The state capture includes every app process, not only Store-named ones.
        run(STATE_BLOCK)
        state = (data / "net-diag-state.txt").read_text()
        assert "200 guest-200" in state and "262 guest-262" in state, state

        # The specific diagnostic-induced Metal abort is a failed boot, never a success.
        with (data / "net-diag.log").open("a") as log:
            log.write(
                "ikernel: abort_with_payload (pid 263 /usr/libexec/backboardd) "
                "namespace 13 code 0x4: Metal failed to build render pipeline\n"
            )
        crashed = run(kill_fn + ASSERT_BLOCK, check=False)
        assert crashed.returncode == 8, (crashed.stdout, crashed.stderr)
        assert "normal boot is being restored" in crashed.stdout
        (data / "net-diag.log").write_text("diagnostic booted\n")

        # A concurrently running packaged kernel is still an unsafe shared-arena collision.
        setup_proc(root, 100, packaged, guest)
        conflict = run(kill_fn + ASSERT_BLOCK, check=False)
        assert conflict.returncode == 9, (conflict.stdout, conflict.stderr)
        for pid in (100, 200, 201):
            assert not (root / "proc" / str(pid)).exists()
        assert (root / "proc" / "999").exists(), "unrelated shell must survive cleanup"

    print("diagnose-app-net simulated Android device flow: all checks passed")


if __name__ == "__main__":
    main()
