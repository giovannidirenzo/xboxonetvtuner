# Xbox One TV tuner BDA driver (x64)

Experimental kernel driver for 64-bit Windows 10, to use the tuner (`045e:02d5`) with
Plex, NextPVR and other TV software.

## No warranty (as is)

This software is provided "as is", without warranty of any kind, express or implied,
including but not limited to the warranties of merchantability and fitness for a
particular purpose. You use it at your own risk: the authors are not liable for any
damage to your computer, tuner or data, or for any other loss. The full terms are in
sections 11 and 12 of the GPL-2.0 (`LICENSE`).

## Read this first

**Build 1.0.0.5 has not been tested on hardware yet.** Compared with the tested version
it changes how the demodulator firmware is loaded (from a file).

The driver **is not signed by Microsoft**. To use it you must:

* turn Secure Boot off in the BIOS;
* turn on Windows test mode, in which drivers signed by anyone can be loaded;
* add the test certificate `xbtvbda.cer` to the computer's trusted authorities
  (`install.ps1` does it). Trusting that certificate means trusting everything signed
  with its key.

These steps lower the security of your PC. If that is not acceptable, use the Python
program in the repository, which needs none of them.

A bug in a kernel driver can cause a blue screen. It did happen during development: save
your work before installing.

## Installing

1. Extract the archive to a folder.
2. Download the demodulator firmware into the same folder. It is not included because
   it has no licence that allows distributing it:

```powershell
curl.exe -L -o dvb-demod-mn88472-02.fw https://palosaari.fi/linux/v4l-dvb/firmware/MN88472/02/latest/dvb-demod-mn88472-02.fw
```

3. In PowerShell as administrator, only once, then reboot:

```powershell
bcdedit /set testsigning on
```

4. After the reboot, with the tuner plugged in, again as administrator:

```powershell
powershell -ExecutionPolicy Bypass -File .\install.ps1
```

## Removing

```powershell
powershell -ExecutionPolicy Bypass -File .\uninstall.ps1
```

```powershell
bcdedit /set testsigning off
```

If the PC blue screens, unplug the tuner: without the device the driver is not loaded.
Then reboot and remove it.

## Notes

DVB-T and DVB-T2. One program at a time. In Plex, switching channels many times in a row
can leave the tuner busy. In NextPVR use the "Italy - Tutte le Regioni" scan plan or the
one that fits your area.

## Licence

GPL-2.0 (`LICENSE`). The corresponding source code is in the repository, at the tag of
this release. The driver contains DiBcom's bridge firmware, distributed under
`LICENSE.dib0700`.
