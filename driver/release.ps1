# SPDX-License-Identifier: GPL-2.0-only
# Builds, signs with the test certificate and makes the zip to attach to a release.
#   powershell -ExecutionPolicy Bypass -File .\driver\release.ps1
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$project = Split-Path $root
$out = Join-Path $root 'out'
$release = Join-Path $project 'release'

& powershell -NoProfile -ExecutionPolicy Bypass -File "$root\build.ps1" -Sign | Out-Host
if ($LASTEXITCODE) { throw 'compilation failed' }

$version = (Select-String "$out\xbtvbda.inf" -Pattern '^DriverVer=[^,]+,(.+)$').Matches[0].Groups[1].Value.Trim()
$stage = Join-Path $release "xbtv-bda-$version-x64"
Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $stage | Out-Null

Copy-Item "$out\xbtvbda.sys", "$out\xbtvbda.inf", "$out\xbtvbda.cat", "$out\xbtvbda.cer" $stage
Copy-Item "$root\install.ps1", "$root\uninstall.ps1" $stage
Copy-Item "$project\LICENSE", "$project\LICENSE.dib0700" $stage
Copy-Item "$root\RELEASE.md" "$stage\README.md"

$zip = "$stage.zip"
Remove-Item $zip -ErrorAction SilentlyContinue
Compress-Archive -Path "$stage\*" -DestinationPath $zip
"ready: $zip"
"SHA-256: $((Get-FileHash $zip).Hash)"
