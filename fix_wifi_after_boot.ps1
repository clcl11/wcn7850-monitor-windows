# fix_wifi_after_boot.ps1 - boot-time rescue for the WCN7850 when it comes up on
# CM_PROB_FAILED_ADD (Code 31) after the wcnmon RESET_CHIP left the chip uninitialised.
# ASCII only (PS 5.1 GBK console pitfall). Self-elevating.
#   powershell -NoProfile -ExecutionPolicy Bypass -File fix_wifi_after_boot.ps1
$ErrorActionPreference = 'Continue'
$proj = $PSScriptRoot
$log  = Join-Path $proj 'logs\fix_wifi_log.txt'
$devMatch = Get-PnpDevice | Where-Object { $_.InstanceId -like 'PCI\VEN_17CB&DEV_1107*' } | Select-Object -First 1
$inst = if ($devMatch) { $devMatch.InstanceId } else { $null }

function Log([string]$m) {
    $line = "[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $m
    if (Test-Path (Split-Path $log)) { Add-Content -Path $log -Value $line }
    Write-Host $line
}

$identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "Requesting elevation..."
    Start-Process powershell -Verb RunAs -Wait -ArgumentList @(
        '-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-File',$MyInvocation.MyCommand.Path)
    exit
}
if (-not (Test-Path (Split-Path $log))) { New-Item -ItemType Directory -Path (Split-Path $log) -Force | Out-Null }
"=== fix_wifi_after_boot run $(Get-Date) ===" | Set-Content $log

function Show-Dev {
    $d = Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue
    if ($d) { Log "  device: Status=$($d.Status) Problem=$($d.Problem) Service=$($d.Service)" }
    else    { Log "  device: (not present)" }
    return $d
}

Log "STEP 0: current state"
$dev = Show-Dev
if ($dev -and $dev.Status -eq 'OK' -and $dev.Problem -eq 'CM_PROB_NONE') {
    Log "  >>> already healthy, nothing to do"
    Log "=== done ==="
    exit 0
}

Log "STEP 1: try starting the qcwlan service"
$q = & sc.exe start qcwlan 2>&1 | Out-String
Log "  $($q.Trim() -replace "`r?`n", ' | ')"
Start-Sleep -Seconds 6
$dev = Show-Dev
if ($dev -and $dev.Status -eq 'OK') { Log "  >>> fixed by service start"; Log "=== done ==="; exit 0 }

Log "STEP 2: reinstall the stock driver package"
$stockInf = $null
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
        $stockInf = $cand
        break
    }
}
if ($stockInf) {
    $o = & pnputil /add-driver $stockInf /install 2>&1 | Out-String
    Log "  $($o.Trim() -replace "`r?`n", ' | ')"
    Start-Sleep -Seconds 8
} else { Log "  !! stock qcwlan INF not auto-detected" }
$dev = Show-Dev
if ($dev -and $dev.Status -eq 'OK') { Log "  >>> fixed by driver reinstall"; Log "=== done ==="; exit 0 }

Log "STEP 3: disable/enable the device (D3 -> D0)"
Disable-PnpDevice -InstanceId $inst -Confirm:$false -ErrorAction SilentlyContinue
Start-Sleep -Seconds 3
Enable-PnpDevice  -InstanceId $inst -Confirm:$false -ErrorAction SilentlyContinue
Start-Sleep -Seconds 8
$dev = Show-Dev
if ($dev -and $dev.Status -eq 'OK') { Log "  >>> fixed by power cycle"; Log "=== done ==="; exit 0 }

Log "STEP 4: remove device node and rescan"
& pnputil /remove-device $inst 2>&1 | Out-Null
Start-Sleep -Seconds 3
& pnputil /scan-devices 2>&1 | Out-Null
Start-Sleep -Seconds 10
$dev = Show-Dev
if ($dev -and $dev.Status -eq 'OK') { Log "  >>> fixed by re-enumeration"; Log "=== done ==="; exit 0 }

Log ""
Log "!!! All software steps failed. The chip is still in its post-RESET_CHIP state."
Log "!!! Only a full power cycle recovers it:"
Log "!!!   1) shut down"
Log "!!!   2) unplug the power cable (or switch the PSU off), wait 10 seconds"
Log "!!!   3) power on"
Log "!!! A plain reboot is usually NOT enough - the PCIe slot must lose power."
Log "=== done (unresolved) ==="
exit 1
