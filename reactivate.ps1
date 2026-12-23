# reactivate.ps1 - self-elevating: idempotently binds WCN7850 to pkg\wcnmon.sys.
# ASCII only (PS 5.1 GBK console pitfall).
param([switch]$Force)
$ErrorActionPreference = 'Continue'
$proj = $PSScriptRoot
$log = Join-Path $proj 'logs\reactivate_log.txt'
if (-not (Test-Path (Split-Path $log))) { New-Item -ItemType Directory -Path (Split-Path $log) -Force | Out-Null }
function Log([string]$msg) {
    $line = "[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $msg
    Add-Content -Path $log -Value $line
    Write-Host $line
}
function Get-Sha256Hex([string]$path) {
    if (-not (Test-Path $path)) { return $null }
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        return [BitConverter]::ToString($sha.ComputeHash([IO.File]::ReadAllBytes($path))).Replace('-', '')
    } finally {
        $sha.Dispose()
    }
}
$identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "Requesting elevation..."
    $elevArgs = @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-File',$MyInvocation.MyCommand.Path)
    if ($Force) { $elevArgs += '-Force' }
    Start-Process powershell -Verb RunAs -Wait -ArgumentList $elevArgs
    Write-Host "`n---- reactivate log ----"
    if (Test-Path $log) { Get-Content $log }
    exit
}
"=== reactivate run $(Get-Date) ===" | Set-Content $log
$devMatch = Get-PnpDevice | Where-Object { $_.InstanceId -like 'PCI\VEN_17CB&DEV_1107*' } | Select-Object -First 1
if (-not $devMatch) { Log "ERROR: Qualcomm WCN7850 (PCI\VEN_17CB&DEV_1107) not found"; exit 1 }
$inst = $devMatch.InstanceId
Log "target device: $inst"
$pkgSys = Join-Path $proj 'pkg\wcnmon.sys'
$sysDrv = 'C:\Windows\System32\drivers\wcnmon.sys'
$pkgHash = Get-Sha256Hex $pkgSys
$sysHashPre = Get-Sha256Hex $sysDrv

# ---- 0. idempotency check ----
$devPre = Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue
$svcPre = Get-Service wcnmon -ErrorAction SilentlyContinue
$wasOnWcnmon = ($devPre -and $devPre.Service -eq 'wcnmon')
if (-not $Force) {
    if ($wasOnWcnmon -and $devPre.Status -eq 'OK' -and $svcPre -and $svcPre.Status -eq 'Running') {
        if ($pkgHash -and $sysHashPre -and ($pkgHash -eq $sysHashPre)) {
            Log "Already bound to latest wcnmon (Status=OK, SHA256 match) - skipping PnP restart"
            Log "=== reactivate done ==="
            exit 0
        }
        Log "wcnmon.sys updated (hash changed: sys=$sysHashPre pkg=$pkgHash) -> clean reinstall"
    }
}

# ---- 1. test mode state ----
Log "STEP 1: test mode"
$b = & bcdedit /enum "{current}" 2>&1 | Out-String
Log "testsigning: $(($b -split "`r?`n" | Where-Object { $_ -match 'testsigning' }) -join ' ')"
$sb = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\SecureBoot\State' -ErrorAction SilentlyContinue
Log "UEFISecureBootEnabled = $($sb.UEFISecureBootEnabled)"

# ---- 2. remove stale wcnmon packages (unload running wcnmon.sys if upgrading in-place) ----
Log "STEP 2: remove stale driver-store packages"
$needUnload = ($wasOnWcnmon -or ($svcPre -and $svcPre.Status -eq 'Running'))
$enumOut = & pnputil /enum-drivers 2>&1 | Out-String
$curPub = $null; $stale = @()
foreach ($line in ($enumOut -split "`r?`n")) {
    if ($line -match '(oem\d+)\.inf') { $curPub = $Matches[1] + '.inf' }
    if ($line -match 'wcnmon\.inf' -and $curPub) { $stale += $curPub; $curPub = $null }
}
$stale = $stale | Select-Object -Unique
if ($stale.Count -eq 0) { Log "no stale packages" }
foreach ($pub in $stale) {
    if ($needUnload) {
        $null = & pnputil /delete-driver $pub /uninstall /force 2>&1
        Log "uninstalled+deleted $pub (exit $LASTEXITCODE)"
    } else {
        $null = & pnputil /delete-driver $pub 2>&1
        if ($LASTEXITCODE -ne 0) { $null = & pnputil /delete-driver $pub /force 2>&1 }
        Log "deleted $pub (exit $LASTEXITCODE)"
    }
}
if ($needUnload) {
    for ($i = 0; $i -lt 10; $i++) {
        $q = & sc.exe query wcnmon 2>&1 | Out-String
        if ($q -match '1060' -or $q -match 'STOPPED') { break }
        Start-Sleep -Milliseconds 500
    }
    $q = & sc.exe query wcnmon 2>&1 | Out-String
    if ($q -match 'STOPPED') {
        $r = & sc.exe delete wcnmon 2>&1 | Out-String
        Log "old wcnmon service STOPPED -> sc delete -> $($r.Trim())"
    } elseif ($q -notmatch '1060') {
        Log "WARN: old wcnmon service still active after uninstall (skipping sc delete)"
    }
}

# ---- 3. register and install package ----
if ($needUnload) {
    Log "STEP 3: in-place upgrade -> pnputil /add-driver pkg\wcnmon.inf /install"
    $out = & pnputil /add-driver (Join-Path $proj 'pkg\wcnmon.inf') /install 2>&1 | Out-String
    Log "  -> $out"
    Start-Sleep -Seconds 4
} else {
    # split into add-driver + restart-device first when switching from qcwlan
    Log "STEP 3a: pnputil /add-driver pkg\wcnmon.inf  (register only)"
    $out = & pnputil /add-driver (Join-Path $proj 'pkg\wcnmon.inf') 2>&1 | Out-String
    Log "  -> $out"
    Start-Sleep -Seconds 2

    Log "STEP 3b: pnputil /restart-device <WCN7850>"
    $out = & pnputil /restart-device $inst 2>&1 | Out-String
    Log "  -> $out"
    Start-Sleep -Seconds 8

    # fallback: device did not pick wcnmon, is not OK, or System32 sys hash mismatches pkg
    $devNow = Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue
    $sysHashMid = Get-Sha256Hex $sysDrv
    $hashOkMid = (-not $pkgHash) -or ($sysHashMid -eq $pkgHash)
    if (-not $devNow -or $devNow.Service -ne 'wcnmon' -or $devNow.Status -ne 'OK' -or -not $hashOkMid) {
        Log "STEP 3c: Service='$(if($devNow){$devNow.Service}else{'(missing)'})' Status='$(if($devNow){$devNow.Status}else{'(missing)'})' HashMatch=$hashOkMid -> falling back to /install"
        $out = & pnputil /add-driver (Join-Path $proj 'pkg\wcnmon.inf') /install 2>&1 | Out-String
        Log "  -> $out"
        Start-Sleep -Seconds 4
    }
}

# ---- 4. state & hash verification ----
Log "STEP 4: state"
$svc = Get-Service wcnmon -ErrorAction SilentlyContinue
Log "service wcnmon: $(if($svc){$svc.Status}else{'(missing)'})"
$dev = Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue
if ($dev) {
    Log "device: Status=$($dev.Status) Problem=$($dev.Problem) Service=$($dev.Service)"
} else {
    Log "device: (missing)"
}
$sysHashEnd = Get-Sha256Hex $sysDrv
$hashMatch = ($pkgHash -and $sysHashEnd -and ($pkgHash -eq $sysHashEnd))
Log "sys SHA256 match: $hashMatch (sys=$sysHashEnd pkg=$pkgHash)"
if (-not $dev -or $dev.Service -ne 'wcnmon' -or $dev.Status -ne 'OK' -or -not $hashMatch) {
    Log "ERROR: reactivate verification failed (expected Service=wcnmon, Status=OK, SHA256 match)"
    Log "=== reactivate failed ==="
    exit 1
}
Log "=== reactivate done ==="
exit 0