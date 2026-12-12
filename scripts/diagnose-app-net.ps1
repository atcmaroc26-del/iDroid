# SPDX-License-Identifier: GPL-3.0-or-later

# Captures a booted phone's App Store networking without replacing the APK or its firmware.
# Requires USB debugging, a debuggable iDroid (run-as works), and build/android/ikernel (or
# `ikernel` from CI's app-net-diagnostic / android-arm64 artifact) containing --log net.
#
#   .\scripts\diagnose-app-net.ps1 start .\ikernel
#   .\scripts\diagnose-app-net.ps1 mark Today
#   .\scripts\diagnose-app-net.ps1 mark Search
#   .\scripts\diagnose-app-net.ps1 collect .\store-net
#   .\scripts\diagnose-app-net.ps1 restore
#
# `start` first requires one ordinary app boot, from which it takes the exact panel and GPU
# arguments. It never writes ikernel.args and never changes the root's launchd jobs. `restore`
# ends the developer boot and opens the packaged kernel again. Captures remain in files/.

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [ValidateSet("start", "mark", "collect", "restore")]
    [string]$Action,

    # start: the arm64 ikernel binary; mark: a short label; collect: output directory.
    [Parameter(Position = 1)]
    [string]$Path,

    [string]$Serial = $env:ANDROID_SERIAL,

    [ValidatePattern('^[A-Za-z0-9_,.-]+$')]
    [string]$Only = "AppStore,appstored,itunesstored,amsaccountsd,jetpackassetd"
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"
$Pkg = "dev.idroid.panel"

function Invoke-Adb {
    param([Parameter(Position = 0, ValueFromRemainingArguments = $true)]
          [string[]]$AdbArguments)
    $cmd = @()
    if (-not [string]::IsNullOrWhiteSpace($Serial)) { $cmd += @("-s", $Serial) }
    $cmd += $AdbArguments
    Write-Verbose ("adb " + ($cmd -join " "))
    $output = & adb @cmd
    if ($LASTEXITCODE -ne 0) {
        throw "adb $($AdbArguments -join ' ') failed (exit $LASTEXITCODE)."
    }
    $output
}

function Invoke-AppSh {
    param([Parameter(Mandatory = $true)][string]$Script)
    $cmd = @()
    if (-not [string]::IsNullOrWhiteSpace($Serial)) { $cmd += @("-s", $Serial) }
    $cmd += @("shell", "run-as", $Pkg, "sh")
    # All script text is ASCII, so both Windows PowerShell 5.1 and PowerShell 7 send it as-is.
    $normalized = ($Script -replace "`r", "").TrimStart() + "`n"
    $output = $normalized | & adb @cmd
    if ($LASTEXITCODE -ne 0) {
        $detail = ($output | Select-Object -Last 12) -join "`n"
        throw "Device diagnostic step failed (exit $LASTEXITCODE).`n$detail"
    }
    $output
}

$DevicePrelude = @'
set -eu
D=/data/user/0/dev.idroid.panel/files
DEV=$D/dev
mkdir -p "$DEV"
exe_of() {
  for t in /proc/$1/task/*; do
    e=$(readlink "$t/exe" 2>/dev/null || :)
    if [ -n "$e" ]; then printf '%s\n' "$e"; return 0; fi
  done
  return 1
}
stop_guests() {
  i=0; n=1
  while [ "$n" -gt 0 ] && [ "$i" -lt 20 ]; do
    n=0; i=$((i + 1))
    for p in $(ps -o pid= -u "$(id -u)"); do
      e=$(exe_of "$p" || :)
      case "$e" in
        */libikernel.so*|*/ikernel-net*) kill -9 "$p" 2>/dev/null || :; n=$((n + 1)) ;;
      esac
    done
  done
}
stop_host() {
  hosts=""
  for p in $(ps -o pid= -u "$(id -u)"); do
    e=$(exe_of "$p" || :)
    case "$e" in
      */libgpuhost.so*) hosts="$hosts $p" ;;
      */libreims_vgpu_compile.so*|*/libidroidrelay.so*) kill -9 "$p" 2>/dev/null || : ;;
    esac
  done
  for p in $hosts; do kill -TERM "$p" 2>/dev/null || :; done
  i=0
  while [ "$i" -lt 30 ] && [ -n "$hosts" ]; do
    left=""
    for p in $hosts; do [ ! -d "/proc/$p" ] || left="$left $p"; done
    hosts="$left"
    [ -z "$hosts" ] || { sleep 0.1; i=$((i + 1)); }
  done
  for p in $hosts; do
    e=$(exe_of "$p" || :)
    case "$e" in */libgpuhost.so*) kill -9 "$p" 2>/dev/null || : ;; esac
  done
}
stop_all() { stop_guests; stop_host; }
'@

function Stop-DeviceSystem {
    Invoke-Adb shell "am force-stop $Pkg" | Out-Null
    $script = $DevicePrelude + @'

stop_all
'@
    Invoke-AppSh $script | Out-Null
}

function Open-App {
    Invoke-Adb shell "am start -n $Pkg/.MainActivity" | Out-Null
}

function Test-PanelMagic {
    param([Parameter(Mandatory = $true)][int]$Port)
    $client = New-Object System.Net.Sockets.TcpClient
    $pending = $null
    try {
        $pending = $client.BeginConnect("127.0.0.1", $Port, $null, $null)
        if (-not $pending.AsyncWaitHandle.WaitOne(500)) { return $false }
        $client.EndConnect($pending)
        $stream = $client.GetStream()
        $stream.ReadTimeout = 800
        $magic = New-Object byte[] 4
        $done = 0
        while ($done -lt 4) {
            $n = $stream.Read($magic, $done, 4 - $done)
            if ($n -eq 0) { return $false }
            $done += $n
        }
        return [System.Text.Encoding]::ASCII.GetString($magic) -ceq "IDPW"
    } catch {
        return $false
    } finally {
        if ($null -ne $pending) { $pending.AsyncWaitHandle.Close() }
        $client.Close()
    }
}

function Wait-DiagnosticPanel {
    param([Parameter(Mandatory = $true)][int]$RemotePort)
    $forward = (Invoke-Adb forward tcp:0 "tcp:$RemotePort" | Select-Object -Last 1).ToString().Trim()
    if ($forward -notmatch '^\d+$') { throw "adb did not allocate a local panel forward: $forward" }
    $localPort = [int]$forward
    try {
        for ($i = 0; $i -lt 120; $i++) {
            if (Test-PanelMagic -Port $localPort) { return }
            Start-Sleep -Milliseconds 500
        }
        throw "The diagnostic kernel did not serve IDPW on panel port $RemotePort within 60 seconds. Run collect, then restore."
    } finally {
        Invoke-Adb forward --remove "tcp:$localPort" | Out-Null
    }
}

function Assert-Attached {
    # If the app missed the panel and booted its own kernel, stop both immediately: two full
    # systems must never share the prepared root's default shared-memory arena.
    $script = $DevicePrelude + @'

unsafe() { echo "unsafe attachment: $*"; stop_all; exit 9; }
kernel=$(cat "$DEV/diag-kernel.pid" 2>/dev/null || :)
case "$kernel" in *[!0-9]*|'') unsafe "missing diagnostic launchd PID" ;; esac
kill -0 "$kernel" 2>/dev/null || unsafe "diagnostic launchd $kernel ended"
e=$(exe_of "$kernel" || :)
case "$e" in */ikernel-net*) ;; *) unsafe "saved PID $kernel is not the diagnostic kernel" ;; esac
tr '\000' '\n' < "/proc/$kernel/cmdline" 2>/dev/null | grep -q -x /sbin/launchd ||
  unsafe "saved PID $kernel is not launchd"
# Guest forks inherit ikernel's original host argv, so every guest's cmdline contains
# /sbin/launchd. The saved PID identifies launchd; any packaged-kernel process is the conflict.
normal=0; diagnostic=0
for p in $(ps -o pid= -u "$(id -u)"); do
  e=$(exe_of "$p" || :)
  case "$e" in
    */libikernel.so*) normal=$((normal + 1)) ;;
    */ikernel-net*) diagnostic=$((diagnostic + 1)) ;;
  esac
done
[ "$normal" -eq 0 ] || unsafe "packaged kernel processes=$normal"
echo "attached: diagnostic launchd pid $kernel ($diagnostic guest processes); no packaged kernel"
'@
    Invoke-AppSh $script
}

function Copy-AppFile {
    param(
        [Parameter(Mandatory = $true)][string]$Relative,
        [Parameter(Mandatory = $true)][string]$Destination,
        [switch]$Required
    )
    $existsScript = $DevicePrelude + "`ntest -f `"`$D/$Relative`"`n"
    $probe = @()
    if (-not [string]::IsNullOrWhiteSpace($Serial)) { $probe += @("-s", $Serial) }
    $probe += @("shell", "run-as", $Pkg, "sh")
    ($existsScript -replace "`r", "") | & adb @probe | Out-Null
    if ($LASTEXITCODE -ne 0) {
        if ($Required) { throw "Required capture file files/$Relative is missing." }
        return $false
    }
    $stage = "/data/local/tmp/idroid-net-collect-$PID"
    try {
        Invoke-Adb shell "run-as $Pkg cat 'files/$Relative' > '$stage'"
        Invoke-Adb pull $stage $Destination | Out-Null
    } finally {
        Invoke-Adb shell "rm -f '$stage'" | Out-Null
    }
    return $true
}

switch ($Action) {
    "start" {
        if ([string]::IsNullOrWhiteSpace($Path)) {
            throw "Usage: diagnose-app-net.ps1 start <path-to-arm64-ikernel>"
        }
        $binary = (Resolve-Path -LiteralPath $Path).Path
        if ((Get-Item -LiteralPath $binary).Length -lt 100000) { throw "That file is too small to be an arm64 ikernel binary: $binary" }
        $header = New-Object byte[] 20
        $stream = [System.IO.File]::OpenRead($binary)
        try {
            $headerRead = $stream.Read($header, 0, $header.Length)
        } finally {
            $stream.Dispose()
        }
        if ($headerRead -ne $header.Length) { throw "Could not read the ELF header: $binary" }
        if ($header[0] -ne 0x7f -or $header[1] -ne 0x45 -or $header[2] -ne 0x4c -or
            $header[3] -ne 0x46 -or $header[4] -ne 2 -or $header[5] -ne 1 -or
            $header[18] -ne 0xb7 -or $header[19] -ne 0) {
            throw "Select the 64-bit ARM ikernel binary from app-net-diagnostic, not an APK, ZIP, or x86 executable."
        }
        Invoke-Adb get-state | Out-Null
        $stage = "/data/local/tmp/idroid-net-ikernel-$PID"
        Invoke-Adb push $binary $stage | Out-Null
        try {
            $install = $DevicePrelude + @'

cp '__STAGE__' "$DEV/ikernel-net.new"
chmod 755 "$DEV/ikernel-net.new"
mv "$DEV/ikernel-net.new" "$DEV/ikernel-net"
usage=$("$DEV/ikernel-net" 2>&1 || :)
case "$usage" in
  *--log*net*) ;;
  *) echo "This ikernel does not support --log net; use app-net-diagnostic from this change's Test run."; exit 2 ;;
esac
'@
            Invoke-AppSh ($install.Replace("__STAGE__", $stage)) | Out-Null
        } finally {
            Invoke-Adb shell "rm -f '$stage'" | Out-Null
        }

        $prepare = $DevicePrelude + @'

rm -f "$DEV/guest.args" "$DEV/gpu.args" "$DEV/gpu.exe"
for p in $(ps -o pid= -u "$(id -u)"); do
  e=$(exe_of "$p" || :)
  case "$e" in
    */libikernel.so)
      if tr '\000' '\n' < "/proc/$p/cmdline" 2>/dev/null | grep -q -x /sbin/launchd; then
        tr '\000' '\n' < "/proc/$p/cmdline" | sed '1d' > "$DEV/guest.args.new"
        mv "$DEV/guest.args.new" "$DEV/guest.args"
      fi ;;
    */libgpuhost.so)
      tr '\000' '\n' < "/proc/$p/cmdline" | sed '1d' > "$DEV/gpu.args.new"
      mv "$DEV/gpu.args.new" "$DEV/gpu.args"
      printf '%s\n' "$e" > "$DEV/gpu.exe" ;;
  esac
done
if [ ! -s "$DEV/guest.args" ] || [ "$(tail -n 1 "$DEV/guest.args")" != /sbin/launchd ]; then
  echo "Open iDroid normally and wait for its Home Screen before running start."
  exit 3
fi
if grep -E '^(--log|--only|--probe|--poke|OS_ACTIVITY_DT_MODE=)' "$DEV/guest.args" >/dev/null; then
  echo "Remove files/ikernel.args and boot normally once before this capture (old trace options are present)."
  exit 4
fi
port=$(awk 'p == "--panel-port" { print $0; found=1; exit } { p=$0 } END { if (!found && NR == 0) print 27042 }' "$DEV/guest.args")
[ -n "$port" ] || port=27042
case "$port" in *[!0-9]*|'') echo "invalid panel port: $port"; exit 5 ;; esac
if [ "$port" -le 0 ] || [ "$port" -ge 65535 ]; then echo "panel is disabled or invalid: $port"; exit 5; fi
printf '%s\n' "$port" > "$DEV/diag.port"
echo "prepared: port=$port gpu=$([ -s "$DEV/gpu.args" ] && echo yes || echo no)"
'@
        $prepared = Invoke-AppSh $prepare
        $prepared | Write-Host

        Stop-DeviceSystem
        $start = $DevicePrelude + @'

rm -f "$D/net-diag.log" "$D/net-diag-gpu.log"
if [ -s "$DEV/gpu.args" ]; then
  host=$(cat "$DEV/gpu.exe")
  [ -x "$host" ] || { echo "GPU host is not executable: $host"; exit 6; }
  mkdir -p "$D/gpu/tmp"
  set --
  while IFS= read -r arg || [ -n "$arg" ]; do set -- "$@" "$arg"; done < "$DEV/gpu.args"
  cd "$D/gpu"
  (HOME="$D/gpu" TMPDIR="$D/gpu/tmp" setsid "$host" "$@" >> "$D/net-diag-gpu.log" 2>&1 < /dev/null & echo $! > "$DEV/diag-gpu.pid")
  i=0
  until grep -a -q 'listening on' "$D/net-diag-gpu.log" 2>/dev/null; do
    p=$(cat "$DEV/diag-gpu.pid")
    if ! kill -0 "$p" 2>/dev/null; then echo "diagnostic GPU host ended"; tail -30 "$D/net-diag-gpu.log"; exit 7; fi
    if [ "$i" -ge 150 ]; then echo "diagnostic GPU host did not listen"; tail -30 "$D/net-diag-gpu.log"; exit 7; fi
    sleep 0.1; i=$((i + 1))
  done
fi
cd "$D"
set --
while IFS= read -r arg || [ -n "$arg" ]; do
  [ "$arg" != /sbin/launchd ] || break
  set -- "$@" "$arg"
done < "$DEV/guest.args"
(setsid "$DEV/ikernel-net" "$@" --log net --only '__ONLY__' --guest-env OS_ACTIVITY_DT_MODE=1 /sbin/launchd >> "$D/net-diag.log" 2>&1 < /dev/null & echo $! > "$DEV/diag-kernel.pid")
cat "$DEV/diag.port"
'@
        $start = $start.Replace("__ONLY__", $Only)
        $portText = (Invoke-AppSh $start | Select-Object -Last 1).ToString().Trim()
        if ($portText -notmatch '^\d+$') { throw "Unexpected diagnostic port response: $portText" }
        Wait-DiagnosticPanel -RemotePort ([int]$portText)
        Open-App
        Start-Sleep -Seconds 6
        try {
            Assert-Attached | Write-Host
        } catch {
            Stop-DeviceSystem
            Open-App
            throw
        }
        Write-Host ""
        Write-Host "Diagnostic boot is attached. Do not sign in to an Apple ID."
        Write-Host "1. Run:  .\diagnose-app-net.ps1 mark Today"
        Write-Host "2. Open App Store > Today and wait for the result (about 20 seconds)."
        Write-Host "3. Run:  .\diagnose-app-net.ps1 mark Search"
        Write-Host "4. Search for 'Apple Store' and wait another 20 seconds."
        Write-Host "5. Run:  .\diagnose-app-net.ps1 collect .\store-net"
        Write-Host "6. Run:  .\diagnose-app-net.ps1 restore"
    }

    "mark" {
        $label = if ([string]::IsNullOrWhiteSpace($Path)) { "checkpoint" } else { $Path }
        if ($label -notmatch '^[A-Za-z0-9 _.-]{1,60}$') { throw "A mark may contain only letters, digits, spaces, '_', '.', and '-'." }
        $stamp = [DateTime]::UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ")
        $line = "=== USER MARK: $label ($stamp) ==="
        $script = $DevicePrelude + "`nprintf '\n%s\n' '$line' >> `"`$D/net-diag.log`"`n"
        Invoke-AppSh $script | Out-Null
        Write-Host "Marked: $label"
    }

    "collect" {
        $outDir = if ([string]::IsNullOrWhiteSpace($Path)) {
            Join-Path (Get-Location) ("store-net-" + (Get-Date -Format "yyyyMMdd-HHmmss"))
        } else {
            $Path
        }
        New-Item -ItemType Directory -Force -Path $outDir | Out-Null
        $outDir = (Resolve-Path -LiteralPath $outDir).Path
        Copy-AppFile -Relative "net-diag.log" -Destination (Join-Path $outDir "net-diag.log") -Required | Out-Null
        Copy-AppFile -Relative "net-diag-gpu.log" -Destination (Join-Path $outDir "net-diag-gpu.log") | Out-Null
        Copy-AppFile -Relative "network-v4" -Destination (Join-Path $outDir "network-v4") | Out-Null
        Copy-AppFile -Relative "dev/guest.args" -Destination (Join-Path $outDir "boot-args.txt") | Out-Null
        $processScript = $DevicePrelude + @'

{
  date -u
  getprop ro.product.model
  getprop ro.build.version.release
  ps -A -o PID,CMD | grep -E 'AppStore|appstored|itunesstored|amsaccountsd|jetpackassetd|configd|mDNSResponder' || :
} > "$D/net-diag-state.txt"
'@
        Invoke-AppSh $processScript | Out-Null
        Copy-AppFile -Relative "net-diag-state.txt" -Destination (Join-Path $outDir "state.txt") | Out-Null
        $zip = "$outDir.zip"
        if (Test-Path $zip) { Remove-Item -Force $zip }
        Compress-Archive -Path (Join-Path $outDir "*") -DestinationPath $zip
        $lines = (Get-Content -LiteralPath (Join-Path $outDir "net-diag.log") | Measure-Object -Line).Lines
        Write-Host "Captured $lines log lines: $zip"
        Write-Host "Upload that ZIP. Your APK and firmware have not been replaced; run restore when finished."
    }

    "restore" {
        Stop-DeviceSystem
        Open-App
        Write-Host "Restored the installed kernel. Firmware and guest data were kept; captures remain available for collect."
    }
}
