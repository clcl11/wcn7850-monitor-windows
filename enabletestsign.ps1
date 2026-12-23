# enabletestsign.ps1 - self-elevating: enable TESTSIGNING (run AFTER disabling Secure Boot in BIOS)
$ErrorActionPreference = 'Continue'
$logDir = Join-Path $PSScriptRoot 'logs'
if (-not (Test-Path $logDir)) { New-Item -ItemType Directory -Path $logDir -Force | Out-Null }
$log = Join-Path $logDir 'enablets_log.txt'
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
    Write-Host "`n---- enabletestsign log ----"
    if (Test-Path $log) { Get-Content $log }
    exit
}
"=== enabletestsign run $(Get-Date) ===" | Set-Content $log

# ---- 1. Secure Boot state (must be 0/off now) ----
Log "STEP 1: Secure Boot state"
$sb = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\SecureBoot\State' -ErrorAction SilentlyContinue
Log "UEFISecureBootEnabled = $($sb.UEFISecureBootEnabled)   (0 = OFF, required; 1 = still ON)"
if ($sb.UEFISecureBootEnabled -ne 0) {
    Log "WARNING: Secure Boot is still ON. Disable it in BIOS/UEFI and reboot, then re-run this script."
}

# ---- 2. enable test signing ----
Log "STEP 2: bcdedit /set testsigning on"
$r = & bcdedit /set "{current}" testsigning on 2>&1 | Out-String
Log "result: $r"

# ---- 3. verify ----
Log "STEP 3: verify BCD"
$b = & bcdedit /enum "{current}" 2>&1 | Out-String
$tsLine = ($b -split "`r?`n" | Where-Object { $_ -match 'testsigning' }) -join ' | '
Log "testsigning line: $tsLine"
if ($b -match 'testsigning\s+(Yes|ON)' -or $tsLine -match 'Yes|ON') {
    Log "TESTSIGNING is now ON."
} else {
    Log "WARNING: testsigning not confirmed ON. If Secure Boot was just disabled, reboot and re-run."
}

Log "=== enabletestsign done. REBOOT NOW to activate test mode (watermark will appear). ==="