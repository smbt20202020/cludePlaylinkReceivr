param([Parameter(Mandatory = $true)][string[]]$Files)

if (-not $env:CERT_PFX_BASE64) {
    Write-Host "::warning::No signing certificate configured (CERT_PFX_BASE64 secret missing) - files left UNSIGNED"
    exit 0
}

$pfx = Join-Path $env:RUNNER_TEMP "codesign.pfx"
[IO.File]::WriteAllBytes($pfx, [Convert]::FromBase64String($env:CERT_PFX_BASE64))

$st = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin" -Recurse -Filter signtool.exe |
      Where-Object { $_.FullName -match '\\x64\\' } |
      Sort-Object FullName -Descending | Select-Object -First 1
if (-not $st) { throw "signtool.exe not found" }

foreach ($f in $Files) {
    & $st.FullName sign /f $pfx /p $env:CERT_PASSWORD /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 $f
    if ($LASTEXITCODE -ne 0) { Remove-Item $pfx -Force; throw "signing failed: $f" }
    Write-Host "signed: $f"
}
Remove-Item $pfx -Force
