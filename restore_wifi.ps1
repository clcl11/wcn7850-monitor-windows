# restore_wifi.ps1 - self-elevating: put the WCN7850 back on the stock qcwlan64 driver.
# Use it any time wcnmon fails to load and you need WiFi back. No reboot required.
#   powershell -NoProfile -ExecutionPolicy Bypass -File restore_wifi.ps1 [-StockInf C:\Windows\INF\oemXX.inf]
# ASCII only (PS 5.1 GBK console pitfall).
param([string]$StockInf = '')
$ErrorActionPreference = 'Continue'
$proj = $PSScriptRoot
$log  = Join-Path $proj 'logs\restore_wifi_log.txt'
$devMatch = Get-PnpDevice | Where-Object { $_.InstanceId -like 'PCI\VEN_17CB&DEV_1107*' } | Select-Object -First 1
$inst = if ($devMatch) { $devMatch.InstanceId } else { $null }

function Log([string]$msg) {
    $line = "[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $msg
    Add-Content -Path $log -Value $line
    Write-Host $line
}

$identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "Requesting elevation..."
    Start-Process powershell -Verb RunAs -Wait -ArgumentList @(
        '-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-File',$MyInvocation.MyCommand.Path)
    Write-Host "`n---- restore_wifi log ----"
    if (Test-Path $log) { Get-Content $log }
    exit
}

if (-not (Test-Path (Split-Path $log))) { New-Item -ItemType Directory -Path (Split-Path $log) -Force | Out-Null }
"=== restore_wifi run $(Get-Date) ===" | Set-Content $log

# ---- 0. idempotency check ----
$devPre = Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue
if ($devPre -and $devPre.Service -eq 'qcwlan' -and $devPre.Status -eq 'OK') {
    $enumPre = & pnputil /enum-drivers 2>&1 | Out-String
    if ($enumPre -notmatch 'wcnmon\.inf') {
        Log "Already on stock qcwlan (Status=OK, no wcnmon package) - skipping restore"
        Log "=== restore_wifi done ==="
        exit 0
    }
}

# ---- 1. remove every wcnmon package from the driver store ----
Log "STEP 1: remove wcnmon packages"
$enumOut = & pnputil /enum-drivers 2>&1 | Out-String
$curPub = $null; $stale = @()
foreach ($line in ($enumOut -split "`r?`n")) {
    if ($line -match '(oem\d+)\.inf') { $curPub = $Matches[1] + '.inf' }
    if ($line -match 'wcnmon\.inf' -and $curPub) { $stale += $curPub; $curPub = $null }
}
$stale = $stale | Select-Object -Unique
if ($stale.Count -eq 0) { Log "  no wcnmon packages found" }
foreach ($pub in $stale) {
    $r = & pnputil /delete-driver $pub /uninstall /force 2>&1 | Out-String
    Log "  delete $pub -> exit $LASTEXITCODE"
}

# ---- 2. wait for wcnmon driver to unload, only delete if STOPPED ----
Log "STEP 2: check wcnmon service state"
$waitMax = 10
for ($i = 0; $i -lt $waitMax; $i++) {
    $q = & sc.exe query wcnmon 2>&1 | Out-String
    if ($q -match '1060' -or $q -match 'STOPPED') { break }
    Start-Sleep -Milliseconds 500
}
$q = & sc.exe query wcnmon 2>&1 | Out-String
if ($q -match '1060') {
    Log "  service already gone"
} elseif ($q -match 'STOPPED') {
    $r = & sc.exe delete wcnmon 2>&1 | Out-String
    Log "  service STOPPED -> sc delete wcnmon -> $($r.Trim())"
} else {
    Log "  service still RUNNING (skipping sc delete to avoid MARKED_FOR_DELETE)"
}

# ---- 3. rebind the stock driver ----
Log "STEP 3: rebind stock qcwlan64 driver"
$inf = $StockInf
if (-not $inf) {
    $stock = Get-WindowsDriver -Online -ErrorAction SilentlyContinue |
        Where-Object { $_.ProviderName -match 'Qualcomm' -and
                       $_.ClassName -eq 'Net' -and
                       (Split-Path -Leaf $_.OriginalFileName) -like 'qcwlan*.inf' -and
                       $_.Driver -match '^oem\d+\.inf$' } |
        Sort-Object Date, Version -Descending
    foreach ($pkg in $stock) {
        $cand = Join-Path "$env:windir\INF" $pkg.Driver
        if ((Test-Path -LiteralPath $cand) -and
            (Select-String -LiteralPath $cand -SimpleMatch 'PCI\VEN_17CB&DEV_1107' -Quiet)) {
            $inf = $cand
            break
        }
    }
}
if (-not $inf -or -not (Test-Path $inf)) {
    Log "  !! Stock qcwlan INF not auto-detected - triggering pnputil /scan-devices"
    $r = & pnputil /scan-devices 2>&1 | Out-String
    Log "  -> $r"
    Start-Sleep -Seconds 8
} else {
    Log "  using stock INF: $inf"
    $r = & pnputil /add-driver $inf /install 2>&1 | Out-String
    Log "  -> $r"
    Start-Sleep -Seconds 8
}

# ---- 4. report ----
Log "STEP 4: state"
$dev = Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue
if ($dev) {
    Log "  device: Status=$($dev.Status) Problem=$($dev.Problem) Class=$($dev.Class) Service=$($dev.Service)"
    if ($dev.Service -eq 'qcwlan') { Log "  >>> OK: back on the stock driver. WiFi should be usable." }
    else { Log "  >>> still not qcwlan (Service='$($dev.Service)'). Open Device Manager and update the driver manually." }
} else { Log "  !! device instance not found" }

$ad = Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object { $_.InterfaceDescription -match 'FastConnect|Qualcomm' }
foreach ($a in $ad) { Log "  nic: $($a.Name) [$($a.Status)] $($a.LinkSpeed)" }

Log "=== restore_wifi done ==="
