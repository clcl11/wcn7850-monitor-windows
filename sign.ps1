# sign.ps1 - create a self-signed code-signing cert (once) and sign wcnmon.sys
$ErrorActionPreference = 'Stop'

$sys      = Join-Path $PSScriptRoot 'x64\Release\wcnmon.sys'
$kitBinRoot = 'C:\Program Files (x86)\Windows Kits\10\bin'
$latestKit = Get-ChildItem $kitBinRoot -Directory -ErrorAction SilentlyContinue |
             Where-Object { $_.Name -match '^\d+\.\d+\.\d+\.\d+$' } |
             Sort-Object Name -Descending | Select-Object -First 1
$signtool = if ($latestKit) { Join-Path $latestKit.FullName 'x64\signtool.exe' } else { 'signtool.exe' }

Write-Host "=== 1. check output ==="
if (-not (Test-Path $sys)) { Write-Host "MISSING: $sys"; exit 1 }
Get-Item $sys | Select-Object FullName,Length,LastWriteTime | Format-List

Write-Host "=== 2. certificate ==="
$cert = Get-ChildItem Cert:\CurrentUser\My |
        Where-Object { $_.Subject -eq 'CN=WCNMON Test Signing' } |
        Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Subject 'CN=WCNMON Test Signing' `
        -CertStoreLocation 'Cert:\CurrentUser\My' `
        -KeyUsage DigitalSignature `
        -KeyAlgorithm RSA -KeyLength 2048 `
        -TextExtension @('2.5.29.37={text}1.3.6.1.5.5.7.3.3')
    Write-Host "Created new cert: $($cert.Thumbprint)"
} else {
    Write-Host "Using existing cert: $($cert.Thumbprint) (expires $($cert.NotAfter))"
}

Write-Host "=== 3. sign ==="
if (-not (Test-Path $signtool)) {
    Write-Host "signtool not found at $signtool - trying PATH"
    $signtool = 'signtool'
}
& $signtool sign /fd SHA256 /sha1 $cert.Thumbprint $sys
Write-Host "signtool exit code: $LASTEXITCODE"

Write-Host "=== 4. verify ==="
$s = Get-AuthenticodeSignature $sys
Write-Host "Status: $($s.Status)"
Write-Host "StatusMessage: $($s.StatusMessage)"
if ($s.SignerCertificate) { Write-Host "Signer: $($s.SignerCertificate.Subject)" }
