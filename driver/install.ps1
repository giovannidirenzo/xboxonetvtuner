# SPDX-License-Identifier: GPL-2.0-only
# Installs the test BDA driver. Run in PowerShell AS ADMINISTRATOR, from the release
# archive, or after building with:  .\build.ps1 -Sign
$ErrorActionPreference = 'Stop'
# in the release the driver sits next to the script, in the sources in out\
$out = if (Test-Path (Join-Path $PSScriptRoot 'xbtvbda.sys')) { $PSScriptRoot } else { Join-Path $PSScriptRoot 'out' }

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole('Administrators')
if (-not $admin) { throw 'Run this in a PowerShell opened as administrator.' }
if ((Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control').SystemStartOptions -notmatch 'TESTSIGNING') {
    throw "Test mode is not active. Run:  bcdedit /set testsigning on   and reboot."
}

# the demodulator firmware cannot be redistributed: everyone downloads it
$fwName = 'dvb-demod-mn88472-02.fw'
$fwHash = '7C5F7CD2675D0C69CAE61BC4F0A442D9A0F7907FDC16FBD4C2CA34AB6C8CB94E'
$fw = @($PSScriptRoot, (Split-Path $PSScriptRoot)) | ForEach-Object { Join-Path $_ $fwName } |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $fw) {
    throw "$fwName is missing. Download it into this folder with:`n" +
          "curl.exe -L -o `"$PSScriptRoot\$fwName`" https://palosaari.fi/linux/v4l-dvb/firmware/MN88472/02/latest/$fwName"
}
if ((Get-FileHash $fw).Hash -ne $fwHash) { throw "$fwName is not the tested version." }
Copy-Item $fw "$env:SystemRoot\System32\drivers\$fwName" -Force

# the test certificate must be trusted to load the package
foreach ($store in 'Root', 'TrustedPublisher') {
    Import-Certificate -FilePath "$out\xbtvbda.cer" -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
}

# removes the WinUSB driver installed by Zadig, which would otherwise take precedence
$id = (Get-PnpDevice -PresentOnly -InstanceId 'USB\VID_045E&PID_02D5*').InstanceId
if (-not $id) { throw 'The tuner is not plugged in.' }
$current = (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_DriverInfPath).Data
if ($current -like 'oem*.inf') {
    "removing the current driver ($current)"
    pnputil /delete-driver $current /uninstall /force
}

pnputil /add-driver "$out\xbtvbda.inf" /install
pnputil /scan-devices
Start-Sleep 3
Get-PnpDevice -InstanceId $id | Format-List Status, Class, FriendlyName
"problem code: $((Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_ProblemCode).Data)"
