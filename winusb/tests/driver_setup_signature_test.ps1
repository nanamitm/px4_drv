# SPDX-License-Identifier: GPL-2.0-only
param([string]$DistributionPath='')
$ErrorActionPreference='Stop'
if (-not $DistributionPath) { $DistributionPath=Join-Path $PSScriptRoot '..\dist' }
. (Join-Path $PSScriptRoot '..\pkg\application-signing\Application-Signatures.ps1')
$source=Join-Path (Resolve-Path -LiteralPath $DistributionPath).Path 'Driver'
Test-Px4ApplicationSignatures $source
$area=Join-Path $PSScriptRoot ('..\build\driver-setup-signature-tests\'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $area -Force | Out-Null
function Fixture([string]$Name) {
    $parent=Join-Path $area $Name
    New-Item -ItemType Directory -Path $parent | Out-Null
    Copy-Item -LiteralPath $source -Destination $parent -Recurse
    return Join-Path $parent 'Driver'
}
function Rejected([scriptblock]$Check) {
    $rejected=$false
    try { & $Check } catch { $rejected=$true }
    if (-not $rejected) { throw 'Invalid setup distribution was accepted.' }
}
$missing=Fixture 'missing-x64'
Remove-Item -LiteralPath (Join-Path $missing 'DriverSetup_PX4-x64.exe')
Rejected { Test-Px4ApplicationSignatures $missing }
$tampered=Fixture 'tampered-rewritten-manifest'
$file=Join-Path $tampered 'DriverSetup_PX4-x64.exe'
$bytes=[IO.File]::ReadAllBytes($file)
# DOS stub is part of the Authenticode PE digest, while the executable stays parseable.
$bytes[64]=$bytes[64] -bxor 1
[IO.File]::WriteAllBytes($file,$bytes)
$manifestPath=Join-Path $tampered 'application-signatures.json'
$manifest=Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
$manifest.Files.'DriverSetup_PX4-x64.exe'=(Get-Px4ApplicationHash $file)
$manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $manifestPath -Encoding ascii
Rejected { Test-Px4ApplicationSignatures $tampered }
$unexpected=Fixture 'unexpected-executable'
Copy-Item -LiteralPath (Join-Path $unexpected 'DriverSetup_PX4-x86.exe') -Destination (Join-Path $unexpected 'unexpected.exe')
Rejected { Test-Px4ApplicationSignatures $unexpected }
Write-Host 'PASS: signed driver setup, missing executable, rewritten tampering manifest, unexpected executable. No trust-store writes.'
