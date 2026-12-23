# install.ps1 - wcnmon one-shot installer (self-elevating)
# Steps (all logged to install_log.txt):
#   1. import the self-signed cert into LocalMachine\Root
#   2. bcdedit /set testsigning on
#   3. pnputil /add-driver wcnmon.inf /install
#   4. report device binding state
$ErrorActionPreference = 'Continue'
$proj = $PSScriptRoot
$log  = Join-Path $proj 'logs\install_log.txt'
if (-not (Test-Path (Split-Path $log))) { New-Item -ItemType Directory -Path (Split-Path $log) -Force | Out-Null }

function Log([string]$msg) {
    $line = "[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $msg
    Add-Content -Path $log -Value $line
    Write-Host $line
}

# ---- self-elevate ----
$identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
$isAdmin   = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host "Requesting elevation (UAC prompt)..."
    Start-Process powershell -Verb RunAs -Wait -ArgumentList @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass',
        '-File', $MyInvocation.MyCommand.Path
    )
    Write-Host "`n---- install log ----"
    if (Test-Path $log) { Get-Content $log } else { Write-Host "(no log produced)" }
    exit
}

"=== wcnmon install run $(Get-Date) ===" | Set-Content $log

# ---- 0. verify the packaged driver (run package.ps1 first) ----
Log "STEP 0: check driver package"
$pkgInf = Join-Path $proj 'pkg\wcnmon.inf'
if (-not (Test-Path $pkgInf)) {
    Log "ERROR: $pkgInf missing - run package.ps1 first"
    exit
}
foreach ($f in @('wcnmon.inf', 'wcnmon.sys', 'wcnmon.cat')) {
    $p = Join-Path $proj "pkg\$f"
    if (-not (Test-Path $p)) { Log "ERROR: missing pkg\$f"; exit }
    Log "  pkg\$f  $((Get-Item $p).Length) bytes"
}

# ---- 1. certificate -> LocalMachine\Root ----
Log "STEP 1: certificate import"
$cert = Get-ChildItem Cert:\CurrentUser\My |
        Where-Object { $_.Subject -eq 'CN=WCNMON Test Signing' } |
        Select-Object -First 1
if (-not $cert) {
    Log "ERROR: cert 'CN=WCNMON Test Signing' not found in CurrentUser\My"
} else {
    try {
        $root = New-Object System.Security.Cryptography.X509Certificates.X509Store(
            [System.Security.Cryptography.X509Certificates.StoreName]::Root,
            [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine)
        $root.Open('ReadWrite')
        $already = $root.Certificates |
                   Where-Object { $_.Thumbprint -eq $cert.Thumbprint }
        if ($already) {
            Log "cert $($cert.Thumbprint) already in LocalMachine\Root"
        } else {
            $root.Add($cert)
            Log "cert $($cert.Thumbprint) imported into LocalMachine\Root"
        }
        $root.Close()
    } catch {
        Log "ERROR importing cert: $($_.Exception.Message)"
    }
}

# ---- 2. testsigning ----
Log "STEP 2: bcdedit testsigning"
$out = & bcdedit /set testsigning on 2>&1 | Out-String
Log "bcdedit /set testsigning on -> $out"
$out = & bcdedit /enum "{current}" 2>&1 | Out-String
Log "BCD current:`n$out"

# ---- 2.5 remove stale wcnmon packages from earlier runs ----
Log "STEP 2.5: clean stale driver-store packages"
$enumOut = & pnputil /enum-drivers 2>&1 | Out-String
$curPub = $null
$stale = @()
foreach ($line in ($enumOut -split "`r?`n")) {
    if ($line -match '(oem\d+)\.inf') { $curPub = $Matches[1] + '.inf' }
    if ($line -match 'wcnmon\.inf' -and $curPub) {
        $stale += $curPub
        $curPub = $null
    }
}
$stale = $stale | Select-Object -Unique
if ($stale.Count -eq 0) {
    Log "no stale packages"
} else {
    foreach ($pub in $stale) {
        $r = & pnputil /delete-driver $pub 2>&1 | Out-String
        Log "delete $pub -> exit $LASTEXITCODE"
        if ($LASTEXITCODE -ne 0) {
            $r = & pnputil /delete-driver $pub /force 2>&1 | Out-String
            Log "delete $pub /force -> exit $LASTEXITCODE"
        }
    }
}

# ---- 3. driver install ----
Log "STEP 3: pnputil /add-driver"
$out = & pnputil /add-driver $pkgInf /install 2>&1 | Out-String
Log "pnputil -> $out"

# ---- 4. device state ----
Log "STEP 4: device state"
Start-Sleep -Seconds 3
$dev = Get-PnpDevice |
       Where-Object { $_.InstanceId -like 'PCI\VEN_17CB&DEV_1107*' } |
       Select-Object -First 1
if ($dev) {
    Log "device: $($dev.FriendlyName)"
    Log "  InstanceId: $($dev.InstanceId)"
    Log "  Status:     $($dev.Status)  ProblemCode: $($dev.ProblemCode)"
    Log "  Service:    $($dev.Service)"
} else {
    Log "device not found?!"
}

# driver store entry
$out = & pnputil /enum-drivers 2>&1 | Out-String
$idx = $out.IndexOf('wcnmon.inf')
if ($idx -ge 0) {
    $start = [Math]::Max(0, $idx - 300)
    Log "driver store entry:`n" + $out.Substring($start, [Math]::Min(600, $out.Length - $start))
} else {
    Log "WARNING: wcnmon.inf not found in driver store listing"
}

Log "=== install script finished. NOTE: testsigning is blocked by Secure Boot; driver trust relies on the cert being in LocalMachine\Root. Reboot (or restart the device) if it did not bind. ==="