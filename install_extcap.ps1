# install_extcap.ps1 - Install wcn_extcap into %APPDATA%\Wireshark\extcap\
# No elevation required. ASCII only (PS 5.1 GBK console pitfall).
$ErrorActionPreference = 'Stop'

$proj   = $PSScriptRoot
$srcPy  = Join-Path $proj 'user\wcn_extcap.py'
$m3Exe  = Join-Path $proj 'user\m3_monitor.exe'
$extDir = Join-Path $env:APPDATA 'Wireshark\extcap'

if (-not (Test-Path $srcPy)) { throw "Missing $srcPy" }
if (-not (Test-Path $m3Exe)) { throw "Missing $m3Exe - run user\build_user.cmd first" }

New-Item -ItemType Directory -Force -Path $extDir | Out-Null
Copy-Item -Force $srcPy (Join-Path $extDir 'wcn_extcap.py')

$batContent = "@echo off`r`nset `"WCN_M3=$m3Exe`"`r`npython `"%~dp0wcn_extcap.py`" %*`r`n"
Set-Content -Path (Join-Path $extDir 'wcn_extcap.bat') -Value $batContent -Encoding ASCII

Write-Host "Installed Wireshark extcap to: $extDir"
Write-Host "  - wcn_extcap.py"
Write-Host "  - wcn_extcap.bat (WCN_M3=$m3Exe)"
Write-Host "Restart Wireshark (or press F5) to see 'Qualcomm WCN7850 Monitor (wcnmon0)'."
