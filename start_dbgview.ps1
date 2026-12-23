# start_dbgview.ps1 - zero-reboot kernel log capture for the wcnmon driver.
#   - sets Debug Print Filter so INFO-level DbgPrint is not dropped (takes effect immediately)
#   - launches DbgView recording kernel output to logs\dbgview.log
#   - the LAST lines in that file are where the machine died, if it ever bugchecks
# ASCII only (PS 5.1 GBK console pitfall).
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File start_dbgview.ps1

$proj = $PSScriptRoot
$logDir = Join-Path $proj 'logs'
$logFile = Join-Path $logDir 'dbgview.log'
$dbgview = Join-Path $proj 'tools\Dbgview.exe'

# ---- self-elevate (DbgView needs admin for kernel capture) ----
$identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "Requesting elevation..."
    Start-Process powershell -Verb RunAs -Wait -ArgumentList @(
        '-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-File',$MyInvocation.MyCommand.Path)
    exit
}

if (-not (Test-Path $logDir))     { New-Item -ItemType Directory -Path $logDir -Force | Out-Null }
if (-not (Test-Path $dbgview))    { Write-Host "ERROR: $dbgview missing"; exit 1 }

# ---- 1. Debug Print Filter = 0xF (hot, no reboot) ----
$k = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Debug Print Filter'
if (-not (Test-Path $k)) { New-Item -Path $k -Force | Out-Null }
Set-ItemProperty -Path $k -Name 'DEFAULT' -Value 0x0F -Type DWord
Write-Host "Debug Print Filter DEFAULT = 0x0F (hot-applied)"

# ---- 2. stop any previous instance ----
Get-Process Dbgview -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 800

# ---- 3. rotate the old log, then start capturing ----
if (Test-Path $logFile) {
    $bak = Join-Path $logDir ("dbgview-" + (Get-Date -Format 'MMdd-HHmmss') + ".log")
    Move-Item -Path $logFile -Destination $bak -Force
    Write-Host "previous log rotated to: $bak"
}

$p = Start-Process -FilePath $dbgview -PassThru -WindowStyle Hidden -ArgumentList @(
    '/accepteula', '/k', '/v', '/l', $logFile, '/t'
)
Start-Sleep -Seconds 4

Write-Host ""
Write-Host "DbgView started  PID=$($p.Id)"
Write-Host "capturing kernel output -> $logFile"
Write-Host ""
Write-Host "  * load / reload the driver to generate entries:"
Write-Host "      sc stop wcnmon && sc start wcnmon"
Write-Host "  * after a bugcheck, the last lines of the log are the crash site"
Write-Host "  * also check: Get-WinEvent -FilterHashtable @{LogName='System'; Id=1001} -MaxEvents 3"
Write-Host "  * stop with:  Get-Process Dbgview | Stop-Process -Force"
