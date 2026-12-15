# SPDX-License-Identifier: GPL-2.0-only
# Removes the BDA driver and the test certificate. Run as administrator.
# Then assign WinUSB again with Zadig to use xbtv.py.
$ErrorActionPreference = 'Stop'

Get-WindowsDriver -Online | Where-Object { $_.OriginalFileName -like '*\xbtvbda.inf' } | ForEach-Object {
    pnputil /delete-driver $_.Driver /uninstall /force
}
foreach ($store in 'Root', 'TrustedPublisher') {
    Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq 'CN=XbTv test driver' | Remove-Item
}
Remove-Item "$env:SystemRoot\System32\drivers\dvb-demod-mn88472-02.fw" -ErrorAction SilentlyContinue
pnputil /scan-devices
"Done. To leave test mode too:  bcdedit /set testsigning off   and reboot."
