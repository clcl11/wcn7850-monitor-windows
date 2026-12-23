# capture_monitor.ps1 - M4.4 one-shot safe monitor capture wrapper.
#
#   admin check -> reactivate.ps1 (wcnmon) -> user\m3_monitor.exe -> finally restore_wifi.ps1
#
# The finally block ALWAYS restores the stock WiFi driver, even on Ctrl+C or
# when m3_monitor.exe fails. ASCII only (PS 5.1 GBK console pitfall).
#
# Example:
#   powershell -NoProfile -ExecutionPolicy Bypass -File capture_monitor.ps1 -Chan 6 -Bw 20 -Duration 10 -Out .\logs\cap.pcapng

param(
    [Alias('Channel')]
    [int]$Chan = 1,
    [int]$Freq = 0,
    [int]$Bw = 20,
    [string]$Hop = '',
    [int]$HopMs = 500,
    [int]$Duration = 10,
    [Alias('OutFile')]
    [string]$Out = '',
    [string]$Pipe = '',
    [string]$JsonSummary = '',
    [string]$TxProbe = '',
    [string]$TxBeacon = '',
    [string]$TxRaw = '',
    [int]$TxCount = 0,
    [int]$TxInterval = 100,
    [string]$TxMode = 'wmi',
    [switch]$KeepDriver,
    [switch]$Verbose
)

$ErrorActionPreference = 'Continue'
$proj = $PSScriptRoot
if ($Out -eq '') { $Out = Join-Path $proj 'logs\m3_capture.pcapng' }
$log  = Join-Path $proj 'logs\capture_monitor.log'

function Log([string]$m) {
    $line = "[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $m
    Add-Content -Path $log -Value $line
    Write-Host $line
}

# ---- 1. admin check ----
$identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "ERROR: capture_monitor.ps1 must be run from an elevated PowerShell (Run as administrator)."
    exit 1
}

if (-not (Test-Path (Split-Path $log))) { New-Item -ItemType Directory -Path (Split-Path $log) -Force | Out-Null }
"=== capture_monitor run $(Get-Date) ===" | Set-Content $log

$exe = Join-Path $proj 'user\m3_monitor.exe'
if (-not (Test-Path $exe)) {
    Log "ERROR: $exe not found - run user\build_user.cmd first"
    exit 1
}

$devMatch = Get-PnpDevice | Where-Object { $_.InstanceId -like 'PCI\VEN_17CB&DEV_1107*' } | Select-Object -First 1
$inst = if ($devMatch) { $devMatch.InstanceId } else { $null }
$rc = 1

try {
    # ---- 2. switch to the wcnmon proxy driver ----
    Log "STEP 1: reactivate.ps1 (switch to wcnmon)"
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $proj 'reactivate.ps1') 2>&1 |
        ForEach-Object { Log "  | $_" }

    $dev = Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue
    if (-not $dev -or $dev.Service -ne 'wcnmon' -or $dev.Status -ne 'OK') {
        $svc = if ($dev) { $dev.Service } else { 'missing' }
        $sta = if ($dev) { $dev.Status } else { '?' }
        Log "ERROR: device not bound to wcnmon (Service='$svc' Status='$sta')"
        throw "reactivate failed"
    }
    Log "device bound to wcnmon (Status=OK)"

    # ---- 3. run m3_monitor.exe with pass-through arguments ----
    $a = @('--fw-dir', (Join-Path $proj 'firmware'))
    if ($Freq -gt 0) { $a += @('--freq', "$Freq") }
    else             { $a += @('--chan', "$Chan") }
    $a += @('--bw', "$Bw")
    if ($Hop -ne '') { $a += @('--hop', $Hop, '--hop-ms', "$HopMs") }
    $a += @('--duration', "$Duration")
    if ($Pipe -ne '') { $a += @('--pipe', $Pipe) }
    else              { $a += @('--out', $Out) }
    if ($JsonSummary -ne '') { $a += @('--json-summary', $JsonSummary) }
    if ($TxProbe -ne '')  { $a += @('--tx-probe', $TxProbe) }
    if ($TxBeacon -ne '') { $a += @('--tx-beacon', $TxBeacon) }
    if ($TxRaw -ne '')    { $a += @('--tx-raw', $TxRaw) }
    if ($TxCount -gt 0)   { $a += @('--tx-count', "$TxCount") }
    $a += @('--tx-interval', "$TxInterval")
    $a += @('--tx-mode', $TxMode)
    if ($Verbose) { $a += '--verbose' }

    Log ("STEP 2: m3_monitor.exe " + ($a -join ' '))
    & $exe @a 2>&1 | ForEach-Object { Log "  | $_" }
    $rc = $LASTEXITCODE
    Log "m3_monitor.exe exit code = $rc"
}
catch {
    Log "ERROR: $($_.Exception.Message)"
    $rc = 1
}
finally {
    # ---- 4. ALWAYS restore the stock WiFi driver (unless -KeepDriver) ----
    if ($KeepDriver) {
        Log "STEP 3: -KeepDriver set -> leaving wcnmon active (run restore_wifi.ps1 when finished)"
    } else {
        Log "STEP 3: restore_wifi.ps1 (restore stock qcwlan) - ALWAYS runs"
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $proj 'restore_wifi.ps1') 2>&1 |
            ForEach-Object { Log "  | $_" }
    }
    Log "=== capture_monitor done (rc=$rc) ==="
}

exit $rc
