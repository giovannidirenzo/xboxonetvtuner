# SPDX-License-Identifier: GPL-2.0-only
# Prepares the CAB to send to Microsoft for attestation signing. Read SIGNING.md
# first: there are obstacles this script does not solve.
#
#   .\package.ps1                          makes the CAB, unsigned
#   .\package.ps1 -Thumbprint ABC123...    signs it with the EV certificate
param(
    [string]$Thumbprint,
    [string]$Timestamp = 'http://timestamp.digicert.com'
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$out = Join-Path $root 'out'
$invio = Join-Path $out 'submit'
$kit = "${env:ProgramFiles(x86)}\Windows Kits\10"
$version = '10.0.26100.0'

& powershell -NoProfile -ExecutionPolicy Bypass -File "$root\build.ps1" | Out-Host
if ($LASTEXITCODE) { throw 'compilation failed' }

& "$kit\Tools\$version\x64\infverif.exe" /h "$out\xbtvbda.inf"
if ($LASTEXITCODE) { throw "the INF does not pass InfVerif /h" }

Remove-Item $invio -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $invio | Out-Null

# Microsoft wants driver, INF and symbols in a subfolder of the CAB
$ddf = Join-Path $invio 'xbtvbda.ddf'
@"
.OPTION EXPLICIT
.Set CabinetFileCountThreshold=0
.Set FolderFileCountThreshold=0
.Set FolderSizeThreshold=0
.Set MaxCabinetSize=0
.Set MaxDiskFileCount=0
.Set MaxDiskSize=0
.Set CompressionType=MSZIP
.Set Cabinet=on
.Set Compress=on
.Set DiskDirectoryTemplate="$invio"
.Set CabinetNameTemplate=xbtvbda.cab
.Set DestinationDir=xbtvbda
"$out\xbtvbda.inf"
"$out\xbtvbda.sys"
"$out\xbtvbda.pdb"
"@ | Set-Content $ddf -Encoding ascii

Push-Location $invio
try {
    makecab /f $ddf | Out-Null
    if ($LASTEXITCODE) { throw 'makecab failed' }
} finally { Pop-Location }
Remove-Item "$invio\setup.inf", "$invio\setup.rpt" -ErrorAction SilentlyContinue

if ($Thumbprint) {
    & "$kit\bin\$version\x64\signtool.exe" sign /sha1 $Thumbprint /fd sha256 /tr $Timestamp /td sha256 "$invio\xbtvbda.cab"
    if ($LASTEXITCODE) { throw 'signing the CAB failed' }
    "ready to upload to Partner Center: $invio\xbtvbda.cab"
} else {
    "CAB created but NOT signed: $invio\xbtvbda.cab"
}
