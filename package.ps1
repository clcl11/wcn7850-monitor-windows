# package.ps1 - build the signed driver package (INF + SYS + CAT) in pkg\
# Correct order: copy files -> sign wcnmon.sys -> inf2cat -> sign wcnmon.cat
# Run as normal user (no elevation needed).
$ErrorActionPreference = 'Stop'

$proj = $PSScriptRoot
$pkg  = Join-Path $proj 'pkg'
$kitBinRoot = 'C:\Program Files (x86)\Windows Kits\10\bin'
$latestKit = Get-ChildItem $kitBinRoot -Directory -ErrorAction SilentlyContinue |
             Where-Object { $_.Name -match '^\d+\.\d+\.\d+\.\d+$' } |
             Sort-Object Name -Descending | Select-Object -First 1
$inf2cat  = if ($latestKit) { Join-Path $latestKit.FullName 'x86\Inf2Cat.exe' } else { 'Inf2Cat.exe' }
$signtool = if ($latestKit) { Join-Path $latestKit.FullName 'x64\signtool.exe' } else { 'signtool.exe' }

Write-Host "=== 1. locate signing certificate ==="
$cert = Get-ChildItem Cert:\CurrentUser\My |
        Where-Object { $_.Subject -eq 'CN=WCNMON Test Signing' } |
        Select-Object -First 1
if (-not $cert) { throw "cert 'CN=WCNMON Test Signing' not found in Cert:\CurrentUser\My" }
Write-Host "  cert: $($cert.Thumbprint) (expires $($cert.NotAfter))"

Write-Host "=== 2. stage package dir ==="
if (Test-Path $pkg) {
    Remove-Item (Join-Path $pkg '*.cat') -Force -ErrorAction SilentlyContinue
} else {
    New-Item -ItemType Directory -Force -Path $pkg | Out-Null
}
Copy-Item (Join-Path $proj 'wcnmon.inf')             $pkg -Force
Copy-Item (Join-Path $proj 'x64\Release\wcnmon.sys') $pkg -Force

$pkgSys = Join-Path $pkg 'wcnmon.sys'
$pkgCat = Join-Path $pkg 'wcnmon.cat'

Write-Host "=== 3. sign wcnmon.sys BEFORE inf2cat ==="
& $signtool sign /fd SHA256 /sha1 $cert.Thumbprint $pkgSys
if ($LASTEXITCODE -ne 0) { throw "sys sign failed: $LASTEXITCODE" }

Write-Host "=== 4. inf2cat ==="
if (-not (Test-Path $inf2cat)) { throw "Inf2Cat.exe not found: $inf2cat" }
& $inf2cat "/driver:$pkg" /os:10_X64
if ($LASTEXITCODE -ne 0) { throw "inf2cat failed: $LASTEXITCODE" }
if (-not (Test-Path $pkgCat)) { throw "catalog not created: $pkgCat" }

Write-Host "=== 5. sign wcnmon.cat ==="
& $signtool sign /fd SHA256 /sha1 $cert.Thumbprint $pkgCat
if ($LASTEXITCODE -ne 0) { throw "cat sign failed: $LASTEXITCODE" }

Write-Host "=== 6. verify signatures ==="
Get-ChildItem $pkg | ForEach-Object { Write-Host "  $($_.Name)  $($_.Length) bytes" }
foreach ($f in @($pkgSys, $pkgCat)) {
    $s = Get-AuthenticodeSignature $f
    Write-Host "  $(Split-Path $f -Leaf): $($s.Status)  signer=$($s.SignerCertificate.Subject)"
    if ($s.Status -ne 'Valid') { throw "signature invalid on $f : $($s.StatusMessage)" }
}

Write-Host "=== package ready: $pkg ==="
